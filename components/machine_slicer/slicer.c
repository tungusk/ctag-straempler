// M3 slicer engine — STREAMING edition. Per-slice attack heads in PSRAM, the
// playing slice's tail streamed from SD by a reader task (deck/sampler3
// discipline throughout: request flags, sd_lock per burst, process() never
// touches a file). See slicer_priv.h for the architecture note.
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "cJSON.h"
#include "sample_ram.h"
#include "sampfile.h"
#include "sd_lock.h"
#include "machine.h"
#include "cvsmooth.h"
#include "cvmtx.h"
#include "clock.h"
#include "audio.h"
#include "slicer_priv.h"
#include "worker.h"

static const char *TAG = "SLICER";

sl_state_t sl;

static worker_t s_rd;   // reader task lifecycle (worker.h)
// the reader's DMA staging buffer: allocated in slicer_start() so a failure
// falls back to Stub instead of the auto-load's first read storing through
// NULL (review #65), freed in slicer_stop() only once the reader is gone
static int16_t *s_stage;
#define SL_CHUNK 4096                    // reader chunk (frames); first is small

// ---- slicing (reader-task context: env lives in PSRAM) ---------------------
static void recompute_grid(int n)
{
    if (n < 1) n = 16;   // Auto has no meaning for an even grid — use 16
    if (n > SL_MAX_SLICES) n = SL_MAX_SLICES;
    sl.n_slices = n;
    for (int i = 0; i <= n; i++)
        sl.slice_pt[i] = (uint32_t)((uint64_t)i * sl.len / n);
}

#define SL_MAXCAND 192   // 2x the pool so 128 transient slices aren't starved

// target: 0 = Auto (keep every detected transient), else a max slice count.
static void pick_transients(int target)
{
    uint32_t nwin = sl.env_n;
    if (nwin < 4 || !sl.env) { recompute_grid(target); return; }
    float *env = sl.env;

    float maxo = 1.0f;
    for (uint32_t w = 2; w < nwin; w++) { float o = env[w] - env[w - 1]; if (o > maxo) maxo = o; }
    float thresh = maxo * (1.0f - (float)sl.sensitivity / 100.0f * 0.97f);
    if (thresh < maxo * 0.02f) thresh = maxo * 0.02f;
    uint32_t min_gap = (SL_RATE / 12) / SL_WIN;   // ~80 ms minimum slice
    if (min_gap < 1) min_gap = 1;

    float cs[SL_MAXCAND]; uint32_t cp[SL_MAXCAND]; int nc = 0;
    uint32_t last = 0; bool have_last = false;
    for (uint32_t w = 2; w < nwin - 1 && nc < SL_MAXCAND; w++) {
        float o = env[w] - env[w - 1];
        if (o > thresh && o >= (env[w - 1] - env[w - 2]) && o > (env[w + 1] - env[w])) {
            if (have_last && w - last < min_gap) continue;
            cs[nc] = o; cp[nc] = w * SL_WIN; nc++; last = w; have_last = true;
        }
    }
    if (nc == 0) { recompute_grid(target); return; }

    for (int i = 1; i < nc; i++) {   // sort candidates by strength desc
        float ks = cs[i]; uint32_t kp = cp[i]; int j = i - 1;
        while (j >= 0 && cs[j] < ks) { cs[j + 1] = cs[j]; cp[j + 1] = cp[j]; j--; }
        cs[j + 1] = ks; cp[j + 1] = kp;
    }
    int want = (target <= 0) ? nc : target - 1;   // Auto keeps all detected
    if (want > nc) want = nc;
    if (want > SL_MAX_SLICES - 1) want = SL_MAX_SLICES - 1;

    uint32_t pts[SL_MAX_SLICES];
    for (int i = 0; i < want; i++) pts[i] = cp[i];
    for (int i = 1; i < want; i++) {  // sort chosen positions ascending
        uint32_t k = pts[i]; int j = i - 1;
        while (j >= 0 && pts[j] > k) { pts[j + 1] = pts[j]; j--; }
        pts[j + 1] = k;
    }
    sl.slice_pt[0] = 0;
    for (int i = 0; i < want; i++) sl.slice_pt[i + 1] = pts[i];
    sl.slice_pt[want + 1] = sl.len;
    sl.n_slices = want + 1;
}

static void recompute_slices(void)
{
    if (sl.len == 0) { sl.n_slices = 1; sl.slice_pt[0] = 0; sl.slice_pt[1] = 0; return; }
    if (sl.ot_active && sl.ot_present && sl.ot_n > 0) {        // Octatrack sidecar
        memcpy(sl.slice_pt, sl.ot_pt, (size_t)(sl.ot_n + 1) * sizeof(uint32_t));
        sl.n_slices = sl.ot_n;
    }
    else if (sl.transient_mode) pick_transients(sl.slice_target);
    else                        recompute_grid(sl.slice_target);
    if (sl.sel >= sl.n_slices) sl.sel = sl.n_slices - 1;
}

// ---- reader task ------------------------------------------------------------
// read `n` PLAYBACK-ORDER frames of slice s starting at slice-relative p into
// dst — the sampler3 forward/reverse mapping, adapted to slice windows
static uint32_t read_slice_frames(FILE *f, const sampfile_t *sf, int s,
                                  uint32_t p, uint32_t n,
                                  int16_t *dst, int16_t *stage)
{
    uint32_t s0 = sl.slice_pt[s], s1 = sl.slice_pt[s + 1];
    if (s1 <= s0) return 0;
    uint32_t slen = s1 - s0;
    if (p >= slen) return 0;
    if (n > slen - p) n = slen - p;
    uint32_t got_total = 0;
    while (got_total < n) {
        uint32_t want = n - got_total;
        if (want > SL_CHUNK) want = SL_CHUNK;
        uint32_t pp = p + got_total;
        long file_frame = sl.reverse
            ? (long)s1 - 1 - (long)pp - (long)(want - 1)
            : (long)s0 + (long)pp;
        if (file_frame < 0) { want += file_frame; file_frame = 0; }
        sd_lock_take();
        fseek(f, sf_seek_pos(sf, (uint32_t)file_frame), SEEK_SET);
        size_t got = sampfile_read(f, sf, stage, want);
        sd_lock_give();
        if (got == 0) break;
        if (sl.reverse) {
            // flip IN stage with a two-ended swap: callers pass dst == stage,
            // and a one-way copy over the same buffer folds the chunk into a
            // palindrome (the first half is never heard)
            for (uint32_t i = 0, j = got - 1; i < j; i++, j--) {
                int16_t l = stage[i * 2], r = stage[i * 2 + 1];
                stage[i * 2]     = stage[j * 2];
                stage[i * 2 + 1] = stage[j * 2 + 1];
                stage[j * 2]     = l;
                stage[j * 2 + 1] = r;
            }
        }
        if (dst + got_total * 2 != stage)
            memcpy(dst + got_total * 2, stage, got * 4);
        got_total += got;
        if (got < want) break;
    }
    return got_total;
}

// one sequential pass: waveform peaks + transient envelope (chunked, paced)
static void scan_file(FILE *f, const sampfile_t *sf, int16_t *stage)
{
    memset(sl.peaks, 0, sizeof(sl.peaks));
    uint32_t nwin = sl.len / SL_WIN;
    if (nwin > SL_ENV_MAX - 2) nwin = SL_ENV_MAX - 2;   // detection cap ~10 min
    sl.env_n = 0;
    uint32_t frames_done = 0;
    uint64_t acc = 0;
    uint32_t win_fill = 0, win_i = 0;
    sd_lock_take();
    fseek(f, sf_seek_pos(sf, 0), SEEK_SET);
    sd_lock_give();
    while (frames_done < sl.len) {
        if (!s_rd.run || sl.load_req) break;   // machine stopping / superseded load:
                                            // bail NOW (a 100s scan outlives the
                                            // 1s stop-wait and used to keep
                                            // writing into freed slabs)
        uint32_t want = sl.len - frames_done;
        if (want > SL_CHUNK) want = SL_CHUNK;
        sd_lock_take();
        size_t got = sampfile_read(f, sf, stage, want);
        sd_lock_give();
        if (got == 0) break;
        for (size_t k = 0; k < got; k++) {
            int l = stage[k * 2];     if (l < 0) l = -l;
            int r = stage[k * 2 + 1]; if (r < 0) r = -r;
            // peaks column
            int c = (int)((uint64_t)(frames_done + k) * SL_PEAKS / sl.len);
            if (c >= SL_PEAKS) c = SL_PEAKS - 1;
            int pk = (l > r ? l : r) * 31 / 32768;
            if (pk > sl.peaks[c]) sl.peaks[c] = (uint8_t)pk;
            // envelope window
            if (win_i < nwin) {
                acc += (uint32_t)(l + r);
                if (++win_fill == SL_WIN) {
                    sl.env[win_i++] = (float)acc;
                    acc = 0; win_fill = 0;
                }
            }
        }
        frames_done += got;
        vTaskDelay(1);                 // SD courtesy gap (house rule)
    }
    sl.env_n = win_i;
    sl.peak_n = (sl.len > 0) ? SL_PEAKS : 0;
}

static void build_heads(FILE *f, const sampfile_t *sf, int16_t *stage)
{
    sl.heads_valid = false;
    for (int i = 0; i < sl.n_slices && i < SL_MAX_SLICES; i++) {
        if (!s_rd.run || sl.load_req) return;  // stopping / superseded: bail
        uint32_t slen = sl.slice_pt[i + 1] - sl.slice_pt[i];
        uint32_t hl = slen < SL_HEAD_FRAMES ? slen : SL_HEAD_FRAMES;
        int16_t *dst = sl.heads + (size_t)i * SL_HEAD_FRAMES * 2;
        uint32_t got = 0;
        while (got < hl) {
            uint32_t r = read_slice_frames(f, sf, i, got, hl - got,
                                           stage, stage);
            if (r == 0) break;
            memcpy(dst + got * 2, stage, r * 4);
            got += r;
        }
        sl.head_len[i] = got;
        vTaskDelay(1);                 // pace: 128 heads = 128 bursts
    }
    for (int i = sl.n_slices; i < SL_MAX_SLICES; i++) sl.head_len[i] = 0;
    sl.heads_valid = true;
}

static void reader_task(void *pv)
{
    FILE *f = NULL;
    sampfile_t sf = {0};
    bool was_reverse = sl.reverse;
    int16_t *stage = (int16_t *)pv;              // s_stage, owned by start/stop
    uint32_t fill_gen = 0;             // generation the ring fill belongs to
    uint32_t wfill = 0;                // playback-order frames delivered
    uint32_t fill_slice_len = 0;

    while (s_rd.run) {
        if (sl.load_req) {
            sl.load_req = false;
            sl.loading = true;
            sl.playing = false;
            if (f) { sd_lock_take(); fclose(f); sd_lock_give(); f = NULL; }
            char path[80];
            sample_resolve(sl.pending, path, sizeof(path));
            sd_lock_take();
            f = fopen(path, "rb");
            if (f && sampfile_probe(f, &sf) != 0) {
                ESP_LOGE(TAG, "%s: %s", path, sf.why);
                fclose(f); f = NULL;
            }
            sd_lock_give();
            if (f) {
                sl.len = sf.frames;
                strlcpy(sl.sample, sl.pending, sizeof(sl.sample));
                // a Grid/Transient pick belongs to the sample it was made on (#167)
                if (sl.ot_off && strcmp(sl.ot_off_for, sl.sample) != 0) sl.ot_off = false;
                scan_file(f, &sf, stage);
                int otn = slicer_parse_ot(sl.sample, sl.len, sl.ot_pt, SL_OT_SLICES + 1);
                sl.ot_n = otn > 0 ? otn : 0;
                sl.ot_present = (otn > 0);
                sl.ot_active = sl.ot_present && !sl.ot_off;   // a saved Grid/Transient pick stands
                recompute_slices();
                build_heads(f, &sf, stage);
                sl.cur = 0;
                sl.sel = 0;
                ESP_LOGI(TAG, "loaded %s (%lu frames, %d slices, streaming)",
                         sl.sample, (unsigned long)sl.len, sl.n_slices);
            } else {
                sl.len = 0;
                sl.peak_n = 0;
                sl.env_n = 0;
            }
            fill_gen = sl.gen;         // any in-flight fill is stale now
            sl.ring_avail = 0;
            sl.load_gen++;             // a load quicker than one UI tick still repaints
            sl.loading = false;
        }

        if (f && (sl.resl_req || sl.reverse != was_reverse)) {
            sl.resl_req = false;
            was_reverse = sl.reverse;
            sl.loading = true;         // boundaries + heads are being rewritten
            sl.playing = false;
            recompute_slices();
            build_heads(f, &sf, stage);
            sl.ring_avail = 0;
            sl.loading = false;
        }

        // tail streaming: a new generation restarts the fill for its slice
        if (f && !sl.loading && sl.heads_valid) {
            uint32_t g = sl.gen;
            if (g != fill_gen || sl.ring_gen != g) {
                fill_gen = g;
                int s = sl.gen_slice;
                if (s >= 0 && s < sl.n_slices) {
                    fill_slice_len = sl.slice_pt[s + 1] - sl.slice_pt[s];
                    wfill = sl.head_len[s];
                    sl.ring_avail = wfill;     // ring valid from the head edge
                    sl.ring_gen = g;
                } else {
                    fill_slice_len = 0;
                }
            }
            if (sl.ring_gen == g && wfill < fill_slice_len) {
                uint32_t lead = wfill - sl.vpos_i;
                if ((int32_t)lead < (int32_t)(SL_RING_FRAMES - SL_CHUNK)) {
                    // FIRST chunk small: the ring must go live before a 2x-
                    // pitch voice exhausts the 80 ms head (~40 ms wall)
                    uint32_t want = (wfill == sl.head_len[sl.gen_slice]) ? 1024 : SL_CHUNK;
                    if (want > fill_slice_len - wfill) want = fill_slice_len - wfill;
                    uint32_t got = read_slice_frames(f, &sf, sl.gen_slice,
                                                     wfill, want, stage, stage);
                    if (got > 0) {
                        // ring is addressed by playback position % size
                        uint32_t w = wfill % SL_RING_FRAMES;
                        uint32_t first = SL_RING_FRAMES - w;
                        if (first > got) first = got;
                        memcpy(sl.ring + w * 2, stage, first * 4);
                        if (first < got)
                            memcpy(sl.ring, stage + first * 2, (got - first) * 4);
                        wfill += got;
                        sl.ring_avail = wfill;   // publish AFTER the copy
                        if (sl.gen == g) { vTaskDelay(1); continue; }
                    }
                }
            }
        }
        vTaskDelay(1);   // >=1 tick: shorter is a busy-spin (house rule)
    }
    if (f) { sd_lock_take(); fclose(f); sd_lock_give(); }
    worker_exit(&s_rd);
}

// ---- playback (audio task) --------------------------------------------------
static void fire_slice(int s)
{
    if (sl.len == 0 || sl.n_slices < 1 || !sl.heads_valid) return;
    if (s < 0) s = 0;
    if (s >= sl.n_slices) s = sl.n_slices - 1;
    sl.cur = s;
    sl.s_len = sl.slice_pt[s + 1] - sl.slice_pt[s];
    sl.pos = 0;
    sl.vpos_i = 0;
    sl.gen_slice = s;
    sl.gen++;                      // reader restarts the tail for this firing
    // short crossfade FROM the last output INTO the new slice — kills the pop
    // when a fire interrupts a still-sounding note (also a clean fade-in from
    // silence). SL_XFADE frames of ramp.
    sl.xf_l = sl.last_l; sl.xf_r = sl.last_r;
    sl.xfade = SL_XFADE;
    sl.playing = true;
}

static void end_slice(void)
{
    sl.playing = false;
    if (sl.auto_on && !sl.play_mode)   // walk to the next slice (Clock play fires its own)
        fire_slice((sl.cur + 1) % sl.n_slices);
}

// ---- clock play ---------------------------------------------------------------
// the clock as a running beat count (Deck's dd_clock_beats): accepted pulses plus the fraction since the last
// one, over pulses per beat. False = no lock.
static bool sl_clock_beats(double *beats)
{
    const clockin_t *c = clock_core();
    float pf = clock_core_pulse_frames(), ppb = clockin_ppb_eff(c);
    if (!c->clk.locked || pf < 8.0f || ppb <= 0) return false;
    float fr = (float)c->clk.since / pf;
    if (fr > 1.0f) fr = 1.0f;
    *beats = ((double)clock_core_pulses() + (double)fr) / (double)ppb;
    return true;
}
// beats in the whole sample: the setting, or (Auto) the power of two that puts its tempo in 75..150
static int sl_loop_beats(void)
{
    if (sl.beats_set) return sl.beats_set;
    if (!sl.len) return 4;
    int b = 1;
    while (b < 256 && (double)b * 60.0 * SL_RATE / (double)sl.len < 75.0) b *= 2;
    return b;
}
static void sl_clock_stop(void) { sl.run = false; sl.ck_arm = false; sl.ck_roll = false; sl.playing = false; sl.ck_rate = 1.0f; }
// once a block, before the voice: start, stop, move the playhead, fire the slice it has reached
static void sl_clock_play(const machine_io_t *io, uint8_t pressed, int frames)
{
    const int B = sl_loop_beats();
    sl.ck_beats = B;
    const double native = (double)B * 60.0 * SL_RATE / (double)sl.len;      // the loop's own tempo
    double cb = 0; const bool lk = sl_clock_beats(&cb);
    if ((pressed & 1) || sl.cmd_run) {
        sl.cmd_run = 0;
        if (sl.run || sl.ck_arm) sl_clock_stop();
        else { sl.ck_arm = true; sl.ck_origin = floor(cb) + 1.0; }          // the next beat
    }
    if (sl.ck_arm && (!lk || cb >= sl.ck_origin)) {                         // no clock: start now
        sl.ck_arm = false; sl.run = true; sl.ck_idx = -1; sl.ck_free = lk ? cb - sl.ck_origin : 0.0;
        if (!lk) sl.ck_origin = 0;
    }
    if (!sl.run) { sl.ck_lock = lk; sl.ck_rate = 1.0f; return; }
    if (lk) {
        if (!sl.ck_lock) sl.ck_origin = cb - sl.ck_free;                    // the clock came (back): carry on from here
        sl.ck_free = cb - sl.ck_origin;
    } else sl.ck_free += (double)frames * native / (60.0 * SL_RATE);
    sl.ck_lock = lk;
    const float cbpm = lk ? clock_core_beat_bpm() : 0.0f;
    float rate = (sl.fit && cbpm > 0.0f) ? (float)(cbpm / native) : 1.0f;
    sl.ck_rate = rate < 0.25f ? 0.25f : rate > 4.0f ? 4.0f : rate;

    double ph = fmod(sl.ck_free, (double)B); if (ph < 0) ph += B;
    const uint32_t fr = (uint32_t)(ph / (double)B * (double)sl.len);
    int idx = sl.ck_idx >= 0 && sl.ck_idx < sl.n_slices ? sl.ck_idx : 0;
    while (idx + 1 < sl.n_slices && fr >= sl.slice_pt[idx + 1]) idx++;
    while (idx > 0 && fr < sl.slice_pt[idx]) idx--;
    const bool roll = !(io->trig_level & 2);
    if (roll && !sl.ck_roll) sl.ck_roll_s = sl.cur;                          // TR2 down: hold what is sounding
    sl.ck_roll = roll;
    if (idx != sl.ck_idx) {
        sl.ck_idx = idx;
        int s = sl.sel; if (s < 0) s = 0;
        fire_slice(roll ? sl.ck_roll_s : (idx + s) % sl.n_slices);
    }
}

// one playback-order frame of the CURRENT firing: head first, then ring
static inline bool voice_frame(uint32_t p, int *l, int *r)
{
    if (p < sl.head_len[sl.cur]) {
        const int16_t *h = sl.heads + (size_t)sl.cur * SL_HEAD_FRAMES * 2;
        *l = h[p * 2]; *r = h[p * 2 + 1];
        return true;
    }
    if (sl.ring_gen == sl.gen && p < sl.ring_avail) {
        uint32_t i = p % SL_RING_FRAMES;
        *l = sl.ring[i * 2]; *r = sl.ring[i * 2 + 1];
        return true;
    }
    return false;                  // tail not delivered yet — starve
}

// ---- lifecycle ------------------------------------------------------------
const char *const slicer_mtx_labels[SLM_N] = {
    "Slice", "Speed", "Level", "Pitch", "Filter", "Reso"
};
// where each destination is born, as an ABSOLUTE (takeover) entry. Slice sits
// on the CV3 JACK (Arlo 09-11) so a sequencer drives it rather than a knob;
// the panel knobs take the three continuous jobs. Level and Pitch start
// unassigned — Pitch here is modulation ON TOP of the V/oct jack below.
// The MIDDLE TWO knobs are neutral at noon (Arlo's convention): K6 bypasses the
// filter at 12 o'clock and sweeps low-pass left / high-pass right, K7 is unity
// playback speed at 12 and varispeeds either way. K8 takes resonance, where 0
// at full-left IS the neutral. K5 is deliberately free.
//   CV3 = 2, K6 = 5, K7 = 6, K8 = 7
// 12-19 (Arlo): the module's knob order, for now: K5 speed, K6 slice, K7
// resonance, K8 filter. Slice on K6 still takes a CV at that jack.
static const int8_t slicer_mtx_defaults[SLM_N] = {
    /* Slice */ 5, /* Speed */ 4, /* Level */ -1, /* Pitch */ -1,
    /* Filter */ 7, /* Reso */ 6
};

static esp_err_t slicer_start(void)
{
    // a reader that outlived the last stop() still reads sl: never memset under it
    if (!worker_idle(&s_rd, 3000)) { ESP_LOGE(TAG, "old reader still running"); return ESP_ERR_INVALID_STATE; }
    memset(&sl, 0, sizeof(sl));
    sl.heads = heap_caps_malloc((size_t)SL_MAX_SLICES * SL_HEAD_FRAMES * 2 * sizeof(int16_t),
                                MALLOC_CAP_SPIRAM);
    sl.ring  = heap_caps_malloc((size_t)SL_RING_FRAMES * 2 * sizeof(int16_t),
                                MALLOC_CAP_SPIRAM);
    sl.env   = heap_caps_malloc((size_t)SL_ENV_MAX * sizeof(float), MALLOC_CAP_SPIRAM);
    if (!sl.heads || !sl.ring || !sl.env) {
        ESP_LOGE(TAG, "PSRAM alloc failed (heads %p ring %p env %p)",
                 sl.heads, sl.ring, sl.env);
        free(sl.heads); free(sl.ring); free(sl.env);
        sl.heads = NULL; sl.ring = NULL; sl.env = NULL;
        return ESP_ERR_NO_MEM;
    }
    sl.slice_target = 16;
    sl.n_slices = 16;
    sl.sensitivity = 50;
    sl.level = 255;
    sl.pitch_cv = 2048;
    sl.inc = 1.0f;
    // FX: filter + reverb (reverb slab is ~170 KB PSRAM; fails soft to bypass)
    sl.fx_cut = 8000.0f; sl.fx_res = 0.2f; sl.fx_rvmix = 0.25f;
    sl.fx_filt = 2048; sl.fx_fmode = 0; sl.fx_fsm = 0.0f;   // noon = bypass
    svf_reset(&sl.fx_flt_l); svf_reset(&sl.fx_flt_r);
    if (reverb_init(&sl.fx_rv) == ESP_OK) {
        reverb_set_mode(&sl.fx_rv, RV_ROOM);
        reverb_set_mix(&sl.fx_rv, sl.fx_rvmix);
    }
    sl.pitch_src = 0;                       // CV1 = the module's 1V/oct jack
    sl.fit = true; sl.ck_rate = 1.0f; sl.ck_idx = -1;
    cvmtx_init(&sl.mtx, slicer_mtx_labels, SLM_N, slicer_mtx_defaults);
    s_stage = heap_caps_malloc(SL_CHUNK * 2 * sizeof(int16_t), MALLOC_CAP_DMA);
    if (!s_stage || !worker_spawn(&s_rd, reader_task, "sl_reader", 4096, s_stage, 6, NULL)) {
        ESP_LOGE(TAG, "%s", s_stage ? "reader task create failed" : "DMA stage alloc failed");
        heap_caps_free(s_stage); s_stage = NULL;
        free(sl.heads); sl.heads = NULL;
        free(sl.ring);  sl.ring = NULL;
        free(sl.env);   sl.env = NULL;
        reverb_free(&sl.fx_rv);
        return ESP_ERR_NO_MEM;
    }

    char first[1][SAMPLE_ID_LEN];
    if (slicer_list_samples(first, 1) > 0) slicer_load(first[0]);
    audio_status_set_voices("slicer", "");
    return ESP_OK;
}

static void slicer_stop(void)
{
    sl.playing = false;
    // the reader aborts scans within one chunk (~10 ms) once run drops;
    // wait generously anyway — freeing under a live scan corrupts the heap
    if (!worker_stop(&s_rd, 3000)) { ESP_LOGE(TAG, "reader did not stop; leaking slabs"); return; }
    heap_caps_free(s_stage); s_stage = NULL;
    free(sl.heads); sl.heads = NULL;
    free(sl.ring);  sl.ring = NULL;
    free(sl.env);   sl.env = NULL;
    reverb_free(&sl.fx_rv);
}

// ---- audio ---------------------------------------------------------------
static void slicer_process(int32_t out[MACHINE_BLOCK],
                           const int32_t in[MACHINE_BLOCK],
                           const machine_io_t *io)
{
    // conditioned CV (cvsmooth.h): the ADC throws lone outliers (a channel sits at a
    // steady ~1221 and reports ONE sample of 4). CV1 drives a GAIN here, so a spike is
    // a click — and note the >900 floor-gate turns a DOWN-spike into c1 = 0, which maps
    // to UNITY, i.e. a jump to full level. The clock read stays RAW (clockin has its own
    // Schmitt and needs the edge timing).
    static cvmed_t s_med[8];
    int cvm[8];
    for (int k = 0; k < 8; k++) cvm[k] = cvmed_step(&s_med[k], io->cv[k]);
    // the clock's channel must never take over a destination
    { int cs = clock_core_src(); sl.mtx.skip_src = (cs >= 0 && cs <= 7) ? (int8_t)cs : -1; }
    cvmtx_track(&sl.mtx, cvm);      // ch1/2 idle-floor follow + ABS takeover
    float kk;

    (void)in;
    if (sl.loading || sl.len == 0 || !sl.heads) {
        memset(out, 0, MACHINE_BLOCK * sizeof(int32_t));
        return;
    }

    // TR buttons (active low): TR1 = fire selected slice, TR2 = fire + step
    static uint8_t prev_trig = 0x03;
    uint8_t pressed = prev_trig & (~io->trig_level) & 0x03;
    prev_trig = io->trig_level;
    // TRIG play: a trigger from a sequencer arrives WITH its slice CV, and the conditioned CV needs three
    // blocks to show the new value, so a triggered fire waits four (2.9 ms) and reads the slice then.
    if (!sl.play_mode) {
        if (pressed & 1) sl.cmd_fire = 1;
        if (pressed & 2) sl.cmd_advance = 1;
        if ((sl.cmd_fire || sl.cmd_advance) && !sl.fire_wait && cvmtx_src(&sl.mtx, SLM_SLICE) >= 0 && (pressed & 3)) sl.fire_wait = 5;
    }

    // The house rule (Tape/Synth do the same): sl.* stay the BASE values that the
    // UI and the ABS knobs write. OFFSET modulation is folded into per-block
    // LOCALS and never written back — a read-modify-write here would compound
    // every 725 us block and run away in under a second.

    // SLICE SELECT — the UI owns sl.sel until a matrix source MOVES, then that
    // source owns it (the old CV6 "on movement" rule, now on whatever the matrix
    // says; CV3 by default). Set from an absolute position, never accumulated.
    {
        float sv01 = -1.0f;
        if (cvmtx_abs(&sl.mtx, SLM_SLICE, &kk)) sv01 = kk;
        else { float mv = cvmtx_val(&sl.mtx, cvm, SLM_SLICE);
               if (mv != 0.0f) sv01 = 0.5f + mv * 0.5f; }
        // BY INDEX, with hysteresis (the Tracker's channel pick): the source names a slice, and names another
        // only once it is well into it. The old 1 % deadband could not reach every slice of 128 and let a CV
        // sitting on a boundary flap between two.
        static int src_idx = -1;
        if (sv01 >= 0.0f && sl.n_slices > 0) {
            const float p = sv01 * (float)sl.n_slices;
            int c = src_idx;
            if (c < 0 || fabsf(p - ((float)c + 0.5f)) > 0.7f) c = (int)p;
            if (c >= sl.n_slices) c = sl.n_slices - 1;
            if (c < 0) c = 0;
            if (c != src_idx) { src_idx = c; sl.sel = c; }
        } else src_idx = -1;
    }

    // DJ FILTER — the law is lifted verbatim from DoubleDecker so the two
    // machines feel the same under the hand: a dead zone at 2048 +/- 150 is
    // BYPASS, below it a low-pass sweeps 12 kHz down to 80 Hz, above it a
    // high-pass sweeps 30 Hz up to 6 kHz.
    if (cvmtx_abs(&sl.mtx, SLM_FILTER, &kk)) sl.fx_filt = (uint16_t)(kk * 4095.0f);
    int fpos = (int)sl.fx_filt;
    { float mv = cvmtx_val(&sl.mtx, cvm, SLM_FILTER);
      if (mv != 0.0f) fpos += (int)(mv * 2048.0f); }
    if (fpos < 0) fpos = 0; else if (fpos > 4095) fpos = 4095;

    if (cvmtx_abs(&sl.mtx, SLM_RESO, &kk)) sl.fx_res = kk;
    float fx_res_eff = sl.fx_res;
    { float mv = cvmtx_val(&sl.mtx, cvm, SLM_RESO);
      if (mv != 0.0f) fx_res_eff = sl.fx_res + mv; }
    if (fx_res_eff < 0.0f) fx_res_eff = 0.0f; else if (fx_res_eff > 1.0f) fx_res_eff = 1.0f;

    { int mode = 0; float fc = 0.0f;
      if (fpos < 2048 - 150) {
          mode = 1;
          float t = (float)fpos / (2048.0f - 150.0f);
          fc = 80.0f * powf(150.0f, t);                       // 80 Hz .. 12 kHz
      } else if (fpos > 2048 + 150) {
          mode = 2;
          float t = (float)(fpos - 2048 - 150) / (4095.0f - 2048.0f - 150.0f);
          fc = 30.0f * powf(200.0f, t);                       // 30 Hz .. 6 kHz
      }
      sl.fx_fmode = mode;
      sl.fx_cut = mode ? fc : 0.0f;                            // for the display
      float f_target = mode ? svf_coef(fc, (float)SL_RATE, 1.2f) : 0.0f;
      sl.fx_fsm += 0.2f * (f_target - sl.fx_fsm);              // smooth the sweep
    }

    // LEVEL: unassigned means unity, as the old un-patched CV2 did
    if (cvmtx_abs(&sl.mtx, SLM_LEVEL, &kk)) {
        int lv = (int)(kk * 255.0f);
        sl.level = (uint16_t)(lv < 0 ? 0 : (lv > 255 ? 255 : lv));
    } else if (sl.mtx.src[SLM_LEVEL] < 0) sl.level = 255;
    int level_eff = sl.level;
    { float mv = cvmtx_val(&sl.mtx, cvm, SLM_LEVEL);
      if (mv != 0.0f) level_eff = (int)sl.level + (int)(mv * 255.0f); }
    if (level_eff < 0) level_eff = 0; else if (level_eff > 255) level_eff = 255;

    // SPEED (varispeed base): unity plateau, 0.5x..2.0x, on whatever the matrix
    // says (K7 by default). Unassigned leaves the last value standing.
    if (cvmtx_abs(&sl.mtx, SLM_SPEED, &kk)) sl.pitch_cv = (uint16_t)(kk * 4095.0f);
    float base;
    if (sl.pitch_cv >= 1843 && sl.pitch_cv <= 2253) base = 1.0f;
    else if (sl.pitch_cv > 2253) base = 1.0f + (float)(sl.pitch_cv - 2253) / 1842.0f;
    else                         base = 0.5f + (float)sl.pitch_cv / 1843.0f * 0.5f;

    // CV1 = quantized 1V/oct pitch in — the module's primary 1V/oct JACK (not a
    // repurposed knob), so it ALWAYS pitches the slice, even on the FX box.
    // Idle ~877 -> 0 semitones; ~49 ADC counts/semitone (sampler2/synth scale).
    int pc = (sl.pitch_src >= 0 && sl.pitch_src < 8) ? sl.pitch_src : 0;
    int voct = (int)lroundf(((float)cvm[pc] - 877.0f) / 49.0f);
    if (voct < -24) voct = -24;
    if (voct >  24) voct =  24;
    sl.inc = base;
    if (voct != 0) sl.inc *= exp2f((float)voct / 12.0f);
    { float mv = cvmtx_val(&sl.mtx, cvm, SLM_PITCH);        // +/- 2 octaves of modulation
      if (cvmtx_abs(&sl.mtx, SLM_PITCH, &kk)) mv = (kk - 0.5f) * 2.0f;
      if (mv != 0.0f) sl.inc *= exp2f(mv * 2.0f); }
    // the tail STREAM feeds ~2x real-time; past that it stutters. Cap up-pitch at
    // 2x; down-pitch unbounded (slower = no starve).
    if (sl.inc > 2.0f) sl.inc = 2.0f;
    else if (sl.inc < 0.125f) sl.inc = 0.125f;   // 3 octaves down

    if (sl.play_mode) {
        sl.cmd_fire = sl.cmd_advance = 0; sl.fire_wait = 0;
        if (sl.heads_valid && sl.n_slices > 0) sl_clock_play(io, pressed, MACHINE_BLOCK / 2);
        sl.inc *= sl.ck_rate;
        if (sl.inc > 2.0f) sl.inc = 2.0f; else if (sl.inc < 0.125f) sl.inc = 0.125f;
    } else {
        if (sl.run || sl.ck_arm) sl_clock_stop();            // left Clock play while it ran
        if (sl.fire_wait && --sl.fire_wait) { /* the slice CV is settling */ }
        else {
            if (sl.cmd_fire)    { sl.cmd_fire = 0;    fire_slice(sl.sel); }
            if (sl.cmd_advance) { sl.cmd_advance = 0; fire_slice(sl.sel); sl.sel = (sl.sel + 1) % sl.n_slices; }
        }
        if (sl.auto_on && !sl.playing && sl.heads_valid) fire_slice(sl.cur);
    }

    int frames = MACHINE_BLOCK / 2;
    bool starved = false;
    // FX filter (block-rate coeffs) — resonant low-pass per sample, reverb after
    bool fx = sl.fx_on;
    float fcoef = 0.0f, fq = 0.0f;
    if (fx) {
        fcoef = sl.fx_fsm;                           // smoothed, set above
        fq = svf_damp(fx_res_eff, 0.4f, 2.0f);
        if (!(fabsf(sl.fx_flt_l.lp) < 1e9f) || !(fabsf(sl.fx_flt_r.lp) < 1e9f)) {
            svf_reset(&sl.fx_flt_l); svf_reset(&sl.fx_flt_r);   // NaN self-heal
        }
    }
    for (int f = 0; f < frames; f++) {
        int32_t l = 0, r = 0;
        if (sl.playing) {
            uint32_t p0 = (uint32_t)sl.pos;
            if (p0 >= sl.s_len) { end_slice(); }
            if (sl.playing) {
                int l0, r0, l1, r1;
                uint32_t p1 = p0 + 1;
                if (p1 >= sl.s_len) p1 = p0;
                if (voice_frame(p0, &l0, &r0) && voice_frame(p1, &l1, &r1)) {
                    float frac = (float)(sl.pos - (double)p0);
                    l = (l0 + (int)((l1 - l0) * frac)) * level_eff >> 8;
                    r = (r0 + (int)((r1 - r0) * frac)) * level_eff >> 8;
                    // fire crossfade: ramp from the pre-fire tail into the slice
                    if (sl.xfade > 0) {
                        float t = 1.0f - (float)sl.xfade / (float)SL_XFADE;   // 0 -> 1
                        l = (int32_t)(sl.xf_l * (1.0f - t) + (float)l * t);
                        r = (int32_t)(sl.xf_r * (1.0f - t) + (float)r * t);
                        sl.xfade--;
                    }
                    sl.last_l = (float)l; sl.last_r = (float)r;
                    sl.pos += sl.inc;
                    sl.vpos_i = (uint32_t)sl.pos;
                } else {
                    // tail not delivered yet: hold position, decay the last
                    // sample out (no click), count the starve
                    starved = true;
                    sl.last_l *= 0.94f; sl.last_r *= 0.94f;
                    l = (int32_t)sl.last_l; r = (int32_t)sl.last_r;
                }
            }
        }
        if (!sl.playing) {               // a slice that ended, or was stopped: let the last sample die away
            sl.last_l *= 0.94f; sl.last_r *= 0.94f;      // instead of dropping to zero (no click)
            l = (int32_t)sl.last_l; r = (int32_t)sl.last_r;
        }
        if (fx) {   // resonant low-pass
            float lo, ro;
            if (sl.fx_fmode == 0) {                  // BYPASS: park the state on the
                svf_park(&sl.fx_flt_l, (float)l);    // signal so re-engaging cannot click
                svf_park(&sl.fx_flt_r, (float)r);
            } else {
                float hl, hr;
                svf_step(&sl.fx_flt_l, (float)l, fcoef, fq, &lo, NULL, &hl);
                svf_step(&sl.fx_flt_r, (float)r, fcoef, fq, &ro, NULL, &hr);
                if (sl.fx_fmode == 2) { lo = hl; ro = hr; }
                l = lo > 32767.0f ? 32767 : lo < -32768.0f ? -32768 : (int32_t)lo;
                r = ro > 32767.0f ? 32767 : ro < -32768.0f ? -32768 : (int32_t)ro;
            }
        }
        out[f * 2]     = l << 16;
        out[f * 2 + 1] = r << 16;
    }
    // reverb after the filter (in place on the output block)
    if (fx && sl.fx_rv.slab && sl.fx_rv.mode != RV_OFF)
        reverb_block_i32(&sl.fx_rv, out, frames);
    if (starved) sl.dbg_starve++;
}

// ---- UI-side entry points ---------------------------------------------------
int slicer_load(const char *name)
{
    if (!sl.heads) return -1;
    strlcpy(sl.pending, name, sizeof(sl.pending));
    sl.loading = true;             // engine mutes until the reader finishes
    sl.playing = false;
    sl.load_req = true;            // reader does the I/O (async)
    return 0;
}

void slicer_reslice(void)
{
    sl.loading = true;
    sl.playing = false;
    sl.resl_req = true;            // reader recomputes + rebuilds heads
}

int slicer_list_samples(char out[][SAMPLE_ID_LEN], int max)
{
    return sample_list(out, max);
}

// persist settings + the loaded sample name
static cJSON *slicer_preset_save(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "slices", sl.slice_target);
    cJSON_AddBoolToObject(o, "transient", sl.transient_mode);
    cJSON_AddNumberToObject(o, "sens", sl.sensitivity);
    cJSON_AddStringToObject(o, "sample", sl.sample);
    cJSON_AddBoolToObject(o, "auto", sl.auto_on);
    cJSON_AddBoolToObject(o, "reverse", sl.reverse);
    cJSON_AddNumberToObject(o, "pcv", sl.pitch_src);
    // the FX box, reverb and the OT/grid choice were never saved (review #167);
    // "rv"/"rvmx" use the fxrack's key names and scale
    cJSON_AddBoolToObject(o, "fx", sl.fx_on);
    cJSON_AddNumberToObject(o, "rv", sl.fx_rv.mode);
    cJSON_AddNumberToObject(o, "rvmx", (int)(sl.fx_rvmix * 100.0f + 0.5f));
    cJSON_AddBoolToObject(o, "otoff", sl.ot_off);
    cJSON_AddNumberToObject(o, "pm", sl.play_mode);
    cJSON_AddNumberToObject(o, "beats", sl.beats_set);
    cJSON_AddBoolToObject(o, "fit", sl.fit);
    cvmtx_save(&sl.mtx, o);                 // "mxs"/"mxa"/"mxm"
    cJSON_AddNumberToObject(o, "cvv", 2);
    return o;
}

static void slicer_preset_load(const cJSON *node)
{
    if (!node) return;
    cJSON *j;
    // what the slicing depends on, to tell a re-slice from nothing (#163)
    int was_tgt = sl.slice_target, was_sens = sl.sensitivity;
    bool was_tr = sl.transient_mode, was_otoff = sl.ot_off;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "slices")) && cJSON_IsNumber(j)) sl.slice_target = j->valueint;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "transient"))) sl.transient_mode = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "sens")) && cJSON_IsNumber(j)) sl.sensitivity = j->valueint;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "auto")))    sl.auto_on = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "reverse"))) sl.reverse = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "pcv")) && cJSON_IsNumber(j)) sl.pitch_src = (int8_t)j->valueint;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "fx")))      sl.fx_on = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "pm")) && cJSON_IsNumber(j)) {
        const uint8_t m = j->valueint == 1 ? 1 : 0;
        if (m && !sl.play_mode) sl.sel = 0;          // the slice pick becomes the shift: start with none
        sl.play_mode = m; }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "beats")) && cJSON_IsNumber(j)) {
        const int b = j->valueint; sl.beats_set = (b == 4 || b == 8 || b == 16 || b == 32 || b == 64) ? (uint8_t)b : 0; }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "fit")))     sl.fit = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "rv")) && cJSON_IsNumber(j)) {
        int m = j->valueint; if (m < 0 || m >= RV_N_MODES) m = RV_OFF;
        if (m != RV_OFF && !sl.fx_rv.slab && reverb_init(&sl.fx_rv) != ESP_OK) m = RV_OFF;
        reverb_set_mode(&sl.fx_rv, m);
    }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "rvmx")) && cJSON_IsNumber(j)) {
        int x = j->valueint; if (x < 0) x = 0; if (x > 100) x = 100;
        sl.fx_rvmix = (float)x / 100.0f;
        reverb_set_mix(&sl.fx_rv, sl.fx_rvmix);
    }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "otoff"))) {
        // "otoff" describes the preset's own sample (or the loaded one)
        const cJSON *sj = cJSON_GetObjectItemCaseSensitive(node, "sample");
        sl.ot_off = cJSON_IsTrue(j);
        strlcpy(sl.ot_off_for, cJSON_IsString(sj) && sj->valuestring[0] ? sj->valuestring : sl.sample,
                sizeof(sl.ot_off_for));
    }
    {   // a knob map saved before the module-wide knob order (12-19) is dropped
        const cJSON *cvv = cJSON_GetObjectItemCaseSensitive(node, "cvv");
        if (cvv && cJSON_IsNumber(cvv) && cvv->valueint >= 2) {
            cvmtx_load(&sl.mtx, node);
            cvmtx_rearm(&sl.mtx);      // knobs recapture against the loaded values
        }
    }
    // a web Apply posts the loaded sample back: reload only a CHANGED one, and
    // re-slice in place when only the slicing settings moved (#163)
    j = cJSON_GetObjectItemCaseSensitive(node, "sample");
    if (cJSON_IsString(j) && j->valuestring[0] && (!sl.len || strcmp(sl.sample, j->valuestring) != 0)) {
        slicer_load(j->valuestring);   // async: reader rebuilds everything
    } else if (sl.len && (sl.slice_target != was_tgt || sl.sensitivity != was_sens ||
                          sl.transient_mode != was_tr || sl.ot_off != was_otoff)) {
        if (sl.ot_off != was_otoff) sl.ot_active = sl.ot_present && !sl.ot_off;
        slicer_reslice();
    }
}

void slicer_set_ot_off(bool off)
{
    sl.ot_off = off;
    strlcpy(sl.ot_off_for, sl.sample, sizeof(sl.ot_off_for));
}

extern const machine_ui_t slicer_menu_ui;

static int sl_inputs(machine_input_t *o, int max)
{
    int n = 0;
    // the continuous jobs live in the CV MATRIX now (see slicer_mtx_labels);
    // only the V/oct jack and the two triggers are input-map entries
    MI_ADD(mi_pick("Pitch (V/oct)", "pcv", sl.pitch_src, 0, MI_CV));
    MI_ADD(mi(sl.play_mode ? "start / stop" : "fire slice", 8));
    MI_ADD(mi(sl.play_mode ? "hold: repeat the slice" : "fire + step", 9));
    return n;
}

const machine_t machine_slicer = {
    .name = "Slicer",
    .start = slicer_start,
    .stop = slicer_stop,
    .process = slicer_process,
    .preset_save = slicer_preset_save,
    .preset_load = slicer_preset_load,
    .inputs = sl_inputs,
    .ui = &slicer_menu_ui,
};
