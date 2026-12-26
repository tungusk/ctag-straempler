// Dual-deck engine — two dk-style streaming decks off ONE reader task, both
// phase-locked to the shared conditioned clock, blended by an equal-power
// crossfade with takeover automation, summed through a master DJ filter.
// Transport is BAR-quantized (Arlo: entries and exits are phrase-aligned).
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "cJSON.h"
#include "machine.h"
#include "audio.h"
#include "fileio.h"
#include "sd_lock.h"
#include "trig_gate.h"
#include "cvsmooth.h"
#include "bpm_analysis.h"
#include "dualdeck_priv.h"
#include "worker.h"
#include "fxchain.h"

static const char *TAG = "DDECK";

dd_state_t dd;

// fixed-TIME lock lead: the output chain lands beats a constant few ms late
// (I2S/DAC latency + block-quantized edge capture + grid-anchor bias), so the
// target is led by the same amount, in pulse phase so it tracks any rate.
// RE-TUNED BY CAPTURE 2026-07-13 (Arlo: "the pll sounds slightly off, can hear
// slight offset on the transients"). At 13.1 ms BOTH machines landed ~4.3 ms
// EARLY against the clock (60 s, 125 beats: mean -4.32 ms, std 2.53). The deck's
// calibration curve is ~-1.8 ms of offset per +1 ms of lead, so the lead comes
// DOWN by ~2.5 ms to put the beat on the pulse.
// RE-TUNED BY CAPTURE 2026-12-21: with the 8.7 ms output buffer (07-27) the beat
// landed 5.9 ms LATE (CV8 clock from the Scarlett, 64 beats, sd 0.09 ms). The
// lock is 1:1 since the 12-19 timing fixes, so the lead goes up by that much.
#define DD_LAG_LEAD_FR (0.0127f * 44100.0f)
#define DD_SLEW_GAIN 0.0006f  // drains the resync shift over ~1 s
#define DD_SLEW_MAX  0.15f    // max +/-15% rate bend — a bend, not a jump
#define DD_XF_GRAB 220        // knob counts of movement that grab the fader back
#define DD_XFADE   256        // ~5.8 ms seam fade — a click-killer, not a blur
// Read-ahead while looping: this IS the latency of a window change, so it wants
// to be small — but it must stay ABOVE DD_LOW_WATER or the reader parks below
// the level the engine calls "buffered" and the ring starves continuously
// (bench-caught on the deck: a 0.25 s cap -> 32k starve blocks in 20 s).
#define DD_LOOP_LEAD (DD_RATE / 2)

// loop-length ladder in QUARTER-beats: 1/4 beat .. 256 beats (Arlo's, from the
// deck). The window STREAMS, so length is bounded by the track, not the ring.
const int dd_loop_q[DD_LOOP_STEPS] = {1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024};

void dd_fmt_beats(int q, char *out, int n)
{
    if (q == 1)      snprintf(out, n, "1/4");
    else if (q == 2) snprintf(out, n, "1/2");
    else             snprintf(out, n, "%d", q / 4);
}

static worker_t s_rd;   // reader task lifecycle (worker.h)
// the reader's DMA buffers: allocated in dualdeck_start() so a failure falls
// back to Stub instead of the first fill storing through NULL (review #89),
// freed in dualdeck_stop() only once the reader is gone
static int16_t *s_chunk, *s_tail;

// playback counter -> FILE frame. The reader owns this mapping; everyone else
// (engine, UI) goes through it. A loop is a mapping, not a cursor wrap.
// guards the reader's chunk commit against dualdeck_loop_toggle's truncations
// in the audio task: a toggle during the SD read landed a chunk read under the
// old mapping at the seam, marked valid (review #92)
static portMUX_TYPE s_wpos_mux = portMUX_INITIALIZER_UNLOCKED;

// THE BEAT, in track frames, as a FRACTION. It used to be cut to a whole
// sample at every use: up to one sample short per beat, which is ~10 ppm at
// 120 bpm, 0.5 ms of drift a minute, and a loop start several ms off the grid
// a few hundred beats into a track. Every frame position is now ROUNDED from
// this (double: per block at most, never per sample). 0 = no grid.
static inline double dd_beat_d(const dd_deck_t *v)
{
    return (v->track_bpm > 20.0f) ? 60.0 * DD_RATE / (double)v->track_bpm : 0.0;
}
static inline uint32_t dd_q_frames(double beat, int quarters)   // quarter-beats -> frames
{
    return (uint32_t)(beat * (double)quarters * 0.25 + 0.5);
}

static bool dd_clock_beats(double *beats, float *pf_out, float *ppb_out);

static inline uint32_t dd_map(dd_deck_t *v, uint32_t p)
{
    if (v->loop_active && v->rm_at && p >= v->rm_at && v->rm_len)
        return v->rm_start + ((p - v->rm_p0) % v->rm_len);      // scheduled window
    if (v->loop_active && v->loop_len_fr)
        return v->loop_start + ((p - v->map_p0) % v->loop_len_fr);
    if (v->tl_len) {                       // track loop: wrap at the last beat
        int64_t rel = (int64_t)v->map_f0 + (int64_t)(p - v->map_p0) - (int64_t)v->tl_start;
        if (rel >= 0) return v->tl_start + (uint32_t)(rel % (int64_t)v->tl_len);
    }
    return v->map_f0 + (p - v->map_p0);
}

// the active streaming window (KO-II loop, else track loop). false = linear.
// WHERE A DECK PARKS AND STARTS: the player's cue (Arlo 12-25: "one cue per track"), else the first downbeat
static inline uint32_t dd_cue(const dd_deck_t *v)
{
    if (v->cue && v->cue < v->file_frames) return v->cue;
    return (v->grid_offset < v->file_frames) ? v->grid_offset : 0;
}

static inline bool dd_window(dd_deck_t *v, uint32_t *st, uint32_t *len)
{
    if (v->loop_active && v->rm_at && v->wpos >= v->rm_at && v->rm_len) {
        *st = v->rm_start; *len = v->rm_len; return true;
    }
    if (v->loop_active && v->loop_len_fr) { *st = v->loop_start; *len = v->loop_len_fr; return true; }
    if (v->tl_len && dd_map(v, v->rpos_i) >= v->tl_start) { *st = v->tl_start; *len = v->tl_len; return true; }
    return false;
}

// (re)compute the track-loop window: whole beats from the CUE (the first downbeat until the player sets one,
// Arlo 12-25). An unstamped track still wraps (at the raw file end) — decks loop by design.
static void dd_tl_update(dd_deck_t *v)
{
    if (!dd.tloop || !v->file_frames || v->grid_offset >= v->file_frames) { v->tl_len = 0; return; }
    const uint32_t st = dd_cue(v);
    uint32_t span = v->file_frames - st;
    if (v->track_bpm > 20.0f) {
        double beat = dd_beat_d(v);
        uint32_t n = (uint32_t)((double)span / beat);   // whole beats only
        if (n) span = (uint32_t)((double)n * beat + 0.5);   // trim the partial tail
    }
    v->tl_start = st;
    v->tl_len = span;
}

// ---- reader task (one task, both decks — sampler3's shared-reader pattern) ----
static void reader_serve(dd_deck_t *v, FILE **fp, char *cur, uint32_t *cur_ff,
                         int16_t *chunk, int16_t *tail)
{
    if (v->track_req) {
        v->track_req = false;
        if (*fp) { sd_lock_take(); fclose(*fp); sd_lock_give(); *fp = NULL; }
        strlcpy(cur, v->pending, DD_NAME_LEN);
        if (cur[0]) {
            char path[64];
            sample_resolve(cur, path, sizeof(path));
            sd_lock_take();
            *fp = fopen(path, "rb");
            if (*fp && sampfile_probe(*fp, &v->sf) != 0) {
                ESP_LOGE(TAG, "%s: %s", path, v->sf.why);
                fclose(*fp); *fp = NULL;
            }
            if (*fp) v->file_frames = v->sf.frames;
            sd_lock_give();
            if (!*fp) { ESP_LOGE(TAG, "open %s failed", path); v->file_frames = 0; }
            v->wpos = 0; v->rpos_i = 0; v->rpos_q = 0;
            v->map_p0 = 0; v->map_f0 = 0;
            *cur_ff = (uint32_t)-1;
            v->wf_state = (*fp && v->file_frames) ? 1 : 0;
            v->wf_col = 0;
            dd_tl_update(v);
            // park at the cue: pre-fill from the grid downbeat so a quantized
            // start needs no SD round-trip. A failed open has nothing to fill:
            // `loading` stuck true kept dd_busy() up and every later analysis
            // on that deck waited behind it (#90)
            if (*fp) {
                v->seek_to = dd_cue(v);
                v->seek_req = true;
            } else {
                v->loading = false;
                v->seek_req = false;
            }
        } else {
            // an EMPTY name unloads the deck. It used to leave `loading` up for
            // good, which also kept the analyser waiting behind this deck.
            v->file_frames = 0;
            v->wf_state = 0;
            v->loading = false;
            v->seek_req = false;
        }
    }
    if (*fp && v->seek_req) {
        vTaskDelay(1);                    // settle: engine has parked on `loading`
        v->seek_req = false;
        uint32_t to = v->seek_to;
        if (to >= v->file_frames) to = 0;
        // counters stay MONOTONIC (ring slots depend on them) — a seek rewrites
        // the MAPPING instead of rewinding them
        uint32_t base = v->wpos + DD_RING_FRAMES;   // fresh, non-aliasing slots
        v->map_p0 = base;
        v->map_f0 = to;
        v->rpos_i = base;                 // reader is the ONLY seek-writer of rpos
        v->rpos_q = 0;
        v->loading = true;                // muted until this refill is done (see below)
        v->wpos = base;
        *cur_ff = (uint32_t)-1;           // force a file seek on the next fill
    }
    if (*fp && !v->track_req && !v->seek_req) {
        uint32_t win_st = 0, win_len = 0;
        bool lp = dd_window(v, &win_st, &win_len);
        // SIGNED: if the frontier ever lands behind the cursor, an unsigned lead
        // underflows to ~4e9, the reader thinks it is far ahead and never fills
        // again — a silent permanent starve. Heal it. (deck bench lesson)
        int32_t slead = (int32_t)(v->wpos - v->rpos_i);
        if (slead < 0) {
            ESP_LOGW(TAG, "ring lead negative (%ld) — resyncing", (long)slead);
            v->wpos = v->rpos_i;
            *cur_ff = (uint32_t)-1;
            slead = 0;
        }
        uint32_t lead = (uint32_t)slead;
        // a KO-II loop keeps a SHORT lead (it is the latency of a window move);
        // otherwise read far ahead as usual
        uint32_t lead_cap = (v->loop_active && v->loop_len_fr)
                                ? DD_LOOP_LEAD
                                : (DD_RING_FRAMES - DD_RATE - 4096);
        uint32_t w0 = v->wpos;
        uint32_t ff = dd_map(v, w0);
        bool have_room = lp ? (lead < lead_cap)
                            : (ff < v->file_frames && lead < lead_cap);
        if (have_room && ff < v->file_frames) {
            // never read past the window end (loop) or the file end (linear)
            uint32_t limit = lp ? (win_st + win_len - ff) : (v->file_frames - ff);
            uint32_t want = limit < 4096 ? limit : 4096;
            // the pass that reaches the window end must carry a whole fade
            if (lp && limit > 4096 && limit - 4096 < DD_XFADE) want = limit - DD_XFADE;
            sd_lock_take();
            if (*cur_ff != ff) { fseek(*fp, sf_seek_pos(&v->sf, ff), SEEK_SET); *cur_ff = ff; }
            size_t got = sampfile_read(*fp, &v->sf, chunk, want);
            *cur_ff += got;
            // SEAM: the fade sits BEFORE the wrap. The last few ms of the window
            // fade out against the audio that LEADS INTO the window start, so
            // the start itself plays whole from its first sample. It used to be
            // the other way round (the head faded in against what follows the
            // window end), which ate the attack of whatever sits on the loop
            // start — on a half-beat loop, the kick, every pass. Phase-exact
            // either way: the cycle keeps its full length.
            if (lp && got > 0 && ff + got == win_st + win_len && win_len >= 2 * DD_XFADE) {
                uint32_t nx = got < DD_XFADE ? (uint32_t)got : DD_XFADE;
                if (nx > win_st) nx = win_st;
                if (nx) {
                    fseek(*fp, sf_seek_pos(&v->sf, win_st - nx), SEEK_SET);
                    size_t tg = sampfile_read(*fp, &v->sf, tail, nx);
                    int16_t *c = chunk + (got - tg) * 2;
                    for (size_t k = 0; k < tg; k++) {
                        float w = (float)(k + 1) / (float)tg;      // 0 -> 1 at the seam
                        float gi = sqrtf(w), go = sqrtf(1.0f - w); // equal power
                        c[k * 2]     = (int16_t)(c[k * 2]     * go + tail[k * 2]     * gi);
                        c[k * 2 + 1] = (int16_t)(c[k * 2 + 1] * go + tail[k * 2 + 1] * gi);
                    }
                    *cur_ff = (uint32_t)-1;                         // handle moved: seek on the next fill
                }
            }
            sd_lock_give();
            if (got > 0) {
                uint32_t w = w0 % DD_RING_FRAMES;          // ahead of the cursor: safe to copy
                uint32_t first = DD_RING_FRAMES - w;
                if (first > got) first = got;
                memcpy(v->ring + w * 2, chunk, first * 4);
                if (first < got) memcpy(v->ring, chunk + first * 2, (got - first) * 4);
                bool kept;                                  // commit only if nothing moved (#92)
                portENTER_CRITICAL(&s_wpos_mux);
                kept = (v->wpos == w0 && dd_map(v, w0) == ff);
                if (kept) v->wpos = w0 + got;
                portEXIT_CRITICAL(&s_wpos_mux);
                if (!kept) *cur_ff = (uint32_t)-1;
            }
            // a seek or a load asked for meanwhile is still waiting: this pass must
            // not unmute old audio ahead of it
            if (v->loading && !v->seek_req && !v->track_req && v->wpos - v->rpos_i >= DD_LOW_WATER) v->loading = false;
            return;                        // keep filling on the next pass
        }
        if (v->loading && !v->seek_req && !v->track_req && !lp && ff >= v->file_frames) v->loading = false;

        // waveform thumbnail, one column per idle pass once the ring is warm
        if (v->wf_state == 1 && v->file_frames) {
            uint32_t p = (uint32_t)((uint64_t)v->wf_col * v->file_frames / DD_WF_W);
            uint32_t want = v->file_frames - p;
            if (want > 128) want = 128;
            sd_lock_take();
            fseek(*fp, sf_seek_pos(&v->sf, p), SEEK_SET);
            size_t got = want ? sampfile_read(*fp, &v->sf, chunk, want) : 0;
            *cur_ff = (uint32_t)-1;        // handle moved: force a seek next fill
            sd_lock_give();
            int peak = 0;
            for (size_t k = 0; k < got * 2; k++) {
                int sv = chunk[k];
                if (sv < 0) sv = -sv;
                if (sv > peak) peak = sv;
            }
            if (peak > 32767) peak = 32767;   // -(-32768) >> 7 is 256: wrapped to an empty column (#62 #88)
            v->wf[v->wf_col] = (uint8_t)(peak >> 7);
            if (++v->wf_col >= DD_WF_W) v->wf_state = 2;
        }
    }
}

static void reader_task(void *pv)
{
    FILE *f[2] = {NULL, NULL};
    char cur[2][DD_NAME_LEN] = {"", ""};
    uint32_t cur_ff[2] = {(uint32_t)-1, (uint32_t)-1};   // file frame each handle sits at
    int16_t *chunk = s_chunk, *tail = s_tail;   // owned by start/stop
    unsigned pass = 0;
    while (s_rd.run) {
        reader_serve(&dd.d[0], &f[0], cur[0], &cur_ff[0], chunk, tail);
        if (dd.d[1].ring) reader_serve(&dd.d[1], &f[1], cur[1], &cur_ff[1], chunk, tail);
        if ((++pass & 63) == 0) dd.rd_stack_min = (uint32_t)uxTaskGetStackHighWaterMark(NULL);
        vTaskDelay(1);   // >=1 tick (100 Hz): shorter is a busy-spin
    }
    for (int i = 0; i < 2; i++)
        if (f[i]) { sd_lock_take(); fclose(f[i]); sd_lock_give(); }
    worker_exit(&s_rd);
}

// ---- auto-BPM analysis (shared engine) --------------------------------------
// So an UNSTAMPED track can be looped: on load, a stopped + gridless deck kicks
// the shared analyser (util/bpm_analysis), which pauses whenever EITHER deck
// touches the SD bus and, on success, stamps the sidecar + adopts the grid live.
static bool dd_busy(void)
{
    // one starved ring is a PHASE SLIP, and both decks share the card — so
    // analysis yields the SD bus if EITHER deck is streaming, not just this one.
    return dd.d[0].playing || dd.d[0].loading || dd.d[1].playing || dd.d[1].loading;
}

static void dd_write_sidecar(const char *id, const bpm_result_t *r)
{
    char jp[64];
    sample_resolve_aux(id, ".JSN", jp, sizeof(jp));
    cJSON *root = readJSONFileAsCJSON(jp);
    if (!root) root = cJSON_CreateObject();
    cJSON_DeleteItemFromObjectCaseSensitive(root, "bpm");
    cJSON_DeleteItemFromObjectCaseSensitive(root, "grid");
    cJSON_DeleteItemFromObjectCaseSensitive(root, "dver");
    cJSON_DeleteItemFromObjectCaseSensitive(root, "conf");
    cJSON_AddNumberToObject(root, "bpm", r->bpm);
    cJSON_AddNumberToObject(root, "grid", (double)r->grid);
    cJSON_AddNumberToObject(root, "dver", 2);
    cJSON_AddNumberToObject(root, "conf", (double)r->conf);
    char *s = cJSON_Print(root);
    cJSON_Delete(root);
    if (s) { writeJSONFile(jp, s); free(s); }
}

// The analysis task's lifecycle (worker.h); its run flag is also the engine's
// abort. One task works through the queue itself — it used to re-spawn itself
// for the queued deck, and that handoff could lose an abort and outlive the
// machine, writing a sidecar under a zeroed name (code review 10.4).
static worker_t s_an;
// an_pending is a BITMASK of decks waiting (bit 0 = A). It and an_running change
// together under this lock, so a load can't queue a deck in the instant the task
// decides the queue is empty and leaves.
static portMUX_TYPE s_an_mux = portMUX_INITIALIZER_UNLOCKED;
// DoubleDecker is running: no analysis may start on a stopped machine (see
// deck_analysis.c for how a menu tick between stop and rebind did exactly that)
static volatile bool s_dd_live = false;

// next queued deck still worth analysing, or -1 (lock held)
static int dd_an_take_pending(void)
{
    for (int d = 0; d < 2; d++) {
        if (!(dd.an_pending & (1 << d))) continue;
        dd.an_pending &= ~(1 << d);
        if (dd.d[d].track[0] && dd.d[d].track_bpm <= 20.0f) return d;
    }
    return -1;
}

static void dd_analysis_task(void *pv)
{
    for (;;) {
        bpm_result_t res;
        int rc = bpm_analyze(dd.an_track, dd_busy, &s_an.run, &dd.an_progress, &res);
        if (!s_an.run) break;                // stopping: touch neither the card nor dd
        if (rc == 0) {
            dd_write_sidecar(dd.an_track, &res);
            // adopt live ONLY if still the loaded track on that deck AND it is
            // STOPPED — never move a playing deck's grid out from under the PLL
            int d = dd.an_deck;
            if (d >= 0 && d < 2 && strcmp(dd.d[d].track, dd.an_track) == 0 && !dd.d[d].playing) {
                dd.d[d].grid_offset = res.grid;   // grid FIRST: track_bpm>20 is the loop-engage gate
                dd.d[d].bpm_raw    = res.bpm;
                dd.d[d].track_bpm  = res.bpm * (dd.d[d].feel > 0 ? dd.d[d].feel : 1.0f);
                dd_tl_update(&dd.d[d]);
            }
            dd.an_bpm = res.bpm;
            dd.an_last = 1;
        } else dd.an_last = 2;
        taskENTER_CRITICAL(&s_an_mux);
        int p = dd_an_take_pending();
        if (p < 0) { dd.an_running = false; dd.an_deck = -1; }
        else {
            dd.an_deck = p;
            strlcpy(dd.an_track, dd.d[p].track, sizeof(dd.an_track));
        }
        dd.an_progress = 0;
        taskEXIT_CRITICAL(&s_an_mux);
        if (p < 0) break;
    }
    // the queue-empty path cleared an_running under the lock; an unlocked
    // store here could clobber a new request that set it meanwhile (#93) —
    // only the abort path (run dropped) still needs clearing, under the lock
    if (!s_an.run) {
        taskENTER_CRITICAL(&s_an_mux);
        dd.an_running = false; dd.an_deck = -1;
        taskEXIT_CRITICAL(&s_an_mux);
    }
    worker_exit(&s_an);
}

// kick analysis for a freshly loaded UNSTAMPED track — stopped decks only
static void dd_maybe_analyze(int deck, bool force)
{
    deck &= 1;
    dd_deck_t *v = &dd.d[deck];
    if (!v->track[0] || v->track_bpm > 20.0f) return;   // empty or already stamped
    if (v->playing) return;                              // Arlo: only analyse a STOPPED track
    if (!s_dd_live) return;
    if (!force && !dd.auto_an) return;
    taskENTER_CRITICAL(&s_an_mux);
    bool queued = dd.an_running;
    // one at a time (SD bus + envelope). Queue THIS deck even when it is the one
    // being analysed: that run is for the track it just replaced, and its result
    // is dropped by the track-name check (code review 10.5)
    if (queued) dd.an_pending |= 1 << deck;
    else {
        dd.an_running = true;
        dd.an_deck = deck;
        strlcpy(dd.an_track, v->track, sizeof(dd.an_track));
        dd.an_progress = 0;
    }
    taskEXIT_CRITICAL(&s_an_mux);
    if (queued) return;
    // a task that just emptied the queue is one line from exiting: let it go
    worker_idle(&s_an, 500);
    if (!worker_spawn(&s_an, dd_analysis_task, "dd_an", 6144, NULL, 4, NULL)) {
        ESP_LOGE(TAG, "analyze task start failed (heap %u)",
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        dd.an_running = false;
        dd.an_deck = -1;
    }
}

// ---- UI-side controls -------------------------------------------------------
// B's source (UI task). The audio task makes the change (see the top of process()); this only makes sure
// B has its buffer first. That buffer is taken the first time B holds a track and kept until the machine stops.
bool dualdeck_set_b(int src)
{
    if (src < DD_B_NONE || src > DD_B_TRACK) return false;
    if (src == DD_B_TRACK && !dd.d[1].ring) {
        int16_t *r = heap_caps_malloc((size_t)DD_RING_FRAMES * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
        if (!r) { ESP_LOGE(TAG, "no PSRAM for deck 2's ring"); return false; }
        dd.d[1].ring = r;
    }
    dd.b_req = src + 1;
    return true;
}

int dualdeck_load_track(int deck, const char *name)
{
    dd_deck_t *v = &dd.d[deck & 1];
    if ((deck & 1) && !dualdeck_set_b(DD_B_TRACK)) return false;
    if ((deck & 1) && dd.bsrc == DD_B_TRACK && v->track[0]) dd.xf_home = true;   // replacing deck 2's track
    // the old loop window must not map the new file (deck_load_track does this) (#91)
    v->loop_active = false;
    v->rm_at = 0;
    v->playing = false;
    v->loading = true;
    v->track_bpm = 0;
    v->bpm_raw = 0;
    v->feel = 1.0f;
    v->grid_offset = 0;
    v->cue = 0;
    v->phase_int = 0;
    v->phase_offset = 0;               // new track, new grid: drop the re-anchor
    v->sync_slew = 0;
    v->arm_start = v->arm_stop = false;
    strlcpy(v->track, name, sizeof(v->track));

    // tempo truth = the sidecar stamp (deck-analyzed or sampler3 take);
    // no analysis engine here — unstamped tracks free-run
    char jp[64];
    sample_resolve_aux(name, ".JSN", jp, sizeof(jp));
    cJSON *root = readJSONFileAsCJSON(jp);
    if (root) {
        cJSON *j;
        // a sane tempo or none: an absurd hand-edited value read as unknown so
        // it is re-analysed; past ~2.6e6 beat_tf was 0 and rate_sm went NaN (#94)
        if ((j = cJSON_GetObjectItemCaseSensitive(root, "bpm")) && cJSON_IsNumber(j) &&
            j->valuedouble >= 20.0 && j->valuedouble <= 1000.0)
            v->bpm_raw = (float)j->valuedouble;
        if ((j = cJSON_GetObjectItemCaseSensitive(root, "grid")) && cJSON_IsNumber(j))
            v->grid_offset = (uint32_t)j->valuedouble;
        if ((j = cJSON_GetObjectItemCaseSensitive(root, "feel")) && cJSON_IsNumber(j) &&
            (j->valuedouble == 0.5 || j->valuedouble == 2.0))
            v->feel = (float)j->valuedouble;
        v->track_bpm = v->bpm_raw * v->feel;
        if ((j = cJSON_GetObjectItemCaseSensitive(root, "cue")) && cJSON_IsNumber(j) && j->valuedouble > 0)
            v->cue = (uint32_t)j->valuedouble;
        cJSON_Delete(root);
    }
    strlcpy(v->pending, name, sizeof(v->pending));
    v->track_req = true;   // reader opens + parks at the cue

    // an unstamped track can't loop (needs bpm+grid) — analyse it now while it's
    // stopped so it becomes loopable, exactly like the deck auto-analyses on load
    dd_maybe_analyze(deck & 1, false);
    return 0;
}

// SCRUB: snap to the nearest grid beat, then step whole beats, so a scrub
// during synced playback lands phase-true. Brief mute while the ring refills.
void dualdeck_seek_beats(int deck, int beats)
{
    dd_deck_t *v = &dd.d[deck & 1];
    if (!v->track[0] || !v->file_frames) return;
    // read the position BEFORE dropping the loop: without the loop the mapping
    // is linear from the loop's origin, and the scrub started from a frame the
    // listener never heard (the old Deck did it the other way round)
    uint32_t ff = dd_map(v, v->rpos_i);
    v->loop_active = false;               // a scrub exits the loop
    v->rm_at = 0;
    double beat = dd_beat_d(v);
    if (beat <= 0) beat = DD_RATE;        // no grid: 1 s steps
    double rel = (double)ff - (double)v->grid_offset;
    double idx = floor(rel / beat + 0.5);
    int64_t tgt = (int64_t)floor((double)v->grid_offset + (idx + beats) * beat + 0.5);
    if (tgt < 0) tgt = 0;
    if (tgt > (int64_t)v->file_frames - 1) tgt = (int64_t)v->file_frames - 1;
    v->loading = true;
    v->phase_int = 0;
    v->sync_slew = 0;
    v->seek_to = (uint32_t)tgt;
    v->snap = true;                       // land on the beat when the ring is back
    v->seek_req = true;                   // reader applies it; play state stays
}

// FEEL: a 140 that grooves at 70 is taste, not an analysis error. Kept in the
// track's sidecar. UI task only (it writes the card).
void dualdeck_set_feel(int deck, float f)
{
    dd_deck_t *v = &dd.d[deck & 1];
    if (f != 0.5f && f != 2.0f) f = 1.0f;
    v->feel = f;
    if (v->bpm_raw > 0) v->track_bpm = v->bpm_raw * f;
    dd_tl_update(v);                      // beats changed: the wrap point moves
    if (!v->track[0]) return;
    char jp[64];
    sample_resolve_aux(v->track, ".JSN", jp, sizeof(jp));
    sd_lock_take();
    cJSON *root = readJSONFileAsCJSON(jp);
    if (!root) root = cJSON_CreateObject();
    cJSON_DeleteItemFromObjectCaseSensitive(root, "feel");
    cJSON_AddNumberToObject(root, "feel", f);
    char *js = cJSON_Print(root);
    cJSON_Delete(root);
    if (js) { writeJSONFile(jp, js); free(js); }
    sd_lock_give();
}

// THE CUE: one per track, kept in its sidecar. A press puts it on the beat nearest the playhead (playing, or
// stopped after a scrub); a press while the playhead sits on the cue clears it back to the first downbeat.
// Starts, restarts and stops go to it. UI task only (it writes the card).
bool dualdeck_cue_toggle(int deck)
{
    dd_deck_t *v = &dd.d[deck & 1];
    if (!v->track[0] || !v->file_frames) return false;
    const double beat = dd_beat_d(v);
    double ff = (double)dd_map(v, v->rpos_i);
    if (beat > 0) ff = (double)v->grid_offset + floor((ff - (double)v->grid_offset) / beat + 0.5) * beat;
    if (ff < 1) ff = 1;
    if (ff > (double)v->file_frames - 1) ff = (double)v->file_frames - 1;
    const double d = ff - (double)dd_cue(v);
    const double near = beat > 0 ? beat * 0.5 : 2048.0;
    const bool clear = v->cue && d > -near && d < near;
    v->cue = clear ? 0 : (uint32_t)(ff + 0.5);
    if (v->cue == v->grid_offset) v->cue = 0;
    char jp[64];
    sample_resolve_aux(v->track, ".JSN", jp, sizeof(jp));
    sd_lock_take();
    cJSON *root = readJSONFileAsCJSON(jp);
    if (!root) root = cJSON_CreateObject();
    cJSON_DeleteItemFromObjectCaseSensitive(root, "cue");
    if (v->cue) cJSON_AddNumberToObject(root, "cue", (double)v->cue);
    char *js = cJSON_Print(root);
    cJSON_Delete(root);
    if (js) { writeJSONFile(jp, js); free(js); }
    sd_lock_give();
    return v->cue != 0;
}

// a BPM or grid set by hand in Setup: keep it with the track (it used to live
// only until the next load). UI task; the feel and anything else stay.
void dualdeck_stamp_save(int deck)
{
    dd_deck_t *v = &dd.d[deck & 1];
    if (!v->track[0] || v->bpm_raw <= 20.0f) return;
    bpm_result_t r = { .bpm = v->bpm_raw, .grid = v->grid_offset, .conf = 1.0f };
    sd_lock_take();
    dd_write_sidecar(v->track, &r);
    sd_lock_give();
}

// manual re-analysis (Setup > Analyze). Stopped decks only: the analyser yields
// the card to a playing deck, so on a playing one it would never finish.
void dualdeck_analyze(int deck)
{
    dd_deck_t *v = &dd.d[deck & 1];
    if (!v->track[0] || v->playing || dd.an_running) return;
    v->loop_active = false;
    v->track_bpm = 0;                     // "unstamped" is what queues it
    v->bpm_raw = 0;
    dd.an_last = 0;
    dd_maybe_analyze(deck & 1, true);
}

void dualdeck_arm_start(int deck) { dd.d[deck & 1].arm_start = true; }
void dualdeck_arm_stop(int deck)  { dd.d[deck & 1].arm_stop = true; }

// LOOP toggle for one deck (audio task via TR2; ordered writes make it safe
// from the UI/web side too) — the deck's STREAMED loop, transplanted.
//
// A window must hold a WHOLE number of clock pulses or every wrap shifts the
// phase and the PLL spends the loop fighting it. One pulse = 4/ppb quarters.
static int dd_min_q(void)
{
    float ppb = DD_PPB_EFF();
    int q = (ppb > 0) ? (int)(4.0f / ppb + 0.999f) : 4;
    return q < 1 ? 1 : q;
}

// LOOP KNOBS (deck parity, Arlo's call). While the FOCUSED deck is looping,
// CV6 becomes the loop WINDOW and CV7 the loop LENGTH — the deck's grammar,
// verbatim. On release both go back to filter/fader by PASS-THROUGH pickup: the
// knob is inert until it comes back THROUGH the value the engine is still using,
// so leaving a loop can never step the mix or slam the filter.
//   loop knobs:  -2 = grabbed (live), -1 = armed (dead until MOVED)
//   pickups:     -2 = live,           -1 = armed (dead until it CROSSES back)
#define DD_PICKUP  120        // counts of movement that grab a loop knob
#define DD_PASSTOL 90         // how close a knob must come to reclaim its param
#define DD_QHYST   40         // quantizer hysteresis: a grabbed loop knob parked on
                              // a bin EDGE must not strobe between two values on ADC
                              // noise (Arlo: "on the edge of a change point in the
                              // voltage" — length flipped rungs / window snapped slots
                              // with no touch). Hold the current bin until the knob is
                              // this many counts past its edge. > the ~±5 ADC ripple.
static trig_gate_t  s_tg[2];                 // TR1/TR2 gate state
static trig_combo_t s_tc;                    // the both-trig RESYNC gesture
static cvmed_t s_med[8];                     // per-channel median-of-5
static int s_focus_prev = -1;                // focus the knobs were last armed for
static float s_last_out[2][2];               // per-deck declick tails
static uint32_t s_tl_sig[2] = {0, 0};        // track-loop window signature
static int s_cv6_ref[2] = {-2, -2}, s_cv7_ref[2] = {-2, -2};   // loop window / length grabs
static int s_catch_x = 0, s_catch_f = 0;     // blocks of gentle catch-up after a borrow
static int s_xf_pick = 0, s_flt_pick = 0;    // fader/filter PICKUP pending after a loop borrow
static int s_mv6[2] = {0, 0}, s_mv7[2] = {0, 0};   // move debounce (ADC spikes)
static int s_c6_last[2] = {-1, -1};          // knob position the last move was made AT
static int s_len_idx[2] = {4, 4};            // ladder index while looping
static int s_win_idx[2] = {-1, -1};          // window SLOT index while looping (-1 = none)

// Six jobs, four knobs. The FIXED defaults give each of the four its own job and
// leave the two decks sharing the loop pair (focus arbitrates, dd_addressed) —
// give deck B its own channels and both decks go live at once, which is the whole
// point of the matrix. Loop LENGTH is CV8, not CV6: on the first prototype it had
// to share the filter's channel because CV8 was the clock input, and that sharing
// is exactly the borrow machinery below. The core clock defaults to CV4 now, so
// CV8 is free and the filter stops being borrowed at all.
const char *const dd_mtx_labels[DDM_N] = {
    "DJ filter", "Crossfade", "Loop Win A", "Loop Len A", "Loop Win B", "Loop Len B",
};
// TAPE'S ORDER (Arlo 12-19): the two loop knobs in the middle, as on Tape
// (K5 speed, K6 scrub, K7 length, K8 cutoff). Here K5 is the fader.
//   K5 crossfade   K6 loop window   K7 loop length   K8 DJ filter
static const int8_t dd_mtx_defaults[DDM_N] = { 7, 4, 5, 6, 5, 6 };
// one deck: K5 speed, K6 loop window, K7 loop length, K8 DJ filter (Tape's order)
const char *const dd_mtx_labels1[DDM_N1] = { "DJ filter", "Speed", "Loop Window", "Loop Length" };
static const int8_t dd_mtx_defaults1[DDM_N1] = { 7, 4, 5, 6 };

static void dd_reset_statics(void)
{
    memset(s_tg, 0, sizeof(s_tg));
    memset(&s_tc, 0, sizeof(s_tc));
    memset(s_med, 0, sizeof(s_med));
    memset(s_last_out, 0, sizeof(s_last_out));
    s_tl_sig[0] = s_tl_sig[1] = 0;
    s_focus_prev = -1;
    s_catch_x = s_catch_f = 0;
    s_xf_pick = s_flt_pick = 0;
    for (int i = 0; i < 2; i++) {
        s_cv6_ref[i] = s_cv7_ref[i] = -2;
        s_mv6[i] = s_mv7[i] = 0;
        s_c6_last[i] = -1;
        s_len_idx[i] = 4;
        s_win_idx[i] = -1;
    }
}

// a window move/resize takes effect AT THE READER'S FRONTIER: buffered audio
// plays out, the reader starts the new window, the cursor commits on arrival.
// Truncating the read-ahead to force it through faster STARVES the ring — and a
// starve freezes the cursor while the clock runs on, which is a phase slip.
static void dd_loop_remap(dd_deck_t *v, uint32_t new_start, uint32_t new_len)
{
    if (!v->loop_active || !new_len) return;
    if (new_start + new_len > v->file_frames) return;
    uint32_t base_len = v->rm_at ? v->rm_len : v->loop_len_fr;
    if (!base_len) return;
    // Under the lock the reader COMMITS a chunk under: read the frontier and
    // write the new window in one step. Without it the reader could commit a
    // chunk of the OLD window between the two, and that chunk then played as
    // the new one (a wrong slice of audio at every such move).
    portENTER_CRITICAL(&s_wpos_mux);
    uint32_t at = v->wpos;                        // first frame the reader writes
    // WHERE in the new window: where a loop of the NEW length would be by now
    // had it been running since the engage. Taking the offset from the previous
    // window instead forgot how many passes a short window had made, so going
    // 4 beats -> 1/2 beat -> 4 beats could come back half a beat off the clock
    // (lengths are a ladder of doublings, so every rung stays on the anchor).
    uint32_t off = (at - v->loop_anchor) % new_len;
    v->rm_at = 0;                                 // nothing half-written is ever "pending"
    v->rm_start = new_start;
    v->rm_len = new_len;
    v->rm_p0 = at - off;                          // phase carries across the switch
    v->rm_at = at ? at : 1;                       // 0 means "none"
    portEXIT_CRITICAL(&s_wpos_mux);
}
// the window in force for CONTROL purposes: the pending one if a move is
// scheduled. Comparing knobs against the COMMITTED window makes CV6 reschedule
// the same move forever, so it never commits (bench-caught on the deck).
static inline uint32_t dd_live_start(dd_deck_t *v){ return v->rm_at ? v->rm_start : v->loop_start; }
static inline uint32_t dd_live_len(dd_deck_t *v)  { return v->rm_at ? v->rm_len   : v->loop_len_fr; }

// THE ROUTING, in one place — now the shared matrix. Contextual mode overrides
// the sources from focus + loop status; fixed mode is the user's map verbatim.
// Everything downstream (the knob loop, the borrow test, the catch-up on release)
// reads these, so the two modes cannot drift apart.
//
// dd_ch() also answers -1 for OFF and for the CLOCK channel. A loop control on the
// clock reads the pulse train, not a knob: pulses grab the reference and the gaps
// between them remap the loop, which collapses it to a stutter within milliseconds
// (Arlo: "the loops are jumping around on their own"). One guard for all six
// destinations now, where there used to be two hand-placed ones.
static inline int dd_ch(int dest)
{
    int c = cvmtx_src(dd.mx, dest);
    if (c < 0 || c > 7) return -1;
    int clk = clock_core_src();
    return (clk >= 0 && clk <= 7 && c == clk) ? -1 : c;
}
// two controls collide only if BOTH are actually assigned — -1 == -1 is not a clash
static inline bool dd_same(int a, int b) { return a >= 0 && a == b; }

static inline int dd_eff_filt(void)      { return dd_ch(DDM_FILT); }
static inline int dd_eff_fader(void)     { return dd_ch(DDM_XFADE); }
static inline int dd_eff_lpos(int i)     { return dd_ch(DDM_LWIN(i)); }
static inline int dd_eff_llen(int i)     { return dd_ch(DDM_LLEN(i)); }

// CONTEXTUAL mode, applied once per block before anything reads the routing.
// The overrides sit ON TOP of src[] — the user's map is untouched underneath, so
// switching back to fixed restores it with no bookkeeping here.
static inline void dd_apply_knob_mode(void)
{
    if (dd.knob_mode != DD_KNOB_CTX || dd.ndecks != 2) { cvmtx_override_clear(dd.mx); return; }
    cvmtx_override(dd.mx, DDM_FILT,   5);          // CV6 — the house sweep
    cvmtx_override(dd.mx, DDM_XFADE,  6);          // CV7 — the fader
    cvmtx_override(dd.mx, DDM_LWIN_A, 5);
    cvmtx_override(dd.mx, DDM_LWIN_B, 5);
    // fader locked: the fader keeps CV7, so the length falls back to its map channel
    if (dd.fader_lock) {
        cvmtx_override(dd.mx, DDM_LLEN_A, CVM_NO_OVR);
        cvmtx_override(dd.mx, DDM_LLEN_B, CVM_NO_OVR);
    } else {
        cvmtx_override(dd.mx, DDM_LLEN_A, 6);
        cvmtx_override(dd.mx, DDM_LLEN_B, 6);
    }
}
// which decks' loop knobs are LIVE. Contextual: only the focused deck (the knobs
// physically are its loop's). Fixed: the focused deck, or any deck whose loop owns
// channels the other deck does not touch — that clause is what lets BOTH decks be
// looped and swept at once, and it is the whole point of the matrix.
static inline bool dd_addressed(int i)
{
    if (i == dd.focus) return true;
    if (dd.knob_mode == DD_KNOB_CTX) return false;
    int lp = dd_eff_lpos(i), ll = dd_eff_llen(i);
    int olp = dd_eff_lpos(!(i & 1)), oll = dd_eff_llen(!(i & 1));
    return !dd_same(lp, olp) && !dd_same(lp, oll)
        && !dd_same(ll, olp) && !dd_same(ll, oll);
}

void dualdeck_loop_toggle(int deck)
{
    dd_deck_t *v = &dd.d[deck & 1];
    if (v->loop_active) {
        // RELEASE. Rebase the mapping to LINEAR at the cursor's current file
        // frame. Everything the reader already buffered from here to the next
        // wrap maps identically under both mappings, so it stays valid — the
        // ring keeps playing and there is no duck.
        // Read the window the CURSOR is actually in: if a move is pending and the
        // cursor has passed rm_at, the pending window is the live one. Dropping a
        // loop right after moving it used to rebase on the OLD window's phase.
        uint32_t p = v->rpos_i;
        bool pend = (v->rm_at && p >= v->rm_at && v->rm_len);
        uint32_t lp0   = pend ? v->rm_p0   : v->map_p0;
        uint32_t lst   = pend ? v->rm_start : v->loop_start;
        uint32_t llen  = pend ? v->rm_len  : v->loop_len_fr;
        if (!llen) { v->rm_at = 0; v->loop_active = false; return; }
        uint32_t off = (p - lp0) % llen;
        uint32_t ff = lst + off;
        uint32_t valid_to = p + (llen - off);   // the next seam
        // a move still waiting ahead of the cursor: the ring past its switch point
        // already holds THAT window's audio, which a linear rebase would play as ours
        if (!pend && v->rm_at && (int32_t)(valid_to - v->rm_at) > 0) valid_to = v->rm_at;
        v->map_p0 = p;
        v->map_f0 = ff;
        v->rm_at = 0;
        v->loop_active = false;             // mapping written BEFORE the flag
        { portENTER_CRITICAL(&s_wpos_mux); if (v->wpos > valid_to) v->wpos = valid_to; portEXIT_CRITICAL(&s_wpos_mux); }
        // CATCH-UP only for a knob this loop ACTUALLY BORROWED. Under the current
        // defaults the loops never touch the fader, yet every release used to
        // degrade the live crossfader to a slow slew for 0.3 s for no reason.
        {
            int d = deck & 1;
            int lp = dd_eff_lpos(d), ll = dd_eff_llen(d);
            int fc = dd_eff_filt(), xc = (dd.ndecks == 2) ? dd_eff_fader() : -1;
            if (dd_same(lp, fc) || dd_same(ll, fc)) { s_catch_f = 420; s_flt_pick = 1; }
            if (dd_same(lp, xc) || dd_same(ll, xc)) { s_catch_x = 420; s_xf_pick = 1; }
        }
        s_cv6_ref[deck & 1] = s_cv7_ref[deck & 1] = -2;
        if (dd.ndecks == 1) cvmtx_rearm_dest(dd.mx, DDM_SPEED);
        if (!dd.loop_freeze) {
            // CATCH UP: jump to where playback WOULD be by now (a brief duck)
            uint64_t ph = (uint64_t)v->engage_ff + v->loop_adv;
            if (v->file_frames && ph >= v->file_frames) {
                if (v->tl_len) ph = v->tl_start + (ph - v->tl_start) % v->tl_len;
                else ph = v->file_frames - 1;
            }
            v->loading = true;
            v->phase_int = 0;
            v->sync_slew = 0;
            v->seek_to = (uint32_t)ph;
            v->snap = true;
            v->seek_req = true;
        }
        return;
    }
    // ENGAGE. Gates: mid-air states and gridless tracks can't loop.
    if (!v->playing || v->loading || v->seek_req ||
        v->track_bpm <= 20.0f || !v->file_frames) return;
    double beat = dd_beat_d(v);
    if (beat < 1.0) return;
    uint32_t ff = dd_map(v, v->rpos_i);
    if (ff >= v->file_frames) return;
    // anchor on the grid beat AT OR BEFORE the cursor (floor, not nearest): the
    // window must CONTAIN the cursor or the mapping can't stay continuous
    double bidx = floor(((double)ff - (double)v->grid_offset) / beat);
    int64_t st = (int64_t)floor((double)v->grid_offset + bidx * beat + 0.5);
    if (st > (int64_t)ff) st = (int64_t)floor((double)v->grid_offset + (bidx - 1.0) * beat + 0.5);
    if (st < 0) st = 0;
    // clamp the Setup ladder to a whole clock pulse, then to the TRACK (the
    // ring is no longer the ceiling — the window streams)
    int minq = dd_min_q();
    int k = 0;
    while (k < DD_LOOP_STEPS - 1 && dd_loop_q[k] < dd.loop_len_beats) k++;
    while (k < DD_LOOP_STEPS - 1 && dd_loop_q[k] < minq) k++;
    uint32_t len = dd_q_frames(beat, dd_loop_q[k]);
    while (len > 0 && st + (int64_t)len > (int64_t)v->file_frames &&
           k > 0 && dd_loop_q[k - 1] >= minq) {
        k--;
        len = dd_q_frames(beat, dd_loop_q[k]);
    }
    if (!len || st + (int64_t)len > (int64_t)v->file_frames) return;
    // The window may be SHORTER than a beat, in which case the cursor's offset
    // into the beat can exceed the whole window. Slide the start forward by
    // whole windows so the cursor lands INSIDE it (still phase-true: the start
    // stays beat + n*window, and a window is a whole number of clock pulses).
    // Getting this wrong on the deck put wpos BEHIND rpos, the unsigned lead
    // underflowed, and the reader stopped filling forever — a permanent starve.
    if ((uint32_t)(ff - (uint32_t)st) >= len)
        st += (int64_t)(((uint32_t)(ff - (uint32_t)st)) / len) * (int64_t)len;
    if (st + (int64_t)len > (int64_t)v->file_frames) return;
    uint32_t off = ff - (uint32_t)st;             // cursor's offset into the window
    v->loop_start = (uint32_t)st;
    v->loop_len_fr = len;
    v->loop_beats = dd_loop_q[k];                 // QUARTER-beats (UI formats it)
    s_len_idx[deck & 1] = k;
    s_cv6_ref[deck & 1] = s_cv7_ref[deck & 1] = -1;   // dead until MOVED, so engaging
    s_mv6[deck & 1] = s_mv7[deck & 1] = 0;            // can't fling the window
    s_c6_last[deck & 1] = -1;
    s_win_idx[deck & 1] = -1;
    v->engage_ff = ff;
    v->loop_adv = 0;
    v->map_p0 = v->rpos_i - off;                  // keeps map(rpos) == ff
    v->loop_anchor = v->map_p0;
    v->rm_at = 0;                                 // no stale scheduled window
    v->loop_active = true;                        // set LAST (write ordering)
    // the read-ahead stays valid up to the first seam; the reader wraps there
    uint32_t valid_to = v->map_p0 + len;
    { portENTER_CRITICAL(&s_wpos_mux); if (v->wpos > valid_to) v->wpos = valid_to; portEXIT_CRITICAL(&s_wpos_mux); }
}

// RESYNC — the shared both-trig gesture (Arlo: "long press both tr1 tr2 forces
// resync of the pll with beat landing on release"). Applied to the FOCUSED deck,
// like every other trig here. The track slides to the nearest beat by a capped
// RATE BEND (never a seek — nothing drops), and the PLL's LOCK POINT moves with
// it, or the loop would quietly haul the beat back to the grid stamp and undo
// the gesture. This is also the manual nudge, and it costs no knob.
void dualdeck_resync(int deck)
{
    dd_deck_t *v = &dd.d[deck & 1];
    if (!v->playing || !v->track[0] || !v->file_frames || v->track_bpm <= 20.0f) return;
    double beat = dd_beat_d(v);
    if (beat < 1.0) return;
    double rel = (double)dd_map(v, v->rpos_i) - (double)v->grid_offset;
    double off = rel - floor(rel / beat) * beat;
    // nearer beat: the pull is never more than half a beat, so the bend is inaudible
    v->sync_slew = (off <= beat * 0.5) ? -(float)off : (float)(beat - off);
    double cb; float pf, ppb;
    if (dd_clock_beats(&cb, &pf, &ppb)) {
        // the release instant IS the beat: the lock point becomes the clock's
        // beat phase right now (kept in PULSES, like the encoder nudge)
        double po = cb + (double)(DD_LAG_LEAD_FR / pf / ppb);
        po -= floor(po);
        v->phase_offset = (float)(po * ppb);
    }
    v->phase_int = 0;                  // start the new lock clean
}

// ---- engine helpers ----------------------------------------------------------
// The clock as a RUNNING BEAT COUNT (Tape's tp_clock_beats): accepted pulses
// plus the fraction since the last one, over pulses-per-beat. *pf = frames per
// pulse, sub-frame exact. False = no lock.
static bool dd_clock_beats(double *beats, float *pf_out, float *ppb_out)
{
    const clockin_t *c = clock_core();
    float pf = clock_core_pulse_frames(), ppb = DD_PPB_EFF();
    if (!c->clk.locked || pf < 8.0f || ppb <= 0) return false;
    float fr = (float)c->clk.since / pf;
    if (fr > 1.0f) fr = 1.0f;                    // a late pulse: hold at the boundary
    *beats = ((double)clock_core_pulses() + (double)fr) / (double)ppb;
    *pf_out = pf; *ppb_out = ppb;
    return true;
}
// fire the armed transport ops for one deck (called ON the bar boundary, or
// immediately when free-running with no clock)
static void deck_fire(int i)
{
    dd_deck_t *v = &dd.d[i];
    if (v->arm_stop) {
        v->arm_stop = false;
        v->arm_start = false;
        v->loop_active = false;        // stop exits the loop
        v->rm_at = 0;
        v->sync_slew = 0;              // no stale bend across a re-cue
        v->playing = false;
        // re-park at the cue so the next start is instant
        v->loading = true;
        v->seek_to = dd_cue(v);
        v->seek_req = true;
        return;
    }
    if (v->arm_start) {
        v->arm_start = false;
        v->loop_active = false;        // a restart exits the loop
        v->rm_at = 0;
        v->sync_slew = 0;
        if (!v->track[0] || !v->file_frames) return;
        // "parked at the cue" is a question about the FILE position, not the
        // playback counter (the deck's hard lesson: counters carry a seek skew)
        if (v->playing || dd_map(v, v->rpos_i) != dd_cue(v) || v->loading) {
            // restart / not parked: full seek protocol (brief refill mute)
            v->loading = true;
            v->seek_to = dd_cue(v);
            v->seek_req = true;
        }
        v->phase_int = 0;
        v->playing = true;
        // TAKEOVER is opt-in now (Arlo: "it probably shouldn't auto crossfade
        // like that") — at fade_beats < 0 a deck start never touches the fader;
        // the mix is yours and starting a deck is purely a transport act.
        if (dd.fade_beats < 0 || dd.ndecks != 2) { /* off: the fader stays exactly where you left it */ }
        else if (dd.fade_beats > 0 && clock_core()->clk.locked && clock_core()->clk.period > 0) {
            float fade_frames = (float)clock_core()->clk.period * DD_PPB_EFF() * (float)dd.fade_beats;
            dd.auto_target = (i == 0) ? 0.0f : 1.0f;
            dd.auto_step = (fade_frames > 1) ? (float)(MACHINE_BLOCK / 2) / fade_frames : 1.0f;
            dd.auto_active = true;
            dd.manual = false;
            dd.xf_ref = dd.xf_cv;      // grab latch reference
            dd.grab_run = 0;
        } else if (dd.fade_beats == 0) {
            // cut: snap (still slewed a little in the block loop — no click)
            dd.auto_target = (i == 0) ? 0.0f : 1.0f;
            dd.auto_step = 1.0f;
            dd.auto_active = true;
            dd.manual = false;
            dd.xf_ref = dd.xf_cv;
            dd.grab_run = 0;
        }
    }
}

// BEAT-LEVEL LOCK: how far the track's beat is from the clock's, in clock
// beats (+ = the track is behind). The old loop compared phase inside ONE
// CLOCK PULSE, so the track's beat settled on whichever pulse was nearest: a
// beat could sit one, two or three sixteenths off the clock's beat, for good
// (measured +117 / +143 / +222 ms). Both sides are counted in BEATS now: the
// clock from the core's pulse count (as Tape does), the track from its FILE
// position on the grid — the file position, not the playback counter, which
// carries a seek/loop skew. False = nothing to lock to.
static bool dd_lock_err(dd_deck_t *v, float m, double *e_out, float *pf_out, float *ppb_out)
{
    double beat = dd_beat_d(v), cb;
    float pf, ppb;
    if (beat < 1.0 || !dd_clock_beats(&cb, &pf, &ppb)) return false;
    double tb = ((double)dd_map(v, v->rpos_i) + (double)v->rpos_q * (1.0 / 4294967296.0) - (double)v->grid_offset)
                / (beat * (double)m);
    double e = cb - tb - (double)(v->phase_offset / ppb) + (double)(DD_LAG_LEAD_FR / pf / ppb);
    // the lock repeats every clock beat — or every half beat at double speed,
    // or every loop pass when the window is shorter than that (a 1/4-beat loop
    // puts its start on every sixteenth). The window is the one the CURSOR is
    // in: a resize still waiting at the reader's frontier must not change the
    // rule yet, or the wait reads as half a beat of error and bends the pitch.
    double w = (m > 1.5f) ? 0.5 : 1.0;
    if (v->loop_active) {
        uint32_t ll = (v->rm_at && v->rpos_i >= v->rm_at && v->rm_len) ? v->rm_len : v->loop_len_fr;
        double lw = (double)ll / (beat * (double)m);
        if (lw > 0.0 && lw < w) w = lw;
    }
    e -= w * floor(e / w + 0.5);
    *e_out = e; *pf_out = pf; *ppb_out = ppb;
    return true;
}

// the one-deck speed knob while synced: half / straight / double
static inline float dd_speed_m(void)
{
    if (dd.ndecks != 1 || !dd.sync) return 1.0f;
    return dd.pitch_cv < 1024 ? 0.5f : dd.pitch_cv > 3072 ? 2.0f : 1.0f;
}

// one deck's PLL rate for this block. m = the one-deck speed knob while synced
// (half / straight / double, snapped so the lock stays meaningful).
static float deck_rate(dd_deck_t *v)
{
    float rate = 1.0f;
    float m = 1.0f;
    // DECK 1 MAY RUN FREE with a deck 2 present too (Arlo 12-25). Its speed is then where the knob left it:
    // with two decks that knob is the fader. Deck 2 always follows the clock.
    if (v == &dd.d[0] && !dd.sync) {
        {
            // free run: the knob is continuous, with a unity plateau around noon
            int pc = dd.pitch_cv;
            if (pc >= 1843 && pc <= 2253) rate = 1.0f;
            else if (pc > 2253) rate = 1.0f + (float)(pc - 2253) / 1842.0f;
            else                rate = 0.5f + (float)pc / 1843.0f * 0.5f;
            v->phase_int = 0;
            v->phase_err = 0;
            dd.speed_mult = 1.0f;
            v->rate_sm += 0.08f * (rate - v->rate_sm);
            v->rate = v->rate_sm;
            return v->rate_sm;
        }
    }
    if (dd.ndecks == 1) {
        m = dd_speed_m();
        dd.speed_mult = m;
    }
    double beat = dd_beat_d(v), e;
    float pf, ppb;
    if (dd_lock_err(v, m, &e, &pf, &ppb)) {
        float base = (float)(beat * (double)m / (double)ppb) / pf;   // track frames per clock frame
        float err = (float)e * ppb;                  // in PULSES: the loop's own unit
        // A SEEK IN FLIGHT (loop release, scrub): the cursor stands still while the card is read, so the
        // error only measures the wait. Fed to the loop it wound the integrator up (measured on the unit
        // 12-21: beats 5 to 10 ms early for a bar after a release). The snap puts the cursor on the beat
        // when the ring is back; until then there is nothing to correct.
        if (v->loading || v->seek_req) { err = 0.0f; v->phase_int = 0; }
        // far off (a scrub, a tempo jump): pull in at a fixed bend rather than
        // one that grows with the distance — at most 8 % + the integrator
        float ec = err > 1.0f ? 1.0f : (err < -1.0f ? -1.0f : err);
        // leaky PI (deck constants — instrument-verified there)
        v->phase_int = v->phase_int * 0.9999f + 0.0002f * ec;
        if (v->phase_int > 0.04f) v->phase_int = 0.04f;
        else if (v->phase_int < -0.04f) v->phase_int = -0.04f;
        rate = base * (1.0f + 0.08f * ec + v->phase_int);
        v->phase_err = err;
    } else {
        rate = m;              // no clock yet: play straight (times the speed knob)
        v->phase_int = 0;
        v->phase_err = 0;
    }
    if (rate < 0.25f) rate = 0.25f;
    if (rate > 2.5f) rate = 2.5f;
    v->rate_sm += 0.08f * (rate - v->rate_sm);
    v->rate = v->rate_sm;
    return v->rate_sm;
}

// ---- lifecycle ----------------------------------------------------------------
// EVERY file-static that carries state across process() calls must be reset here.
// They survive a machine SWITCH otherwise: a gate held low while you switch away
// leaves tg[].held > 0, and switching back emits a phantom release — the deck arms
// or the loop toggles by itself.
static void dd_reset_statics(void);

static esp_err_t dd_start_n(int nd)
{
    // a reader that outlived the last stop() still reads dd: never memset under it
    if (!worker_idle(&s_rd, 3000)) { ESP_LOGE(TAG, "old reader still running"); return ESP_ERR_INVALID_STATE; }
    if (!worker_idle(&s_an, 3000)) { ESP_LOGE(TAG, "old analysis still running"); return ESP_ERR_INVALID_STATE; }
    memset(&dd, 0, sizeof(dd));
    dd_reset_statics();
    dd.ndecks = (nd == 1) ? 1 : 2;
    dd.bsrc = (nd == 1) ? DD_B_NONE : DD_B_TRACK;
    dd.sync = true;
    dd.tloop = true;
    dd.auto_an = true;
    dd.loop_freeze = (dd.ndecks == 2);   // each machine keeps the release it had
    dd.pitch_cv = 2048;
    dd.speed_mult = 1.0f;
    dd.in_mute = false; dd.in_gain = 1.0f; dd.xf_home = false;
    dd.d[0].feel = dd.d[1].feel = 1.0f;
    dd.d[1].rate = dd.d[1].rate_sm = 1.0f;
    for (int i = 0; i < dd.ndecks; i++) {
        dd.d[i].ring = heap_caps_malloc((size_t)DD_RING_FRAMES * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
        if (!dd.d[i].ring) {
            ESP_LOGE(TAG, "PSRAM ring alloc failed (deck %d)", i);
            free(dd.d[0].ring); dd.d[0].ring = NULL;
            return ESP_ERR_NO_MEM;
        }
        dd.d[i].rate = 1.0f;
        dd.d[i].rate_sm = 1.0f;
    }
    dd.fade_beats = -1;             // takeover OFF by default
    dd.loop_len_beats = 16;         // QUARTER-beats = 4 beats (ladder v2)
    dd.layout = DD_LAY_V;           // stacked single-decks
    // DEFAULTS: the loops never touch the FADER, and never touch the CLOCK. The
    // crossfader (CV7) stays live at all times — Arlo, in performance: "cant access
    // the crossfader on non looped deck2"; a dead fader mid-blend is worse than any
    // knob shortage. The loop's LENGTH used to share the FILTER's channel, so a loop
    // borrowed the filter — frozen, harmless, handed back by catch-up. It has CV8 of
    // its own now: CV8 was the CLOCK input when that compromise was made, and the
    // core clock has defaulted to CV4 since. The borrow machinery stays, because
    // sharing is still one assignment away and it is what makes both decks workable
    // at once, but nothing in the defaults triggers it any more.
    //
    // FIXED is now the default. Contextual mode existed because the first
    // prototype had two usable knobs; on four it only takes routing away.
    dd.knob_mode = DD_KNOB_FIXED;
    dd.fader_lock = false;
    cvmtx_init(&dd.mtx1, dd_mtx_labels1, DDM_N1, dd_mtx_defaults1);
    cvmtx_init(&dd.mtx2, dd_mtx_labels, DDM_N, dd_mtx_defaults);
    dd.mx = (dd.ndecks == 1) ? &dd.mtx1 : &dd.mtx2;
    // the DJ filter is the one plain value knob here, so it uses the widget's
    // CATCH (was s_flt_pick, 60 counts). The fader keeps its own pickup because
    // that is entangled with the takeover-fade state machine, and the loop knobs
    // keep theirs because it lives in the QUANTIZED domain — a rung index and a
    // start-beat slot, not a value — which no generic takeover can express.
    for (int k = 0; k < 2; k++) {
        cvmtx_t *m = k ? &dd.mtx2 : &dd.mtx1;
        cvmtx_set_takeover(m, DDM_FILT, CVM_TK_CATCH);
        cvmtx_set_catch_tol(m, DDM_FILT, 60.0f / 4096.0f);
    }
    // performance moves, not patch edits — and the four loop destinations plus the
    // fader are read raw, so the widget's own liveness must not flag the autosave
    dd.mtx2.nodirty = (1u << DDM_XFADE) | (1u << DDM_LWIN_A) | (1u << DDM_LLEN_A)
                    | (1u << DDM_LWIN_B) | (1u << DDM_LLEN_B);
    // one deck: the speed knob is a plain value knob like the filter: CATCH, so it
    // never jumps the tempo when a preset or a loop hands it back
    cvmtx_set_takeover(&dd.mtx1, DDM_SPEED, CVM_TK_CATCH);
    cvmtx_set_catch_tol(&dd.mtx1, DDM_SPEED, 60.0f / 4096.0f);
    dd.mtx1.nodirty = (1u << DDM_LWIN_A) | (1u << DDM_LLEN_A);
    dd.xf = 0.0f;
    dd.filt_cv[0] = dd.filt_cv[1] = 2048;   // both filters start CENTRE (off), not a heavy LP at 0
    dd.manual = true;
    dd.an_deck = -1;                        // memset zeroed it to 0, a valid deck idx
    s_chunk = heap_caps_malloc(4096 * 2 * sizeof(int16_t), MALLOC_CAP_DMA);
    s_tail  = heap_caps_malloc(DD_XFADE * 2 * sizeof(int16_t), MALLOC_CAP_DMA);
    if (!s_chunk || !s_tail ||
        !worker_spawn(&s_rd, reader_task, "dd_reader", 4096, NULL, 6, NULL)) {
        ESP_LOGE(TAG, "%s", (s_chunk && s_tail) ? "reader task create failed" : "DMA buffer alloc failed");
        heap_caps_free(s_chunk); s_chunk = NULL;
        heap_caps_free(s_tail);  s_tail = NULL;
        free(dd.d[0].ring); dd.d[0].ring = NULL;
        free(dd.d[1].ring); dd.d[1].ring = NULL;
        return ESP_ERR_NO_MEM;
    }
    audio_status_set_voices(dd.ndecks == 1 ? "deck" : "doubledecker", "");
    s_dd_live = true;
    return ESP_OK;
}
static esp_err_t dualdeck_start(void) { return dd_start_n(2); }
static esp_err_t deck1_start(void)    { return dd_start_n(1); }

static void dualdeck_stop(void)
{
    s_dd_live = false;
    // the analysis never touches the rings: abort it first, and a run that won't
    // stop only blocks the next start() (which would memset dd under it)
    if (!worker_stop(&s_an, 3000)) ESP_LOGE(TAG, "analysis still running after stop");
    dd.d[0].playing = dd.d[1].playing = false;
    // a reader parked on sd_lock can outlive any wait: leak rather than free under it
    if (!worker_stop(&s_rd, 3000)) { ESP_LOGE(TAG, "reader did not stop; leaking rings"); return; }
    heap_caps_free(s_chunk); s_chunk = NULL;
    heap_caps_free(s_tail);  s_tail = NULL;
    free(dd.d[0].ring); dd.d[0].ring = NULL;
    free(dd.d[1].ring); dd.d[1].ring = NULL;
}

// ---- process --------------------------------------------------------------------
static void dualdeck_process(int32_t out[MACHINE_BLOCK],
                             const int32_t in[MACHINE_BLOCK],
                             const machine_io_t *io)
{
    if (!dd.d[0].ring) return;
    // ---- B COMES AND GOES HERE (asked for by the UI task, dualdeck_set_b). Any change first pulls the fader
    // to A over about 35 ms, so B never arrives or leaves at level; the fader then waits at A until the knob
    // is brought there (the pickup), and bringing B in is the player's move.
    bool b_moving = false;
    if (dd.b_req && dd.b_req - 1 == dd.bsrc) dd.b_req = 0;      // already there: the fader is left alone
    if (dd.b_req) {
        if (dd.ndecks == 2 && dd.xf > 0.0f) {
            dd.xf -= 0.04f;
            if (dd.xf < 0.0f) dd.xf = 0.0f;
            b_moving = true;
        } else {
            const int s = dd.b_req - 1;
            if (dd.bsrc == DD_B_TRACK && s != DD_B_TRACK && dd.d[1].track[0] && dd.d[1].ring) {
                dd.d[1].arm_stop = true;            // B's track stops and parks at its cue
                deck_fire(1);
            }
            dd.bsrc = s;
            dd.in_mute = false;
            const int n = (s == DD_B_NONE) ? 1 : 2;
            if (n != dd.ndecks) {
                dd.mx = (n == 1) ? &dd.mtx1 : &dd.mtx2;
                cvmtx_rearm(dd.mx);                 // the knobs mean something else now: none may jump
                dd.ndecks = n;
            }
            dd.xf = 0.0f;
            dd.auto_active = false;
            dd.manual = true;
            s_xf_pick = 1;
            dd.b_req = 0;
        }
    }
    // A NEW TRACK ON DECK 2 (Arlo 12-25): the same move, so the new track never arrives at level
    if (dd.xf_home && !dd.b_req) {
        if (dd.ndecks == 2 && dd.xf > 0.0f) {
            dd.xf -= 0.04f;
            if (dd.xf < 0.0f) dd.xf = 0.0f;
            b_moving = true;
        } else {
            if (dd.ndecks == 2) { dd.auto_active = false; dd.manual = true; s_xf_pick = 1; }
            dd.xf_home = false;
        }
    }
    const int nd = dd.ndecks;
    const bool line = (dd.bsrc == DD_B_LINE);
    if (nd == 2 && dd.bsrc == DD_B_TRACK && !dd.d[1].ring) return;
    if (nd == 1) dd.focus = 0;
    const int frames = MACHINE_BLOCK / 2;

    // ---- trig gates: the UNIFIED grammar on the FOCUSED deck (Arlo:
    // consistency with deck/tracker beats per-deck trigs). TR1 tap =
    // quantized start/restart, TG_HOLD = quantized stop; TR2 press = LOOP
    // toggle (beat-true), held past 0.6 s = momentary (long release exits).
    int fo = dd.focus;
    bool d1 = !(io->trig_level & 1), d2 = !(io->trig_level & 2);
    tg_event_t e1 = trig_gate_step_ex(&s_tg[0], d1, io->trig_rising & 1, frames);
    tg_event_t e2 = trig_gate_step_ex(&s_tg[1], d2, io->trig_rising & 2, frames);
    // BOTH-TRIG RESYNC on the focused deck. It arms at 0.35 s — ahead of either
    // gate's own 0.6 s hold — and while it owns the trigs their individual
    // events are swallowed, or the same gesture would also stop the deck and
    // flip its loop on the way past.
    tc_event_t ec = trig_combo_step(&s_tc, d1, d2, frames);
    dd.tr_held = (uint8_t)((s_tg[0].held > 6600 ? 1 : 0) | (s_tg[1].held > 6600 ? 2 : 0));   // for the button line
    const bool tr_ok = !(line && fo == 1);          // the line input has no transport
    if (!tr_ok && e1 == TG_REL_SHORT) dd.in_mute = !dd.in_mute;   // TR1 on the line input: mute
    if (ec == TC_FIRE && tr_ok) dualdeck_resync(fo);
    if (ec == TC_ARMED && tr_ok) dd.d[fo].resync_armed = true;
    if (!trig_combo_busy(&s_tc) && tr_ok) {
        dd.d[0].resync_armed = dd.d[1].resync_armed = false;
        if (e1 == TG_HOLD) dualdeck_arm_stop(fo);
        else if (e1 == TG_REL_SHORT) dualdeck_arm_start(fo);
        // TR2 engages the loop ON PRESS (instant, beat-true) — but the RESYNC
        // gesture is TR1+TR2 held together, and the combo only arms at 0.35 s. So a
        // resync used to flip the loop on its way IN, before the gesture was even
        // recognised. If the other gate is already down, this is a combo forming,
        // not a loop press.
        bool combo_forming = d1;
        if (!combo_forming && (e2 == TG_PRESS || e2 == TG_REL_LONG)) dualdeck_loop_toggle(fo);
    }

    // ---- shared clock + bar phase. An accepted pulse advances the counter;
    // the bar boundary is every 4 beats' worth of pulses. With no lock, armed
    // ops fire immediately (free-run behaviour).
    // the CORE clock is ticked before process() (clock.h). The bar is counted
    // on the SAME pulse count the lock uses, so "the bar" here is the bar the
    // track's beat is locked to (it was a private count that restarted on every
    // relock, and fired on pulse 1 rather than pulse 0).
    bool pulse = clock_core_edge();
    uint32_t per_bar = (uint32_t)(DD_PPB_EFF() * 4.0f + 0.5f);
    if (per_bar < 1) per_bar = 1;
    dd.pulses = clock_core_pulses();
    bool bar_edge = pulse && clock_core()->clk.locked && (dd.pulses % per_bar) == 0;
    if (bar_edge || !clock_core()->clk.locked) { deck_fire(0); if (nd == 2) deck_fire(1); }

    // ---- LOOP KNOBS: while the FOCUSED deck loops, CV6/CV7 belong to the loop
    // (window / length) — the same deck the trigs address. Everything is done on
    // the LIVE (pending-aware) window, or a move reschedules itself forever.
    // MEDIAN-OF-5 on every channel (cvsmooth.h). The ADC throws lone outliers — a
    // channel sits at a steady 1221 and then reports ONE sample of 4 — and the
    // fader multiplies the WHOLE mix, so a single spike is a broadband click on
    // both decks. A median rejects the outlier; slewing only smears it.
    int cvv[8];
    for (int k = 0; k < 8; k++) cvv[k] = cvmed_step(&s_med[k], io->cv[k]);
    // routing first: everything below reads dd_eff_*(), which reads the matrix
    dd_apply_knob_mode();
    { int cs = clock_core_src(); dd.mx->skip_src = (cs >= 0 && cs <= 7) ? (int8_t)cs : -1; }

    // ---- WHAT DO THE KNOBS MEAN RIGHT NOW. A loop BORROWS a knob when it shares
    // that knob's channel AND the loop is actually being addressed — in contextual
    // mode that is the focused deck's loop taking CV6/CV7; in fixed mode it is
    // whatever the matrix says. A loop that is NOT addressed cannot borrow anything,
    // so an unfocused deck's loop can no longer freeze your filter.
    int flt_ch = dd_eff_filt(), fad_ch = (nd == 2) ? dd_eff_fader() : -1;
    int c_fad = (fad_ch >= 0) ? cvv[fad_ch] : dd.xf_cv;
    // an UNASSIGNED control is not merely un-borrowed, it is dead: freeze it
    bool flt_taken = (flt_ch < 0), fad_taken = (fad_ch < 0);
    for (int i = 0; i < nd; i++) {
        if (!dd.d[i].loop_active || !dd_addressed(i)) continue;
        int lp = dd_eff_lpos(i), ll = dd_eff_llen(i);
        if (dd_same(lp, flt_ch) || dd_same(ll, flt_ch)) flt_taken = true;
        if (dd_same(lp, fad_ch) || dd_same(ll, fad_ch)) fad_taken = true;
    }

    // ---- LOOP KNOBS, per deck. A deck answers its loop knobs when it is FOCUSED,
    // or when it owns CHANNELS THE OTHER DECK DOES NOT — that is the whole point of
    // the matrix. On the default wiring the two decks share CV6/CV7, so without the
    // focus gate a knob drove whichever deck happened to be looping, no matter which
    // one you were pointed at (Arlo: "loop mode is affected even if the other deck is
    // highlighted"). Give the loops their own channels and both decks go live at once.
    //
    // Switching focus RE-ARMS both decks' knobs: the deck you just left keeps its
    // loop exactly as it was ("leave the loop in state"), and the deck you just
    // arrived at will not jump when the knob is nowhere near its window — it stays
    // dead until you MOVE it.
    // ANY context change re-arms the loop knobs: focus moving, the focused deck's
    // loop engaging or releasing, the knob mode itself changing — or a loop control
    // being RE-TARGETED to another channel, from the matrix page, the web editor or
    // a preset load. A knob whose MEANING just changed must be dead until it MOVES,
    // or its resting position is instantly read as a window/length command and the
    // loop jumps. Folding the routing in here is what replaced the CV Map page's
    // dualdeck_rearm_loop_knobs() call, and unlike it, it cannot be bypassed.
    int ctx_sig = dd.focus | (dd.d[0].loop_active ? 2 : 0) | (dd.d[1].loop_active ? 4 : 0)
                | (dd.knob_mode << 3) | (dd.fader_lock ? 16 : 0) | (nd == 2 ? (1 << 28) : 0);
    for (int i = 0; i < nd; i++)                      // 4 bits each, -1 -> 0
        ctx_sig |= ((dd_eff_lpos(i) + 1) << (5 + 8 * i))
                |  ((dd_eff_llen(i) + 1) << (9 + 8 * i));
    if (ctx_sig != s_focus_prev) {
        // focus flipped -> CV6 now sweeps the OTHER deck's filter: pick it up so
        // it doesn't snap (bit 0 of ctx_sig is dd.focus)
        if (s_focus_prev >= 0 && (ctx_sig & 1) != (s_focus_prev & 1)) s_flt_pick = 1;
        s_focus_prev = ctx_sig;
        for (int i = 0; i < 2; i++) {
            if (dd.d[i].loop_active) { s_cv6_ref[i] = -1; s_cv7_ref[i] = -1; }
            s_mv6[i] = s_mv7[i] = 0;
            s_c6_last[i] = -1;
            s_win_idx[i] = -1;
        }
    }
    for (int i = 0; i < nd; i++) {
        dd_deck_t *v = &dd.d[i];
        if (!v->loop_active || v->track_bpm <= 20.0f || !v->file_frames) continue;
        if (!dd_addressed(i)) continue;             // not addressed: leave its loop be
        int lp = dd_eff_lpos(i), ll = dd_eff_llen(i);
        double beat = dd_beat_d(v);
        if (beat < 1.0) continue;
        // dd_ch() has already ruled out OFF and the clock channel (see there —
        // a loop control on the pulse train collapses the loop to a stutter)
        bool pos_ok = (lp >= 0), len_ok = (ll >= 0);
        int c6 = pos_ok ? cvv[lp] : 0;         // window position
        int c7 = len_ok ? cvv[ll] : 0;         // window length
        // PICKUP (contextual, Arlo): on entering loop mode the knobs are ARMED
        // (s_cv*_ref == -1) and INERT — each takes over (-> -2, live) only when
        // its quantized value REACHES the live one (length rung / start beat),
        // so the first touch never jumps the loop.
        if (!pos_ok && !len_ok) continue;      // both on the clock: nothing to do
        // CV len = the ladder rung: pick up at the live length, then track.
        if (len_ok && (s_cv7_ref[i] == -1 || s_cv7_ref[i] == -2)) {
            int minq = dd_min_q();
            int ni = (int)((uint64_t)c7 * DD_LOOP_STEPS / 4096);
            if (ni >= DD_LOOP_STEPS) ni = DD_LOOP_STEPS - 1;
            // hold the current rung until the knob is DD_QHYST past its bin edge
            {
                int cur = s_len_idx[i];
                int lo = (int)((uint64_t)cur * 4096 / DD_LOOP_STEPS);
                int hi = (int)((uint64_t)(cur + 1) * 4096 / DD_LOOP_STEPS);
                if (c7 >= lo - DD_QHYST && c7 < hi + DD_QHYST) ni = cur;
            }
            while (ni < DD_LOOP_STEPS - 1 && dd_loop_q[ni] < minq) ni++;
            if (s_cv7_ref[i] == -1) {
                if (ni == s_len_idx[i]) s_cv7_ref[i] = -2;          // knob reached live length: pick up
            } else if (ni != s_len_idx[i] && ++s_mv7[i] >= 3) {
                s_mv7[i] = 0;
                uint32_t nl = dd_q_frames(beat, dd_loop_q[ni]);
                uint32_t cs = dd_live_start(v);
                if (nl && cs + nl <= v->file_frames) {
                    s_len_idx[i] = ni;
                    v->loop_beats = dd_loop_q[ni];
                    if (dd.loop_len_beats != dd_loop_q[ni]) { dd.loop_len_beats = dd_loop_q[ni]; machine_state_dirty(); }
                    dd_loop_remap(v, cs, nl);
                }
            } else if (ni == s_len_idx[i]) s_mv7[i] = 0;
        }
        // CV pos = the loop START, quantized to whole BEATS on a FIXED grid —
        // independent of the loop LENGTH. Arlo's model: "start and length;
        // length grows FROM the start point." Quantizing the start into
        // length-sized slots (the old way) made a longer loop snap the start to a
        // coarser boundary = "it moves the start back." A fixed beat grid keeps
        // the start put while the length extends forward. Index-tracked +
        // hysteresis (like the length ladder) so a still knob fires zero remaps.
        uint32_t llen = dd_live_len(v);
        if (pos_ok && llen && (s_cv6_ref[i] == -1 || s_cv6_ref[i] == -2)) {
            uint32_t span = (v->file_frames > v->grid_offset)
                          ? v->file_frames - v->grid_offset : 0;
            // START step: a whole number of beats chosen to keep <=128 knob
            // positions, so each bin stays WELL above the ADC noise + hysteresis.
            // A per-beat grid on a long track was ~7 counts/bin -> knob felt dead.
            double step = beat;
            {
                static const int sb[] = {1, 2, 4, 8, 16, 32, 64, 128, 256, 512};
                for (int s = 0; s < 10; s++) {
                    step = (double)sb[s] * beat;
                    if ((double)span / step <= 128.0) break;
                }
            }
            uint32_t nwin = (uint32_t)((double)span / step);
            if (nwin) {
                int bin = (int)(4096 / nwin);
                int hyst = bin / 3; if (hyst < 10) hyst = 10; if (hyst > DD_QHYST) hyst = DD_QHYST;
                int idx = (int)((uint64_t)c6 * nwin / 4096);
                if (idx >= (int)nwin) idx = (int)nwin - 1;
                uint32_t cs = dd_live_start(v);
                int win_now = (cs >= v->grid_offset) ? (int)((double)(cs - v->grid_offset) / step + 0.5) : 0;
                if (win_now >= (int)nwin) win_now = (int)nwin - 1;
                int wlo = (int)((uint64_t)win_now * 4096 / nwin);
                int whi = (int)((uint64_t)(win_now + 1) * 4096 / nwin);
                if (s_cv6_ref[i] == -1) {
                    // pick up once the knob enters the current start's bin (+/- hyst)
                    if (c6 >= wlo - hyst && c6 < whi + hyst) { s_cv6_ref[i] = -2; s_win_idx[i] = win_now; }
                } else {
                    int cur = s_win_idx[i];
                    if (cur >= 0 && cur < (int)nwin) {   // hold the current slot within its bin +/- hyst
                        int lo = (int)((uint64_t)cur * 4096 / nwin);
                        int hi = (int)((uint64_t)(cur + 1) * 4096 / nwin);
                        if (c6 >= lo - hyst && c6 < hi + hyst) idx = cur;
                    }
                    if (idx != s_win_idx[i] && ++s_mv6[i] >= 3) {
                        s_mv6[i] = 0;
                        uint32_t ns = v->grid_offset + (uint32_t)((double)idx * step + 0.5);
                        if (ns + llen <= v->file_frames) { s_win_idx[i] = idx; dd_loop_remap(v, ns, llen); }
                    } else if (idx == s_win_idx[i]) s_mv6[i] = 0;
                }
            }
        }
    }

    // ---- THE WIDGET'S TAKEOVER PASS. It runs here, not up with the median, so
    // that everything it depends on is already decided this block: the borrow test
    // (hold), the focus/loop context change (s_flt_pick) and the focused deck's
    // current cutoff (the CATCH target). Only the DJ filter reads its result — the
    // fader and the four loop controls are read raw, for the reasons at init.
    cvmtx_hold(dd.mx, DDM_FILT, flt_taken);
    cvmtx_set_base(dd.mx, DDM_FILT, (float)dd.filt_cv[dd.focus] / 4095.0f);
    if (s_flt_pick) { cvmtx_rearm_dest(dd.mx, DDM_FILT); s_flt_pick = 0; }
    if (nd == 1) cvmtx_set_base(dd.mx, DDM_SPEED, (float)dd.pitch_cv / 4095.0f);
    cvmtx_track(dd.mx, cvv);
    if (nd == 1) {
        float kk;
        if (cvmtx_abs(dd.mx, DDM_SPEED, &kk)) dd.pitch_cv = (int)(kk * 4095.0f);
    }

    // ---- COMING BACK from a borrow. NOT pass-through pickup: that is right for
    // the deck's SPEED knob (a jump there slams the tempo) but wrong for a fader,
    // where a jump is merely a gain step — and it left the crossfader DEAD until
    // you swept it back through the mix's current position, which is the last
    // thing you want mid-set (Arlo: "the crossfader doesnt seem to work now").
    //
    // The knob is LIVE the instant the loop lets go. What is slowed is the ENGINE:
    // for ~0.6 s after a release the mix and the cutoff CATCH UP to wherever the
    // knob now sits, gently. No jump, no dead control.
    // The catch-up ENDS WHEN IT ARRIVES, not when a timer runs out: a countdown
    // hands control back mid-slew, leaving a residual step of up to ~19% of full
    // scale — audible on a fader. The counter is now only a backstop.
    if (!fad_taken && s_catch_x > 0) {
        float d = (float)c_fad / 4095.0f - dd.xf;
        if (d < 0) d = -d;
        if (d < 0.01f) s_catch_x = 0;
        else s_catch_x--;
    }
    bool xf_live  = !fad_taken && !b_moving;
    float xf_slew  = (s_catch_x > 0) ? 0.004f : 0.2f;   // ~0.6 s catch-up, else snappy
    int c7 = c_fad;

    // ---- crossfade: three states — AUTO (takeover fade in flight), HELD
    // (fade landed; the mix stays put wherever automation left it), MANUAL
    // (knob is live). Moving the knob past the grab deadband promotes
    // auto/held to manual — the pickup. Handing straight back to manual on
    // fade completion would snap the mix to wherever the knob happens to
    // sit, defeating the takeover entirely (caught on first bench test).
    // HOLD when that channel carries the CLOCK (dd_ch returns -1): xf_cv drives the
    // crossfade PICKUP, so a pulse train would fake the grab and steal the fade.
    if (fad_ch >= 0) dd.xf_cv = c7;   // dd_ch() already excluded the clock channel
    if (!dd.manual && xf_live) {       // auto or held: watch for the grab.
        // The move must PERSIST (~12 ms) — a single-block WiFi ADC spike on
        // the knob read faked a grab and killed every takeover fade the
        // moment /status polling was active (sampler3's median-of-5 lesson).
        int dcv = dd.xf_cv - dd.xf_ref;
        if (dcv < 0) dcv = -dcv;
        if (dcv > DD_XF_GRAB) {
            if (++dd.grab_run >= 8) { dd.auto_active = false; dd.manual = true; }
        } else dd.grab_run = 0;
    }
    if (dd.auto_active && !b_moving) {
        float xf_target = dd.auto_target;
        float step = dd.auto_step;
        if (dd.xf < xf_target) { dd.xf += step; if (dd.xf > xf_target) dd.xf = xf_target; }
        else                   { dd.xf -= step; if (dd.xf < xf_target) dd.xf = xf_target; }
        if (dd.xf == xf_target) dd.auto_active = false;   // -> HELD, not manual
    } else if (dd.manual && xf_live) {
        float xf_target = (float)dd.xf_cv / 4095.0f;
        // PICKUP after a loop borrow: HOLD the mix until the knob sweeps back to
        // it, then take over — no snap (Arlo: fader "snaps to the knob" on leaving
        // loop). Outside pickup it slews, so a jumpy ADC read never steps the mix.
        if (s_xf_pick) {
            if (fabsf(xf_target - dd.xf) < 0.03f) s_xf_pick = 0;
        } else {
            dd.xf += xf_slew * (xf_target - dd.xf);
        }
    }
    if (dd.xf < 0) dd.xf = 0;
    if (dd.xf > 1) dd.xf = 1;
    // equal-power gains
    float ga = cosf(dd.xf * (float)M_PI_2);
    float gb = sinf(dd.xf * (float)M_PI_2);

    // ---- for the screen: where the knobs sit and which of them are live
    {
        for (int k = 0; k < 8; k++) dd.ui_cv[k] = (int16_t)cvv[k];
        float kk;
        unsigned live = 0;
        if (cvmtx_abs(dd.mx, DDM_FILT, &kk)) live |= 1;
        if (nd == 1) { if (cvmtx_abs(dd.mx, DDM_SPEED, &kk)) live |= 2; }
        else if (dd.manual && !s_xf_pick && !fad_taken) live |= 2;
        for (int i = 0; i < nd; i++) {
            if (dd.d[i].loop_active && s_cv6_ref[i] == -2) live |= 4u << (2 * i);
            if (dd.d[i].loop_active && s_cv7_ref[i] == -2) live |= 8u << (2 * i);
            dd.ui_len_idx[i] = (int8_t)s_len_idx[i];
        }
        dd.ui_live = live;
    }

    // ---- per-deck DJ filter on CV6 (Arlo: two independent filters, one per deck).
    // CV6 sweeps the FOCUSED deck's cutoff; the other deck's filter FREEZES at its
    // last value. PICKUP: after a loop release OR a focus switch the knob is inert
    // until it sweeps back to the focused deck's cutoff, so it never snaps.
    {   // CATCH (was s_flt_pick): held while a loop has borrowed the channel, and
        // after a focus switch or a loop release it is inert until the knob sweeps
        // back to the focused deck's cutoff, so it never snaps.
        float kk;
        if (cvmtx_abs(dd.mx, DDM_FILT, &kk)) dd.filt_cv[dd.focus] = (int)(kk * 4095.0f);
    }
    const float q = 0.9f;
    for (int i = 0; i < 2; i++) {                        // both decks filter their own signal
        int fcv = dd.filt_cv[i];
        int mode = 0;
        float fc = 0;
        if (fcv < 2048 - 150) {
            mode = 1;
            float t = (float)fcv / (2048.0f - 150.0f);
            fc = 80.0f * powf(150.0f, t);
        } else if (fcv > 2048 + 150) {
            mode = 2;
            float t = (float)(fcv - 2048 - 150) / (4095.0f - 2048.0f - 150.0f);
            fc = 30.0f * powf(200.0f, t);
        }
        dd.flt_mode[i] = mode;
        float f_target = mode ? svf_coef(fc, (float)DD_RATE, 1.2f) : 0;
        dd.flt_f[i] += 0.2f * (f_target - dd.flt_f[i]);  // smooth the cutoff sweep
    }

    // ---- BACK FROM A SCRUB or a catch-up release: the cursor sat parked while
    // the ring refilled and the clock ran on, so it comes back a few tens of ms
    // late. The output is still faded down at this instant, so the cursor can
    // simply step forward onto the beat instead of bending the pitch to get there.
    for (int i = 0; i < nd; i++) {
        dd_deck_t *v = &dd.d[i];
        if (!v->snap || v->loading || v->seek_req) continue;
        v->snap = false;
        double e; float pf, ppb, m = dd_speed_m();
        if (!v->playing || (i == 0 && !dd.sync) || !dd_lock_err(v, m, &e, &pf, &ppb)) continue;
        double fr = e * dd_beat_d(v) * (double)m;
        int32_t lead = (int32_t)(v->wpos - v->rpos_i);
        if (fr >= 1.0 && fr < (double)(lead - 4096)) {
            v->rpos_i += (uint32_t)fr;
            if (v->loop_active) v->loop_adv += (uint32_t)fr;
        }
    }

    // ---- per-deck rate for this block
    float rate[2] = {1.0f, 1.0f};
    for (int i = 0; i < nd; i++) rate[i] = deck_rate(&dd.d[i]);
    // RESYNC catch-up: bleed the shift in as a capped rate bend (rate >= 0.25
    // and |sl| <= 0.15, so playback never runs backwards). One step per block.
    float sl[2] = {0, 0};
    uint64_t inc[2] = {0, 0};
    int played[2] = {0, 0};
    for (int i = 0; i < nd; i++) {
        sl[i] = dd.d[i].sync_slew * DD_SLEW_GAIN;
        if (sl[i] > DD_SLEW_MAX) sl[i] = DD_SLEW_MAX;
        else if (sl[i] < -DD_SLEW_MAX) sl[i] = -DD_SLEW_MAX;
        inc[i] = (uint64_t)((double)(rate[i] + sl[i]) * 4294967296.0);
    }

    // ---- render
    float (*last)[2] = s_last_out;  // per-deck declick tails (file-static: reset on start)
    bool starved[2] = {false, false};
    const bool soft = (nd == 2 && ga > 0.05f && gb > 0.05f && dd.d[0].playing && (dd.d[1].playing || line));
    int in_pk = 0;
    for (int fno = 0; fno < frames; fno++) {
        float mix_l = 0, mix_r = 0;
        for (int i = 0; i < nd; i++) {
            dd_deck_t *v = &dd.d[i];
            float g = (i == 0) ? ga : gb;
            // wpos is the reader's frontier in PLAYBACK space; the file end only
            // bounds playback when NOTHING is windowing it (a loop never reaches it)
            bool can_play = v->playing && !v->loading && v->rpos_i + 1 < v->wpos;
            uint32_t ff_now = dd_map(v, v->rpos_i);
            if (!can_play && v->playing && !v->loading && !v->seek_req &&
                v->file_frames && (v->loop_active || v->tl_len || ff_now + 1 < v->file_frames))
                starved[i] = true;
            float gt = can_play ? 1.0f : 0.0f;
            float l, r;
            if (i == 1 && line) {
                // B IS THE LINE INPUT: what comes in goes through B's filter and the fader like a deck
                const int il = in[fno * 2] >> 16, ir = in[fno * 2 + 1] >> 16;
                const int a = il < 0 ? -il : il, b = ir < 0 ? -ir : ir;
                if (a > in_pk) in_pk = a;
                if (b > in_pk) in_pk = b;
                dd.in_gain += ((dd.in_mute ? 0.0f : 1.0f) - dd.in_gain) * 0.015f;
                l = (float)il * dd.in_gain; r = (float)ir * dd.in_gain;
            } else {
            v->out_gain += (gt - v->out_gain) * 0.015f;
            if (!can_play) {
                // EOF only exists when nothing windows playback. The track loop
                // now wraps INSIDE the mapping — phase-exact, no seek, no PLL
                // reset (the old wrap-to-cue re-buffered and re-locked every pass)
                if (v->playing && !v->loading && !v->loop_active && !v->tl_len &&
                    v->file_frames && ff_now + 1 >= v->file_frames && !v->seek_req) {
                    if (!dd.tloop) v->playing = false;   // Track Loop off: stop, parked at the cue
                    v->loading = true;
                    v->seek_to = dd_cue(v);
                    v->seek_req = true;
                    v->phase_int = 0;
                }
                last[i][0] *= 0.94f;
                last[i][1] *= 0.94f;
                l = last[i][0]; r = last[i][1];
            } else {
                uint32_t i0 = v->rpos_i % DD_RING_FRAMES;
                uint32_t i1 = (i0 + 1) % DD_RING_FRAMES;
                float fr = (float)v->rpos_q * (1.0f / 4294967296.0f);
                l = (float)v->ring[i0 * 2]     + ((float)v->ring[i1 * 2]     - (float)v->ring[i0 * 2])     * fr;
                r = (float)v->ring[i0 * 2 + 1] + ((float)v->ring[i1 * 2 + 1] - (float)v->ring[i0 * 2 + 1]) * fr;
                last[i][0] = l * v->out_gain;
                last[i][1] = r * v->out_gain;
                l = last[i][0]; r = last[i][1];
                // the cursor: a 32.32 fixed-point step (it was a DOUBLE add, compare
                // and subtract per sample per deck — all software on this chip).
                // The playback counter NEVER wraps: the loop lives in the MAPPING
                // (the reader wraps its own file reads and crossfades the seam).
                uint64_t acc = (uint64_t)v->rpos_q + inc[i];
                uint32_t adv = (uint32_t)(acc >> 32);
                v->rpos_q = (uint32_t)acc;
                v->rpos_i += adv;
                if (v->loop_active) v->loop_adv += adv;   // feeds the catch-up release
                played[i]++;
            }
            }
            // per-deck DJ filter on THIS deck's signal, BEFORE the crossfade sum
            if (dd.flt_mode[i]) {
                float lo, hi;
                svf_step(&dd.flt_l[i], l, dd.flt_f[i], q, &lo, NULL, &hi);
                l = (dd.flt_mode[i] == 1) ? lo : hi;
                svf_step(&dd.flt_r[i], r, dd.flt_f[i], q, &lo, NULL, &hi);
                r = (dd.flt_mode[i] == 1) ? lo : hi;
            } else {
                svf_park(&dd.flt_l[i], l);
                svf_park(&dd.flt_r[i], r);
            }
            mix_l += l * g;
            mix_r += r * g;
        }
        if (soft) {
            // two decks at once can add up past full scale: round the top off
            // instead of chopping it (one deck alone is left exactly as it is)
            mix_l = fx_softclip1(mix_l);
            mix_r = fx_softclip1(mix_r);
        } else {
            if (mix_l > 32767) mix_l = 32767;
            if (mix_l < -32768) mix_l = -32768;
            if (mix_r > 32767) mix_r = 32767;
            if (mix_r < -32768) mix_r = -32768;
        }
        out[fno * 2]     = ((int32_t)mix_l) << 16;
        out[fno * 2 + 1] = ((int32_t)mix_r) << 16;
    }
    for (int i = 0; i < nd; i++) dd.d[i].sync_slew -= sl[i] * (float)played[i];
    if (line && in_pk > dd.in_pk) dd.in_pk = in_pk;
    if (starved[0]) dd.d[0].dbg_starve++;
    if (starved[1]) dd.d[1].dbg_starve++;

    for (int i = 0; i < nd; i++) {
        dd_deck_t *v = &dd.d[i];
        // a scheduled window becomes the live one once the cursor reaches it
        if (v->loop_active && v->rm_at && v->rpos_i >= v->rm_at) {
            v->loop_start = v->rm_start;
            v->loop_len_fr = v->rm_len;
            v->map_p0 = v->rm_p0;
            v->rm_at = 0;
        }
        v->ui_fpos = dd_map(v, v->rpos_i);      // the UI reads FILE position
        v->ui_lstart = v->rm_at ? v->rm_start : v->loop_start;
        v->ui_llen = v->rm_at ? v->rm_len : v->loop_len_fr;
        // keep the track-loop window in step with the sidecar stamp (no I/O)
        uint32_t sig = (v->grid_offset << 1) ^ ((uint32_t)(v->track_bpm * 100) << 3) ^
                       v->file_frames ^ (v->cue * 2654435761u) ^ (dd.tloop ? 0x80000000u : 0);
        if (sig != s_tl_sig[i]) { s_tl_sig[i] = sig; dd_tl_update(v); }
    }
}

// ---- preset -------------------------------------------------------------------
static cJSON *dualdeck_preset_save(void)
{
    cJSON *o = cJSON_CreateObject();
    const int bs = dd.b_req ? dd.b_req - 1 : dd.bsrc;
    cJSON_AddBoolToObject(o, "tloop", dd.tloop);
    cJSON_AddBoolToObject(o, "auto_an", dd.auto_an);
    cJSON_AddBoolToObject(o, "loop_freeze", dd.loop_freeze);
    cJSON_AddStringToObject(o, "track", dd.d[0].track);
    cJSON_AddStringToObject(o, "tb", bs == DD_B_TRACK ? dd.d[1].track : "");
    cJSON_AddNumberToObject(o, "bsrc", bs);
    cJSON_AddBoolToObject(o, "sync", dd.sync);
    cJSON_AddNumberToObject(o, "fade", dd.fade_beats);
    cJSON_AddNumberToObject(o, "llen", dd.loop_len_beats);
    cJSON_AddNumberToObject(o, "lq", 1);      // llen units = QUARTER-beats
    cJSON_AddNumberToObject(o, "lay", dd.layout);
    cJSON_AddNumberToObject(o, "kmode", dd.knob_mode);
    cJSON_AddBoolToObject(o, "flock", dd.fader_lock);
    // the matrix IN FORCE sits at the top level, where the web page and the panel edit it; "nd" says which
    // one that is, and the other one rides along under "mxo"
    const cvmtx_t *act = dd.mx;
    cvmtx_save(act, o);                       // "mxs"/"mxa"/"mxm"
    cJSON_AddNumberToObject(o, "nd", act == &dd.mtx1 ? 1 : 2);
    cJSON *oth = cJSON_AddObjectToObject(o, "mxo");
    if (oth) cvmtx_save(act == &dd.mtx1 ? &dd.mtx2 : &dd.mtx1, oth);
    cJSON_AddNumberToObject(o, "cvv", 2);     // CV-map schema version (see preset_load)
    return o;
}

static void dualdeck_preset_load(const cJSON *node)
{
    if (!node) return;
    cJSON *j;
    // "clk_src" / "ppb" (pre-core-clock presets) are ignored: the clock is a
    // module-wide setting now and a preset must not silently repoint it
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "tloop"))) dd.tloop = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "auto_an"))) dd.auto_an = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "loop_freeze"))) dd.loop_freeze = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "sync"))) dd.sync = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "fade")) && cJSON_IsNumber(j)) {
        int fb = j->valueint;
        dd.fade_beats = (fb == -1 || fb == 0 || fb == 1 || fb == 4 || fb == 8) ? fb : -1;
    }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "llen")) && cJSON_IsNumber(j)) {
        // "llen" is in QUARTER-beats since the streamed-loop port ("lq":1). An
        // OLD autosave holds whole beats, and the two units overlap on the
        // ladder (4 = "4 beats" then, "1 beat" now), so a silent reinterpretation
        // would quarter every stored loop. The version key disambiguates.
        int lb = j->valueint;
        cJSON *ver = cJSON_GetObjectItemCaseSensitive(node, "lq");
        if (!(ver && cJSON_IsNumber(ver) && ver->valueint >= 1)) lb *= 4;   // migrate
        int ok = 0;
        for (int k = 0; k < DD_LOOP_STEPS; k++) if (dd_loop_q[k] == lb) ok = 1;
        dd.loop_len_beats = ok ? lb : 16;  // 4 beats
    }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lay")) && cJSON_IsNumber(j))
        dd.layout = (j->valueint == DD_LAY_H) ? DD_LAY_H : DD_LAY_V;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "kmode")) && cJSON_IsNumber(j))
        dd.knob_mode = (j->valueint == DD_KNOB_FIXED) ? DD_KNOB_FIXED : DD_KNOB_CTX;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "flock")))
        dd.fader_lock = cJSON_IsTrue(j);
    // CV-MAP MIGRATION. A preset written before the matrix was fixed holds the OLD
    // assignments — loops on CV6/CV7 (borrowing the fader) or on CV8 (the CLOCK
    // input). preset_load overrides the defaults, so a fresh flash would silently come
    // up with the behaviour we just removed. Only adopt a stored map if it declares the
    // current schema; otherwise keep the defaults set in start().
    cJSON *cvv = cJSON_GetObjectItemCaseSensitive(node, "cvv");
    if (cvv && cJSON_IsNumber(cvv) && cvv->valueint >= 2) {   // 2 = Tape's knob order (12-19)
        // the top-level map is the one that was in force when it was written ("nd"); a write without
        // "nd" (the web page's matrix card, an old Deck state) is for the one in force now
        cvmtx_t *act = dd.mx;
        if ((j = cJSON_GetObjectItemCaseSensitive(node, "nd")) && cJSON_IsNumber(j))
            act = (j->valueint == 2) ? &dd.mtx2 : &dd.mtx1;
        cvmtx_load(act, node);
        cvmtx_rearm(act);      // knobs recapture against the loaded values
        if ((j = cJSON_GetObjectItemCaseSensitive(node, "mxo")) && cJSON_IsObject(j)) {
            cvmtx_t *oth = (act == &dd.mtx1) ? &dd.mtx2 : &dd.mtx1;
            cvmtx_load(oth, j);
            cvmtx_rearm(oth);
        }
    }
    // track loads only when the value actually changes — preset_load also runs
    // on remote settings writes, and reloading mid-performance would mute
    j = cJSON_GetObjectItemCaseSensitive(node, "track");
    if (!j) j = cJSON_GetObjectItemCaseSensitive(node, "ta");      // the old two-deck key
    if (j && cJSON_IsString(j) && j->valuestring[0] && strcmp(j->valuestring, dd.d[0].track) != 0)
        dualdeck_load_track(0, j->valuestring);
    // B: its source, then its track (a track on B makes B a track deck by itself)
    int bs = -1;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "bsrc")) && cJSON_IsNumber(j) &&
        j->valueint >= DD_B_NONE && j->valueint <= DD_B_TRACK) {
        bs = j->valueint;
        const int now = dd.b_req ? dd.b_req - 1 : dd.bsrc;
        if (bs != now) dualdeck_set_b(bs);
    }
    if ((bs < 0 || bs == DD_B_TRACK) &&
        (j = cJSON_GetObjectItemCaseSensitive(node, "tb")) && cJSON_IsString(j) &&
        j->valuestring[0] && strcmp(j->valuestring, dd.d[1].track) != 0)
        dualdeck_load_track(1, j->valuestring);
}

static int dd_inputs(machine_input_t *o, int max)
{
    int n = 0;
    // DJ filter / speed or crossfade / the loop controls are CV MATRIX rows
    MI_ADD(mi("start (hold: stop)", 8));
    MI_ADD(mi("loop", 9));
    return n;
}

extern const machine_ui_t deck1_menu_ui;
// "Deck": one deck that can grow a second (a track or the line input on B)
const machine_t machine_deck = {
    .name = "Deck",
    .start = deck1_start,
    .stop = dualdeck_stop,
    .process = dualdeck_process,
    .preset_save = dualdeck_preset_save,
    .preset_load = dualdeck_preset_load,
    .inputs = dd_inputs,
    .ui = &deck1_menu_ui,
};

// The same machine starting with a track deck on B. Not in the registry since 12-24 (Deck grows its own B);
// kept for the simulator's two-deck benches.
const machine_t machine_dualdeck = {
    .name = "DoubleDecker",
    .start = dualdeck_start,
    .stop = dualdeck_stop,
    .process = dualdeck_process,
    .preset_save = dualdeck_preset_save,
    .preset_load = dualdeck_preset_load,
    .inputs = dd_inputs,
    .ui = &deck1_menu_ui,
};
