// Tape engine (see tape_priv.h). process() reads/writes the PSRAM tape only —
// destructive edits (cut/paste/normalize/...) are UI-context and REQUIRE the
// transport stopped, so the audio task never sees a moving buffer.
#include "quant.h"
#include "esp_timer.h"
#include <string.h>
#include <stdio.h>
#include <math.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "machine.h"
#include "cvsmooth.h"
#include "sample_ram.h"
#include "sampfile.h"
#include "sd_lock.h"
#include "fileio.h"
#include "fxchain.h"
#include "menu_config.h"
#include "recording.h"
#include "worker.h"
#include "bpm_analysis.h"
#include "tape_priv.h"
// transport gates follow the preset's TR picks (tape_priv.h tr_play / tr_rec)
#define TP_PLAYBIT (1u << (tp.tr_play - 8))
#define TP_RECBIT  (1u << (tp.tr_rec - 8))


static const char *TAG = "TAPE";
tape_state_t tp;

// 60 s was never reachable: it needs 5.05 MB of a 4.00 MB pool, so selecting it
// just fail-softed down to whatever fit. 40 s (3.53 MB) sits at the real ceiling
// once bank rounding stopped wasting half a megabyte, and covers 64 beats at
// 100 bpm (38.4 s) — the ask. If FX slabs are already resident the allocator
// still trims, and the header shows the capacity actually obtained.
static const uint32_t TP_LEN_SECS[TP_LEN_OPTS] = { 15, 30, 40 };

static int tape_spawn_save(uint32_t a, uint32_t b, bool crop, bool adopt);   // background take writer (below)
static int tape_load_inner(const char *name);                                // tape_load minus the monitor mute

// Persist "what is in the buffer" the MOMENT it changes, not only when the
// machine is left gracefully. tape_stop() writes this on leave, but a REBOOT
// (OTA, power cut, crash) never runs it — so the tape used to come back holding
// whatever take was current at the last clean machine switch, i.e. "it keeps
// loading an old cut" (Arlo 2026-07-25). UI context only: this writes CONFIG.JSN
// to the card, so never call it from tape_rec_start() or anything else the audio
// task reaches.
static void tp_persist_last(void)
{
    configSetStringSetting("tapelast", tp.restore_id[0] ? tp.restore_id : "");
}
static void tape_stash_and_save(void);                          // request async save of the current take

// ---- bank alloc (a list of PSRAM blocks, fail-soft) ---------------------------------------
// The audio task gates on nblk (have_tape): unpublish it and let the block in
// flight finish BEFORE freeing — a TR edge during a length change used to start
// a take on blocks being freed underneath it.
static void bank_free(tp_bank_t *b)
{
    int n = b->nblk;
    b->nblk = 0; b->cap = 0;
    if (n > 0) machine_block_wait();
    for (int i = 0; i < n; i++)
        if (b->blk[i]) { heap_caps_free(b->blk[i]); b->blk[i] = NULL; }
}

// allocate banks to cover `frames`; trims to what the heap gives (fail-soft).
static int bank_alloc(tp_bank_t *b, uint32_t frames)
{
    bank_free(b);
    int want = (int)((frames + TP_BLK_FRAMES - 1) / TP_BLK_FRAMES);
    if (want > TP_MAX_BLK) want = TP_MAX_BLK;
    int n = 0;
    for (int i = 0; i < want; i++) {
        b->blk[i] = heap_caps_malloc(TP_BLK_FRAMES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
        if (!b->blk[i]) break;
        n = i + 1;
    }
    if (n == 0) return -1;
    uint32_t got = (uint32_t)n * TP_BLK_FRAMES;
    b->cap = got < frames ? got : frames;
    b->nblk = n;                          // publish last: the audio task gates on it
    return b->cap == frames ? 0 : 1;      // 1 = trimmed
}

// The tape itself. Stereo is two banks of the same length out of the same
// memory: ask for the length, and if the second bank comes up short, split
// what there is between them.
static int tp_tape_alloc(uint32_t want)
{
    bank_free(&tp.tape_r);
    if (!tp.stereo) return bank_alloc(&tp.tape, want);
    bank_free(&tp.tape);
    for (int pass = 0; pass < 3; pass++) {
        int r = bank_alloc(&tp.tape, want);
        if (r < 0) return -1;
        uint32_t l = tp.tape.cap;
        int r2 = bank_alloc(&tp.tape_r, l);
        uint32_t rr = r2 < 0 ? 0 : tp.tape_r.cap;
        if (rr >= l) return r;
        bank_free(&tp.tape_r); bank_free(&tp.tape);
        want = ((l + rr) / 2) & ~TP_BLK_MASK;          // whole blocks each
        if (want == 0) return -1;
    }
    return -1;
}

// ---- helpers -----------------------------------------------------------------
uint32_t tape_beat_frames(void)
{
    int src = clock_core_src();
    if (src == CLK_SRC_OFF) {               // un-clocked: no beat grid at all
        tp.disp_bpm = 0.0f; tp.disp_clk = false;
        return 0;
    }
    // the core clock: INT (and the auto-fallback) lock like an external source;
    // "CLK" in the header means the grid follows a jack/AUDIO source
    float bpm = clock_core_beat_bpm();
    bool clk = bpm > 0 && src != CLK_SRC_INT && !clock_core_fallback();
    // clock_core_beat_bpm() is built from the detector's MEDIAN period, which is
    // quantized to whole audio blocks: a true 120.000 reads 120.185, and a
    // four-bar loop cut to that is 12 ms short (tape_lock_test, 2026-12-09).
    // The long-run pulse length is sub-frame exact, so size the beat from it.
    float pf = clock_core_pulse_frames(), ppb = clockin_ppb_eff(clock_core());
    if (bpm > 0 && pf > 0 && ppb > 0) bpm = (float)TP_RATE * 60.0f / (pf * ppb);
    if (bpm <= 0) bpm = clock_core_int_bpm();
    tp.disp_bpm = bpm;
    tp.disp_clk = clk;
    if (bpm < 20.0f) bpm = 20.0f;
    return (uint32_t)((float)TP_RATE * 60.0f / bpm + 0.5f);
}

// The clock as a RUNNING BEAT COUNT: accepted pulses plus the fraction since
// the last one, over pulses-per-beat. *bf = frames per beat right now. False =
// no lock (callers fall back to straight playback / the frame-count punch-out).
// Read at the same point of every block (the top of process, after the core's
// clock tick), so its fixed offset cancels between stamping and playing.
static bool tp_clock_beats(double *beats, float *bf)
{
    const clockin_t *c = clock_core();
    float pf = clock_core_pulse_frames(), ppb = clockin_ppb_eff(c);
    if (clock_core_src() == CLK_SRC_OFF || !c->clk.locked || pf < 8.0f || ppb <= 0) return false;
    float fr = (float)c->clk.since / pf;
    if (fr > 1.0f) fr = 1.0f;                    // a late pulse: hold at the boundary
    *beats = ((double)clock_core_pulses() + (double)fr) / (double)ppb;
    *bf = pf * ppb;
    return true;
}

// the window before Length: crop points + the Scrub shift + the CV matrix
// offsets. WIN slides both points, IN/OUT move their own (all fractions of
// len; the clamps keep the window sane whatever the modulation does).
// A window pushed against the end of the tape: with Length short it KEEPS ITS
// LENGTH and stops with its end on the endpoint; at full length it keeps its
// START and gives up its front (see below). `over` = how far the
// move asked for beyond that stop: a short Length slice still travels by it.
static void tp_base_window(long *pi, long *pw, long *pover)
{
    long i = (long)tp.in_pt, o = (long)tp.out_pt;
    long mov = tp.mov_fr;                            // set per block in tape_process
    i += mov + (long)(tp.mx_in  * (float)tp.len);
    o += mov + (long)(tp.mx_out * (float)tp.len);
    long w = o - i;
    if (w < 64) w = 64;
    if (w > (long)tp.len) w = (long)tp.len;
    if (w < 1) w = 1;
    long want = i;
    if (i + w > (long)tp.len) {
        if (tp.len_fr > 0) i = (long)tp.len - w;     // a short Length slice rides in a window of fixed length
        else {
            // FULL LENGTH: the move takes the START and the end stays on the
            // endpoint, so scrubbing a whole loop shortens it from the front
            // (Arlo 12-16). It always leaves something to play.
            long mn = (long)tp.len / 64; if (mn < 64) mn = 64;
            if (i > (long)tp.len - mn) i = (long)tp.len - mn;
            if (i < 0) i = 0;
            w = (long)tp.len - i;
        }
    }
    if (i < 0) i = 0;
    if (pover) *pover = want - i;       // (returned, not kept: both tasks call this)
    *pi = i; *pw = w;
}

// Length takes a slice of that window: len_fr frames long, len_off frames in
// (the slice the playhead was in when it shortened; see tape_process).
static long tp_len_slice(long w)
{
    long ws = tp.len_fr;
    if (ws <= 0 || ws >= w) return w;
    return ws < 64 ? 64 : ws;
}

void tape_eff_window(uint32_t *in, uint32_t *out)
{
    if (tp.len == 0) { *in = *out = 0; return; }
    long i, w, over; tp_base_window(&i, &w, &over);
    if (tp.len_fr > 0) {
        // the slice sits len_off into the window, plus whatever the window
        // move could not do itself; it keeps its length to the end of the tape
        long ws = tp_len_slice(w), st = i + over + tp.len_off;
        if (st > (long)tp.len - ws) st = (long)tp.len - ws;
        if (st < 0) st = 0;
        i = st; w = ws;
    }
    *in = (uint32_t)i; *out = (uint32_t)(i + w);
}

// ONE GRID. A stamped tape has its own beat, and that is the one the waveform
// draws and Scrub and Length step by: the encoder's snap, the "beats" readout
// and Crop Beats use it too. (They used the clock's beat as it is NOW, so after
// a tempo change IN/OUT landed between the drawn lines.) An unstamped tape has
// only the clock's.
uint32_t tape_grid_frames(void)
{
    uint32_t c = tape_beat_frames();                 // (also refreshes the header's tempo)
    return tp.tape_bf >= 64.0f ? (uint32_t)(tp.tape_bf + 0.5f) : c;
}

uint32_t tape_snap(uint32_t frame)
{
    if (tp.len == 0) return 0;
    if (frame > tp.len) frame = tp.len;
    uint32_t b = tape_grid_frames();
    if (b >= 64) {                                        // grid snap, IN = beat 0
        long rel = (long)frame - (long)tp.in_pt;
        long snapped = (long)tp.in_pt + ((rel + (long)b / 2) / (long)b) * (long)b;
        if (snapped < 0) snapped = 0;
        if (snapped > (long)tp.len) snapped = tp.len;
        return (uint32_t)snapped;
    }
    // no grid: nearest rising zero-cross within +/-1024
    for (int r = 0; r < 1024; r++)
        for (int s = -1; s <= 1; s += 2) {
            long i = (long)frame + (long)s * r;
            if (i < 1 || i >= (long)tp.len) continue;
            if (tp_rd((uint32_t)i - 1) <= 0 && tp_rd((uint32_t)i) > 0) return (uint32_t)i;
        }
    return frame;
}

static bool tp_stopped(void) { return !tp.playing && !tp.recording && !tp.play_cue; }

// ---- transport + dsp -----------------------------------------------------------
static inline float tp_softclip(float x, float amt)
{
    // cubic soft clip, drive blends dry->driven (the drums' recipe)
    float g = 1.0f + amt * 3.0f;
    float y = x * g;
    if (y > 1.0f) y = 1.0f; else if (y < -1.0f) y = -1.0f;
    y = y - (y * y * y) / 3.0f;                 // max |y| = 2/3
    return y * 1.5f;
}

// ---- small crossfades -----------------------------------------------------------
// Every change of what the tape path is playing used to be a hard cut: input to
// tape at punch-out, the loop seam on every pass, tape to input at stop, a
// retrigger. tp_dk_t is a step absorber: at the frame of a cut it takes the
// size of the step as an offset and lets that offset die away over ~5 ms, so
// the signal stays continuous without reading two sources at once (the loop
// seam has nothing past its end to blend with). It costs nothing between cuts.
#define TP_DK_N   220                 // ~5 ms
typedef struct { float prev, amp; int n; } tp_dk_t;
static tp_dk_t s_dk_src, s_dk_out;    // before the rack (source cuts) / after it (rack on-off)
static tp_dk_t s_dk_src_r, s_dk_out_r;   // the right channel's (stereo)
static uint8_t  s_dk_id;              // what the last frame played: 0 nothing, 1 input, 2 tape
static uint32_t s_dk_lastp;           // tape frame it read
static bool     s_dk_rack;            // rack state of the last block
// A DROPPED playhead (Length or Scrub moved the loop away from it, or a longer
// loop went back to the timeline) has somewhere to blend FROM: the old head
// plays on for ~10 ms under the new one.
#define TP_XF_N   441
static double s_xf_pos;               // the old head, still running
static int    s_xf_n;                 // frames of blend left
static bool   s_xf_arm;               // set where the head is dropped, taken by the frame loop
static inline float tp_dk(tp_dk_t *d, float v, bool cut)
{
    if (cut) { d->amp = d->prev - v; d->n = TP_DK_N; }
    if (d->n) {
        float x = (float)d->n * (1.0f / TP_DK_N);
        v += d->amp * x * x * (3.0f - 2.0f * x);
        d->n--;
    }
    d->prev = v;
    return v;
}
// An overdub's punch-OUT leaves new audio butting against old ON THE TAPE, a
// step that would then play on every pass. The punch-out rolls on for ~3 ms
// while the head blends from the new audio back to what was there.
#define TP_OVR_N  132
static int s_ovr_out;                 // frames of that blend still to write (0 = none)
static bool s_ovr_stop;               // ... and the transport stops when it is written (TR1 during an overdub)
// The overdub head was put on frame p (punch-in, loop seam, a moved loop).
// ovr_last = "the frame written last", so it names the one BEFORE p: frame p is
// then written like any other (a mix overdub used to skip it, one frame a
// pass), and a head that lands on p + 1 fills p.
static inline void tp_ovr_seek(uint32_t p) { tp.ovr_last = p - 1; }

// punch IN. From STOP = a FRESH take: clear the tape and fill from 0 (extend
// len as it rolls). While already PLAYING = overdub over the running loop.
static void tape_rec_start(void)
{
    // TR1 can roll a BLANK tape (rec_src INPUT); an overdub there would need
    // w < len = 0 and store nothing under a REC header (review #96)
    if (!tp.playing || tp.len == 0) {
        tp.len = 0; tp.pos = 0.0;
        tp.in_pt = 0; tp.out_pt = 0;
        tp.rec_extend = true;            // first-pass fill
        tp.playing = true;
        tp.cropped = false;              // fresh take: not yet cropped
        tp.restore_id[0] = 0;            // new take is unsaved until it's persisted
        tp.take_num++;                   // -> "REC-###" title
        tp.rec_clip = 0;
        tp.rec_stop_target = 0;          // a stale beat-stop must not end this take (#95)
        tp.rec_target_b = 0.0f;
        tp.tape_bf = 0.0f; tp.play_cue = false; tp.speed = 1.0f;   // the old take's stamp is gone
        float bf;
        tp.rec_b0_ok = tp_clock_beats(&tp.rec_b0, &bf);            // the clock at frame 0
    } else {
        tp.rec_extend = false;           // overdub within the existing loop
        tp_ovr_seek((uint32_t)tp.pos);
    }
    // POST latches to PRE on the first punch-in and stays (see TPFX_* notes):
    // from here on the chain is printed, not just monitored.
    if (tp.fx_route == TPFX_POST) tp.fx_route = TPFX_PRE;
    s_ovr_out = 0; s_ovr_stop = false;
    tp.recording = true;
    tp.take_dirty = true;                // unsaved recorded audio now in the buffer
    tp.dirty_gen++;                      // a save that started before this can't mark it clean
}

// A fresh take has ended: ask the UI task to choose its loop window. The beat
// is the take's own stamp when the clock cut it, else the clock as it is now.
static void tp_fit_request(void)
{
    double b; float bf = 0.0f;
    tp.fit_bf = tp.tape_bf > 0.0f ? tp.tape_bf : (tp_clock_beats(&b, &bf) ? bf : 0.0f);
    tp.fit_req = true;
}

// punch OUT. Finalize a fresh take (crop = whole take, loop from the start) and
// keep PLAYING so you immediately hear it back; an overdub just disarms record.
// A finalized take is stable (playing, not being overwritten), so auto-save it
// now — no race, and re-recording/erasing later needs no save-before-overwrite.
// THE ONE PLACE A FRESH TAKE ENDS: `len` frames long, the head left at `pos`.
// The four ways to end one (press, tape full, a frame-counted bar, a clock-
// counted bar, TR1) each used to carry their own copy of this.
static void tp_take_done(uint32_t len, double pos)
{
    tp.recording = false; tp.rec_extend = false;
    tp.rec_stop_target = 0; tp.rec_target_b = 0.0f;
    tp.len = len;
    tp.in_pt = 0; tp.out_pt = len;       // crop = the whole take
    tp.pos = pos;
    tp_fit_request();
    tape_stash_and_save();               // persist the finished take (async, stable buffer)
}
static void tape_rec_stop(void)
{
    if (tp.rec_extend) { tp_take_done(tp.len, 0.0); return; }
    tp.recording = false;                // an overdub: just disarm
    // ...and it is saved once things have been quiet for a while, like an edit (it was only ever written on
    // leaving Tape or loading over it: a new take straight after an overdub recorded over it unsaved, 12-23)
    tp.edit_pending = true; tp.edit_us = esp_timer_get_time();
    tp.rec_stop_target = 0;
    tp.rec_target_b = 0.0f;
}

// finalize a fresh take at a specific (beat/bar-quantized) length; loop [0,out).
static void tape_rec_stop_at(uint32_t out_len)
{
    if (out_len < 1) out_len = 1;
    // as tape_rec_stop_locked: the take IS the phrase (what a late press
    // recorded past the boundary is dropped) and playback carries on from
    // however far past the boundary we are, not from zero
    double over = tp.pos - (double)out_len;
    tp_take_done(out_len, (over > 0.0 && over < (double)out_len) ? over : 0.0);
}

// Clock Lock on = a fresh take ends on a bar (the old Rec Quant row, fixed at
// "bar": a take that is a whole number of bars is what gets a grid, LOCK and
// the beat ladder). Clock Lock off = it ends where you press.
static inline bool tp_rq(void) { return tp.sync; }

// How many beats a take that has run `e` beats should be: the nearest whole
// bar, at least one, shrunk to what the tape can hold.
static float tp_target_beats(double e, float bf)
{
    float n = 4.0f * floorf((float)e / 4.0f + 0.5f);
    if (n < 4.0f) n = 4.0f;
    while (n > 4.0f && n * bf > (float)tp.cap - 64.0f) n -= 4.0f;   // must fit the tape
    return n;
}

// Finalize a fresh take at exactly `n` beats OF THE CLOCK. `e` = beats elapsed
// since punch-in (>= n). The loop is cut where the clock said beat n fell, and
// playback carries on from however far past that point we already are — a late
// punch-out used to restart the loop from zero at the moment of the press, so
// it sat late by exactly your lateness for ever after.
static void tape_rec_stop_locked(float n, double e, float bf)
{
    double over = (e - (double)n) * (double)bf;                 // frames recorded past beat n
    double outlen = tp.pos - over;
    if (outlen < 64.0 || over < 0.0) { tape_rec_stop(); return; }
    uint32_t ol = (uint32_t)(outlen + 0.5);
    // the take IS the phrase: what was recorded past the boundary (a late press)
    // is dropped, so the saved file — and the take reloaded from it — is a whole
    // number of beats and loops in time by itself
    tp.tape_bf = (float)(outlen / (double)n);
    tp.stamp_src = TPST_TAKE;                        // stamped by the clock, not guessed
    tp.tape_g0 = (float)fmod(tp.rec_b0, 4.0);
    tp.speed = 1.0f;
    tp_take_done(ol, fmod(over, outlen));
}

static bool s_first_play;                 // (see tp_loop_clear)
// user asked to stop recording. A fresh take with quantize on keeps rolling to
// the next beat/bar so the loop is a whole number of beats; else stop now.
static void tape_rec_stop_request(void)
{
    if (!tp.recording) return;
    if (s_ovr_out) return;                                        // an overdub is already blending out
    // TR2 ENDS A FRESH TAKE INTO A LOOP AT THE KNOB POSITIONS (Arlo 12-22): Scrub and Length count from here
    // as they stand, without having to be moved first
    if (tp.rec_extend) { cvmtx_set_live(&tp.mtx, TPM_WIN, true); cvmtx_set_live(&tp.mtx, TPM_LEN, true); s_first_play = false; }
    // clock locked at both ends of the take: count BEATS OF THE CLOCK, not frames
    // at an estimated tempo (the estimate's error went straight into the length)
    if (tp.rec_extend && tp_rq() && tp.rec_b0_ok && !tp.rec_target_b) {
        double b; float bf;
        if (tp_clock_beats(&b, &bf)) {
            double e = b - tp.rec_b0;
            float n = tp_target_beats(e, bf);
            if (e >= (double)n) tape_rec_stop_locked(n, e, bf);   // already past it: cut there
            else tp.rec_target_b = n;                             // roll on to the boundary
            return;
        }
    }
    if (tp.rec_target_b) return;                                  // already rolling to a boundary
    if (tp.rec_extend && tp_rq() && !tp.rec_stop_target) {
        uint32_t beat = tape_beat_frames();
        if (beat >= 64) {                                        // a grid exists
            uint32_t unit = beat * 4;                          // a bar
            uint32_t pos = (uint32_t)tp.pos;
            uint32_t target = ((pos + unit / 2) / unit) * unit;  // nearest boundary
            if (target < unit) target = unit;                    // at least one unit
            if (pos >= target) tape_rec_stop_at(target);         // already there -> now
            else tp.rec_stop_target = target;                    // keep recording to the beat
            return;
        }
    }
    if (!tp.rec_extend && tp.playing) { s_ovr_out = TP_OVR_N; return; }   // overdub: blend out, then stop
    tape_rec_stop();
}

// audio task: if the buffer holds an unsaved take, stage its bounds and ask the
// UI task to write it out (crop if actively cropped, else the whole take). The
// bank memory stays intact until a fresh take actually records over it, so the
// deferred writer reads valid data even though `len` is about to reset.
static void tape_stash_and_save(void)
{
    if (tp.take_dirty && tp.len > 1 && !tp.save_busy && !tp.autosave_req) {
        tp.save_a = tp.cropped ? tp.in_pt : 0;
        tp.save_b = tp.cropped ? tp.out_pt : tp.len;
        tp.save_crop = tp.cropped;
        tp.autosave_req = true;                  // UI task spawns the writer (reads intact banks)
    }
    // the writer is still on the take before this one: ask again when it is
    // done (the request used to be dropped, and this take then stayed in RAM
    // until Tape was left or something was loaded over it)
    else if (tp.take_dirty && tp.len > 1) tp.save_missed = true;
}

// wipe the tape (no record). A TR2 long-hold erases here for immediate visual
// feedback; the fresh take then rolls when the gate is RELEASED (so you set the
// downbeat on release and don't capture the hold). Bank memory is left as-is so
// a pending auto-save can still read it.
static void tape_erase(void)
{
    tp.playing = false; tp.recording = false; tp.rec_stop_target = 0;
    tp.rec_target_b = 0.0f; tp.play_cue = false; tp.tape_bf = 0.0f; tp.speed = 1.0f;
    tp.len = 0; tp.in_pt = tp.out_pt = 0; tp.pos = 0.0;
    tp.peaks_done = 0; tp.peak_span = 0;
    tp.take_dirty = false; tp.cropped = false; tp.restore_id[0] = 0; tp.rec_clip = 0;
    tp.rec_extend = false; tp.stamp_src = TPST_NONE; tp.an_state = TPA_IDLE;
    tp.persist_req = true;               // tapelast too, or a reboot brought the wiped take back (UI task writes it)
}

// begin a fresh take from a STOPPED tape. Records immediately (reliable) — the
// outgoing take was already auto-saved when it finalized (punch/stop), so there
// is nothing to save-before-overwrite here and no defer/stall.
static void tape_begin_fresh(void)
{
    tp.peaks_done = 0; tp.peak_span = 0;
    tape_rec_start();                    // rec_start's fresh branch clears len/crop
}

// ---- card-record mode: long takes stream straight to a WAV (no 30 s cap) ------
// The PSRAM tape is bypassed. Incoming audio runs through the filter/drive + FX
// rack (monitored), and while armed each post-FX block is pushed to the shared
// streaming recorder (usr/REC/TAP_NNNN.WAV). TR2 punches record in/out; the UI
// task (tape_card_service) re-arms the writer after each take. Audio task only
// does trigger/finish/push — all atomic/queue, no SD.
// s_card_take: the running take is OURS (we triggered it). The service is also
// active during a web /bounce, whose blocks the core taps from the output bus —
// pushing ours as well would double that file the same way the core's line-in
// push used to double a card take (machine_t.feeds_recorder, 2026-10-06).
static bool s_card_take = false;
char tape_card_last[48];             // card mode: the last take saved ("" = none yet); UI task only
// ---- state that used to be function statics --------------------------------
// Knob hysteresis, filter caches, de-click memories: one struct, so tape_start
// can put ALL of it back to its first-boot values (as function statics they
// survived a machine switch and Tape came back with the last session's).
// A field is k<line it was declared on>_<its old name>.
static struct tp_rt {
    int k528_was_hp;
    float k531_pd;
    float k531_pr;
    float k531_pc;
    float k531_pq;
    float k553_to;
    bool k553_hp_was;
    int k724_widx;
    int k724_wcand;
    int k724_wcnt;
    int k724_ocell;
    bool k725_s_wlive;
    float k726_ksm;
    long k727_anchor;
    float k755_pstep;
    int k808_lcell;
    int k808_lcand;
    int k808_lcnt;
    bool k809_s_lset;
    long k810_plen;
    double k863_shadow;
    int8_t k1080_step;
    cvmed_t k1136_med[8];
    uint32_t k1269_mp;
    float k1269_ml;
    float k1269_mr;
    tp_dk_t k1310_dm;
    tp_dk_t k1310_dmr;
    uint32_t k1310_mlp;
    bool k1310_mwas;
    bool k1345_was;
    float k1345_wl;
    float k1345_wr;
    float k1437_s_lvl;
} rt;
static void tape_rt_reset(void)
{
    memset(&rt, 0, sizeof(rt));
    rt.k531_pd = -9.0f;
    rt.k531_pr = -9.0f;
    rt.k553_to = -1.0f;
    rt.k724_widx = -1;
    rt.k724_wcand = 9999;
    rt.k724_ocell = -1;
    rt.k726_ksm = 0.5f;
    rt.k755_pstep = 0.0f;
    rt.k808_lcand = 9999;
    rt.k1269_mp = 0xFFFFFFFFu;
    rt.k1437_s_lvl = -1.0f;
}

// THE FILTER SITS ON THE OUTPUT (2026-12-16). It was part of the input preamp,
// printed to tape and bypassed on playback, so its knob did nothing to a playing
// loop. Now it shapes what is heard (playback, monitor, an overdub's monitor)
// and the tape records unfiltered. Drive stays on the input.
static bool s_fhp;                    // this block: high-pass (right of noon) or low-pass
static bool s_fdry;                   // DJ centre: the filter runs but the output is the dry signal
// the coefficient RAMPS across the block to this block's value (stepped once a
// block, a fast sweep with resonance up put a 1378 Hz staircase on the output)
static float s_fc, s_fc_d;
static inline float tp_flt_coef(void) { s_fc += s_fc_d; return s_fc; }   // once per frame, before tp_flt_out
static inline float tp_flt_out(svf_t *sv, float x, float coef, float q)
{
    float lp, bp, hp;
    svf_step(sv, x, coef, q, &lp, &bp, &hp);
    if (s_fdry) return x;
    (void)bp;
    return s_fhp ? hp : lp;
}
// Once per block: which filter, where. The one filter (the old "DJ" mode; the
// LP/BP/HP/off choice and its Cutoff row are gone) reads the knob
// around NOON: a dead zone in the middle is open, left of it a low-pass comes
// down from 16 kHz to 30 Hz, right of it a high-pass goes up from 20 Hz to 8 kHz.
static void tp_flt_plan(float *coef, float *q)
{
    
    // the powf, the tan inside svf_coef and the damping are worked out only when
    // the knob, its CV or the resonance moved: a resting filter costs none of them
    
    const float dz = 0.08f;
    float d = tp_clampf((tp.dj_k - 0.5f) * 2.0f + tp.mx_cut, -1.0f, 1.0f);
    if (d != rt.k531_pd || tp.res01 != rt.k531_pr) {
        float fc;
        s_fdry = false;
        if (d > dz) {
            // coming in from the open centre the high-pass starts from rest, so
            // its first output is the signal itself
            if (!rt.k528_was_hp) { svf_reset(&tp.flt); svf_reset(&tp.flt_r); }
            rt.k528_was_hp = 1; s_fhp = true;
            fc = 20.0f * powf(400.0f, (d - dz) / (1.0f - dz));
        } else {
            rt.k528_was_hp = 0; s_fhp = false;
            if (d < -dz) fc = 16000.0f * powf(30.0f / 16000.0f, (-d - dz) / (1.0f - dz));
            else { fc = 16000.0f; s_fdry = true; }   // kept running, so the low-pass is ready when the knob leaves the centre
        }
        rt.k531_pc = svf_coef(fc, TP_RATE, 1.0f);
        rt.k531_pq = svf_damp(tp.res01, 0.6f, 2.0f);
        rt.k531_pd = d; rt.k531_pr = tp.res01;
    }
    *coef = rt.k531_pc; *q = rt.k531_pq;
    {  
      s_fc = (rt.k553_to < 0.0f || rt.k553_hp_was != s_fhp) ? *coef : rt.k553_to;      // (a change of side starts from rest: no ramp across it)
      s_fc_d = (*coef - s_fc) * (1.0f / (float)(MACHINE_BLOCK / 2));
      rt.k553_to = *coef; rt.k553_hp_was = s_fhp; }
    if (!(fabsf(tp.flt.lp) < 1e9f) || !(fabsf(tp.flt.bp) < 1e9f)) svf_reset(&tp.flt);
    if (!(fabsf(tp.flt_r.lp) < 1e9f) || !(fabsf(tp.flt_r.bp) < 1e9f)) svf_reset(&tp.flt_r);
}
// INPUT METER: the peak of what arrives on each side, held until the screen
// reads it. A mono tape records the mean of the two inputs, so that is what both
// bars show.
static void tp_meter(const int32_t *in, int frames)
{
    int32_t pl = 0, pr = 0;
    const bool st = tp_st();
    for (int f = 0; f < frames; f++) {
        int32_t l = (int16_t)(in[f * 2] >> 16), r = (int16_t)(in[f * 2 + 1] >> 16);
        if (!tp.scope_out) scope_put(&tp.scope, (int16_t)((l + r) >> 1));   // the screen's scope (menu/scope.h): the input, unless the tape plays
        if (!st) l = r = (l + r) >> 1;
        if (l < 0) l = -l;
        if (r < 0) r = -r;
        if (l > pl) pl = l;
        if (r > pr) pr = r;
    }
    if (pl > 32767) pl = 32767;
    if (pr > 32767) pr = 32767;
    // the input stage ran out of range while it was going to tape: the take has flat tops
    if ((pl >= 32700 || pr >= 32700) && tp.recording && tp.rec_src == TPS_INPUT) tp.rec_clip++;
    if (pl > tp.in_pk[0]) tp.in_pk[0] = (uint16_t)pl;
    if (pr > tp.in_pk[1]) tp.in_pk[1] = (uint16_t)pr;
}

static void tape_card_process(int32_t out[MACHINE_BLOCK],
                              const int32_t in[MACHINE_BLOCK],
                              const machine_io_t *io)
{
    bool rec = recording_is_active();
    if (!rec) s_card_take = false;
    if (tp.rec_mode == TPR_MOMENTARY) {
        bool gate = !(io->trig_level & TP_RECBIT);
        if (gate && !rec && recording_is_prepared()) { recording_trigger(); s_card_take = true; tp.pos = 0.0; }
        else if (!gate && rec) recording_finish();
    } else {
        if (io->trig_rising & TP_RECBIT) {   // the rtr pick, not a hard-wired TR2 (review 11.2)
            if (rec) recording_finish();
            else if (recording_is_prepared()) { recording_trigger(); s_card_take = true; tp.pos = 0.0; }
        }
    }
    tp.recording = recording_is_active();

    float coef = 0, q = 0;
    tp_flt_plan(&coef, &q);
    int frames = MACHINE_BLOCK / 2;
    for (int f = 0; f < frames; f++) {
        float in_mid = (float)(((int32_t)(int16_t)(in[f*2] >> 16) +
                                (int32_t)(int16_t)(in[f*2+1] >> 16)) >> 1) / 32768.0f;
        float y = in_mid;
        if (tp.stereo) y = (float)(int16_t)(in[f*2] >> 16) / 32768.0f;
        if (tp.drive > 0.005f) y = tp_softclip(y, tp.drive);
        float u = y * 32767.0f;
        if (u > 32767.0f) u = 32767.0f; else if (u < -32768.0f) u = -32768.0f;
        int32_t su = ((int32_t)(int16_t)u) << 16;
        out[f * 2] = su; out[f * 2 + 1] = su;
        if (tp.stereo) {                              // the right channel through its own tone stage
            float yr = (float)(int16_t)(in[f*2+1] >> 16) / 32768.0f;
            if (tp.drive > 0.005f) yr = tp_softclip(yr, tp.drive);
            float ur = yr * 32767.0f;
            if (ur > 32767.0f) ur = 32767.0f; else if (ur < -32768.0f) ur = -32768.0f;
            out[f * 2 + 1] = ((int32_t)(int16_t)ur) << 16;
        }
    }
    float bpm = clock_core_beat_bpm();
    if (bpm <= 0.0f) bpm = clock_core_int_bpm();
    tp_rk.bpm = bpm;
    fxrack_process_i32(&tp_rk, out, frames);      // print the chain into the stream too

    if (s_card_take && recording_is_active()) { recording_push(out); tp.pos += (double)frames; }  // pos = elapsed frames

    float lvl = tp_lvl_eff();                     // Level + CV matrix offset
    for (int f = 0; f < frames; f++) {            // monitor output (level applied last)
        int32_t v = out[f * 2] >> 16, vr = out[f * 2 + 1] >> 16;
        float g = lvl * tp_mute_step() * (28000.0f / 32767.0f);   // as tape mode: the two used to differ in level
        float fv = (float)v, fvr = (float)vr;
        {                                         // the OUTPUT filter: heard, not recorded
            const float fc = tp_flt_coef();
            fv = tp_flt_out(&tp.flt, fv, fc, q);
            if (tp.stereo) fvr = tp_flt_out(&tp.flt_r, fvr, fc, q);
        }
        float o = fv * g;
        if (o > 32000.0f) o = 32000.0f; else if (o < -32000.0f) o = -32000.0f;
        int32_t s = ((int32_t)(int16_t)o) << 16;
        out[f * 2] = s; out[f * 2 + 1] = s;
        if (tp.stereo) {
            float orr = fvr * g;
            if (orr > 32000.0f) orr = 32000.0f; else if (orr < -32000.0f) orr = -32000.0f;
            out[f * 2 + 1] = ((int32_t)(int16_t)orr) << 16;
        }
    }
}

// A knob that is neutral at noon needs a NOON IT CAN FIND: a flat stretch
// either side of centre, the rest of the travel rescaled to the full range.
// (x and dz in the same units, x within +-full.)
static inline float tp_noon(float x, float dz, float full)
{
    if (x > dz)  return (x - dz) * full / (full - dz);
    if (x < -dz) return (x + dz) * full / (full - dz);
    return 0.0f;
}

// Loop Feel: how scrub and Length behave on a take with a grid. Three named
// settings of the five rules (step, head, from, left, change).
//   slide:  scrub moves by beats and keeps its place; Length counts from the scrub point
//   repeat: Length grabs what is playing and restarts there, on the 16th (beat repeat)
//   hop:    scrub hops one loop length a step; changes land on the beat
// tape_set_feel is ONE store from the UI task; the audio task deals the five
// rules out at the top of its own block (written one by one from the UI, a
// block could run some rules of the old feel with some of the new).
// the loop window tape_fit_kick found, waiting for the audio task
static struct { volatile bool ready; float bf, g0; uint32_t in, out, len; } s_fit;
static void tp_fit_take(void)
{
    if (!s_fit.ready) return;
    s_fit.ready = false;
    if (tp.recording || tp.len != s_fit.len) return;  // the tape moved on since it was worked out
    tp.tape_bf = s_fit.bf; tp.tape_g0 = s_fit.g0;
    tp.stamp_src = TPST_TAKE;
    tp.in_pt = s_fit.in; tp.out_pt = s_fit.out;
}
static int8_t s_feel_set = -1;
void tape_set_feel(int feel)
{
    tp.feel = (int8_t)((feel < 0 || feel >= TPL_N) ? TPL_SLIDE : feel);
}
static void tp_feel_deal(void)
{
    static const int8_t F[TPL_N][5] = {
        { TSS_BEATS, TSH_KEEP,    TLF_AUTO,  TLL_ODD,  TLQ_NOW  },
        { TSS_BEATS, TSH_RESTART, TLF_HEAD,  TLL_EVEN, TLQ_16TH },
        { TSS_LOOP,  TSH_KEEP,    TLF_START, TLL_EVEN, TLQ_BEAT },
    };
    int8_t f = tp.feel;
    if (f == s_feel_set || f < 0 || f >= TPL_N) return;
    s_feel_set = f;
    tp.scrub_step = F[f][0]; tp.scrub_head = F[f][1]; tp.len_from = F[f][2];
    tp.len_left = F[f][3]; tp.loop_q = F[f][4];
}

// ---- the stages of one audio block (tape_process calls them in this order) ------
// What the control read hands to the scrub and Length stages.
typedef struct {
    bool grid;                         // the take has a beat and Clock Lock is on: both controls step in beats
    bool qgate;                        // Loop Change: a new place or rung may land in this block
    bool win_live;                     // the scrub knob has been moved
    float win_k;                       // ... and where it points, 0..1
    const int *cvm;                    // this block's conditioned CV readings
} tp_ctl_t;
static float s_tl;                     // the timeline head, as of the last block (the loop's own beat)
static long  s_tlq = -1;               // the Loop Change cell it was in
static long  s_lbias;                  // Length Left "before": the short loop sits this far from its point (<= 0)
static bool  s_wjump;                  // the scrub point moved in this block

// SCRUB: where the window sits (tp.mov_fr).
static void tp_scrub_step(const tp_ctl_t *c)
{
    const bool grid = c->grid, qgate = c->qgate, win_live = c->win_live;
    const float win_k = c->win_k;
    {   // WINDOW. A free tape: Scrub slides the window either way from home, any
        // amount. On the grid Scrub is ABSOLUTE across the tape once it has moved
        // (the Deck's rule): full left = the start of the tape, full right = the
        // end, in steps of whole beats sized so the knob never has more than 64
        // places (a 68-beat take moves in 2-beat steps). The steps sit on the
        // loop's own beats. An offset source adds whole steps on top.
           // widx is SIGNED now: steps from home
        
        
                                 // Scrub Step "loop": where the steps have walked to
        if (grid) {
            uint32_t unit = (uint32_t)lrintf(tp.tape_bf);
            uint32_t step = quant_grid_step(tp.len, unit, 64);
            float stepf = tp.tape_bf * (float)(step / (unit ? unit : 1));
            // a SHORT clip would have only a handful of whole-beat places (4 on
            // a 4-beat loop): split the beat, down to a sixteenth note, while
            // the knob still has no more than 64
            if (step <= unit)
                for (int d = 0; d < 2 && (float)tp.len / (stepf * 0.5f) <= 64.0f; d++) stepf *= 0.5f;
            // SCRUB STEP "loop" (Setup): a step is one length of the loop as it
            // plays (the short loop, else the crop), doubled until the knob has
            // no more than 64. The steps are WALKED from where the loop is, so a
            // change of Length does not move it.
            bool walk = false;
            if (tp.scrub_step == TSS_LOOP) {
                long lw = tp.len_fr > 0 ? tp.len_fr : (tp.out_pt > tp.in_pt && tp.out_pt - tp.in_pt < tp.len ? (long)(tp.out_pt - tp.in_pt) : 0);
                if (lw >= 64) { stepf = (float)lw; while ((float)tp.len / stepf > 64.0f) stepf *= 2.0f; walk = true; }
            }
            int nb = (int)((float)tp.len / stepf);
            if (nb < 1) nb = 1;
            long mov = 0;
            if (win_live && (rt.k725_s_wlive || qgate)) {                // (the first move waits for Loop Change too)
                // a few blocks of smoothing ahead of the bins. The first move starts AT
                // the knob: until then win_k was never written (the knob was not live),
                // so the smoothing began from whatever was on the stack
                if (!rt.k725_s_wlive) rt.k726_ksm = win_k; else rt.k726_ksm += (win_k - rt.k726_ksm) * 0.25f;
                // (walking: a new step size re-deals the knob's places WITHOUT moving the loop)
                
                const bool redeal = rt.k725_s_wlive && walk && stepf != rt.k755_pstep;
                rt.k755_pstep = stepf;
                int ni = quant_cell(rt.k726_ksm * ((float)nb - 0.02f) - 0.49f + 4096.5f, (rt.k725_s_wlive && !redeal) ? rt.k724_widx + 4096 : -1, quant_hyst12(nb, 10, 40)) - 4096;
                if (redeal) { rt.k724_widx = ni; rt.k724_wcand = 9999; rt.k724_wcnt = 0; }
                // a Scrub move places a SHORT loop itself: the slice drops to the
                // start of the step Scrub points at (it used to keep the offset it
                // was grabbed at, so full left was not the start of the tape and
                // the right of the travel did nothing)
                int was = rt.k724_widx;
                if (!rt.k725_s_wlive) { rt.k725_s_wlive = true; rt.k724_widx = ni; tp.len_off = s_lbias; rt.k727_anchor = lrintf((float)(((ni % nb) + nb) % nb) * stepf); was = ni; s_wjump = true; }
                else if (ni == rt.k724_widx) { rt.k724_wcand = 9999; rt.k724_wcnt = 0; }
                else if (ni != rt.k724_wcand) { rt.k724_wcand = ni; rt.k724_wcnt = 1; }
                else if (++rt.k724_wcnt >= 3 && qgate) { rt.k724_widx = ni; rt.k724_wcand = 9999; rt.k724_wcnt = 0; tp.len_off = s_lbias; s_wjump = true; }
                int wstep = ((rt.k724_widx % nb) + nb) % nb;
                long origin = (long)fmodf((float)tp.in_pt, stepf);
                if (walk) {
                    rt.k727_anchor += lrintf((float)(rt.k724_widx - was) * stepf);
                    rt.k727_anchor %= (long)tp.len; if (rt.k727_anchor < 0) rt.k727_anchor += (long)tp.len;
                    mov = origin + rt.k727_anchor - (long)tp.in_pt;
                } else {
                    rt.k727_anchor = lrintf((float)wstep * stepf);
                    mov = origin + rt.k727_anchor - (long)tp.in_pt;
                }
            } else { rt.k724_widx = -1; rt.k725_s_wlive = false; rt.k726_ksm = win_k; }
            if (tp.mx_win != 0.0f) {
                int oc = quant_cell(tp.mx_win * (float)tp.len / stepf + 4096.5f, rt.k724_ocell, 0.3f);
                if (oc != rt.k724_ocell && qgate) { rt.k724_ocell = oc; s_wjump = true; }
                if (rt.k724_ocell >= 0) mov += lrintf((float)(rt.k724_ocell - 4096) * stepf);
            } else rt.k724_ocell = -1;
            tp.mov_fr = mov;
        } else { rt.k724_widx = -1; rt.k725_s_wlive = false; rt.k724_ocell = -1; rt.k726_ksm = win_k; 
            // a free tape, end to end: full left is the START OF THE TAPE, as on
            // the grid (it was the crop's IN point, so a cropped tape could not be
            // scrubbed back before it)
            tp.mov_fr = (long)((tp.win_move + tp.mx_win) * (float)tp.len) - (win_live ? (long)tp.in_pt : 0); }
    }
}

// LENGTH: the short loop inside the window (tp.len_fr, tp.len_off), and where
// the playhead goes when the loop changes under it.
static void tp_length_step(const tp_ctl_t *c)
{
    const bool grid = c->grid, qgate = c->qgate, win_live = c->win_live;
    const int *cvm = c->cvm;
    float kk;
    {   // LENGTH: the whole travel shortens, top of the range = the loop as
        // cropped. On the grid it is a ladder in BEATS (1/16 beat, doubling; it
        // ran down to 1/64, about 8 ms at 120, which is a buzz and not a loop,
        // up to the last rung shorter than the window, then the full window),
        // so every rung is a musical length whatever the loop's own length. A
        // free tape sweeps smoothly down to 1/256 of the loop.
        // (An offset entry shortens by its depth, either polarity.)
        
        
        
        // NOON IS THE FULL LOOP (the knob convention, 12-16). RIGHT of it the
        // loop shortens through the even lengths (half, quarter, eighth...);
        // LEFT of it through the ODD ones, three of each even step (3/4, 3/8,
        // 3/16...), which turn against the clock. What the left side means is
        // the one thing likely to become a Setup choice (tail / reverse were
        // the other candidates): it lives in the `lcell < 0` branch below.
        // An offset entry does the same around zero: positive even, negative odd.
        float kb = cvmtx_abs(&tp.mtx, TPM_LEN, &kk) ? (kk - 0.5f) * 2.0f : cvmtx_val(&tp.mtx, cvm, TPM_LEN);
        if (kb < -1.0f) kb = -1.0f; else if (kb > 1.0f) kb = 1.0f;
        // FULL has a flat stretch at noon (it was half a rung wide: on a long
        // take, with a dozen rungs a side, about five degrees of the knob)
        kb = tp_noon(kb, 0.12f, 1.0f);
        float k01 = 1.0f - fabsf(kb);                   // (free tapes: either side sweeps the same)
        long bi = 0, bw = 0, bover = 0, nl = 0;
        if (tp.len) tp_base_window(&bi, &bw, &bover);
        if (grid) {
            float u = tp.tape_bf / 16.0f;
            int n = 0;                                   // rungs shorter than the window
            // counted against the loop AS CROPPED, not the shifted window: Scrub
            // near the end of the tape squeezes the window, and that must not
            // re-deal the rungs under a knob that has not moved
            long w0 = tp.out_pt > tp.in_pt ? (long)(tp.out_pt - tp.in_pt) : (long)tp.len;
            while (n < 16 && u * (float)(1 << n) < (float)w0 - 32.0f) n++;
            int no = 0;                                  // odd rungs: 3 * 2^m sixteenths of a beat
            while (no < 16 && u * 3.0f * (float)(1 << no) < (float)w0 - 32.0f) no++;
            const bool odd = tp.len_left == TLL_ODD;     // Setup Length Left: else the left side has the even rungs too
            if (!odd) no = n;
            // one signed cell: 0 = full, +1 the longest even rung ... +n the
            // shortest; -1 the longest odd rung ... -no the shortest
            int side = kb >= 0.0f ? n : no;
            int ni = quant_cell(kb * ((float)side + 0.5f) + 4096.5f, rt.k809_s_lset ? rt.k808_lcell + 4096 : -1, quant_hyst12(2 * side + 1, 10, 40)) - 4096;
            if (!rt.k809_s_lset) { rt.k809_s_lset = true; rt.k808_lcell = ni; }
            else if (ni == rt.k808_lcell) { rt.k808_lcand = 9999; rt.k808_lcnt = 0; }
            else if (ni != rt.k808_lcand) { rt.k808_lcand = ni; rt.k808_lcnt = 1; }
            else if (++rt.k808_lcnt >= 3 && qgate) { rt.k808_lcell = ni; rt.k808_lcand = 9999; rt.k808_lcnt = 0; }
            if (rt.k808_lcell > n) rt.k808_lcell = n; else if (rt.k808_lcell < -no) rt.k808_lcell = -no;
            if (rt.k808_lcell > 0)      nl = lrintf(u * (float)(1 << (n - rt.k808_lcell)));
            else if (rt.k808_lcell < 0) nl = odd ? lrintf(u * 3.0f * (float)(1 << (no + rt.k808_lcell))) : lrintf(u * (float)(1 << (n + rt.k808_lcell)));
            else                nl = 0;
        } else if (tp.len) {
            rt.k809_s_lset = false;
            float dn = (1.0f - k01) * 8.4f - 0.4f;       // a little flat at the top
            if (dn > 8.0f) dn = 8.0f;
            if (dn > 0.0f) { nl = (long)((float)bw * powf(2.0f, -dn)); if (nl < 64) nl = 64; }
        }
        // The short loop GRABS WHERE THE PLAYHEAD IS. On the grid: the slice of
        // that size the head is in, counted from the window start. Sweeping: it
        // starts at the head when it first shortens and keeps that start.
        // LENGTHENING on the grid goes back to the timeline instead: a shadow
        // head keeps running through the full window while the loop is short,
        // and a longer rung (or the full loop) picks the music up where it
        // would have been, so the loop comes back on its own bar.
        
        if (nl <= 0 || nl >= bw) nl = 0;
        if (rt.k810_plen > 0 && tp.playing && bw > 0) {
            rt.k863_shadow += (double)tp.speed * (double)(MACHINE_BLOCK / 2);
            double r = fmod(rt.k863_shadow - (double)bi, (double)bw);
            rt.k863_shadow = (double)bi + (r < 0.0 ? r + (double)bw : r);
        }
        // LENGTH LEFT "before" (Setup): left of noon the short loop ENDS at its
        // point instead of starting there
        long bias = (grid && nl > 0 && rt.k808_lcell < 0 && tp.len_left == TLL_BEFORE) ? -nl : 0;
        // LENGTH FROM (Setup): who places the short loop
        const bool own = grid && (tp.len_from == TLF_AUTO ? win_live : tp.len_from == TLF_START);
        if (nl == rt.k810_plen && bias != s_lbias) tp.len_off += bias - s_lbias;
        s_lbias = bias;
        if (nl != rt.k810_plen) {
            if (rt.k810_plen == 0) rt.k863_shadow = tp.pos;
            bool back = grid && tp.playing && rt.k810_plen > 0 && (nl == 0 || nl > rt.k810_plen);
            // ONCE THE SCRUB KNOB HAS BEEN MOVED IT OWNS THE START: Length then
            // only changes the length, from where scrub put the loop (Arlo
            // 12-16: with both on knobs, a start that followed the playhead
            // read as Length moving the scrub point). Untouched, Length still
            // grabs the slice the playhead is in.
            if (back && !own) { s_xf_pos = tp.pos; s_xf_arm = true; tp.pos = rt.k863_shadow; tp_ovr_seek((uint32_t)tp.pos); }
            if (nl == 0 || own) tp.len_off = bias;
            else {
                long rel = tp.playing ? (long)tp.pos - bi : 0;
                if (rel < 0 || rel >= bw) rel = 0;
                // (less what the window move adds on its own: see tape_eff_window)
                tp.len_off = grid ? (rel / nl) * nl - bover + bias : (rt.k810_plen == 0 ? rel - bover : tp.len_off);
            }
        }
        bool grew = own && tp.playing && rt.k810_plen > 0 && nl != rt.k810_plen && (nl == 0 || nl > rt.k810_plen);
        rt.k810_plen = nl;
        tp.len_fr = nl;
        s_tl = (float)(nl > 0 ? rt.k863_shadow : tp.pos);
        if (grew) {
            // a longer loop from the same start: the head goes to where the
            // timeline is within it, so the loop is back on its beat at once
            uint32_t wi, wo; tape_eff_window(&wi, &wo);
            double wl = (double)wo - (double)wi;
            if (wl > 0.0) {
                double r = fmod(rt.k863_shadow - (double)wi, wl);
                s_xf_pos = tp.pos; s_xf_arm = true;
                tp.pos = (double)wi + (r < 0.0 ? r + wl : r); tp_ovr_seek((uint32_t)tp.pos);
            }
        }
        // SCRUB HEAD "restart" (Setup): a new scrub place starts the loop again
        if (s_wjump) {
            s_wjump = false;
            if (grid && tp.scrub_head == TSH_RESTART && tp.playing && !tp.recording) {
                uint32_t wi, wo; tape_eff_window(&wi, &wo);
                if (!s_xf_arm) { s_xf_pos = tp.pos; s_xf_arm = true; }
                tp.pos = (double)wi; tp_ovr_seek(wi);
            }
        }
        // and the loop CARRIES THE PLAYHEAD: a head left outside the window
        // (the window slid or shrank away from it) comes in at the same place in
        // the loop, instead of playing on until it happens to arrive
        if (tp.playing && tp.len && !(tp.recording && tp.rec_extend)) {
            uint32_t wi, wo; tape_eff_window(&wi, &wo);
            long wl = (long)wo - (long)wi, p = (long)tp.pos;
            if (wl > 0 && (p < (long)wi || p >= (long)wo)) {
                long r = (p - (long)wi) % wl;
                if (r < 0) r += wl;
                if (!s_xf_arm) { s_xf_pos = tp.pos; s_xf_arm = true; }
                tp.pos = (double)((long)wi + r); tp_ovr_seek((uint32_t)tp.pos);
            }
        }
    }
}

// TRANSPORT: what TR1 and TR2 do in this block.
// THE FIRST PLAY OF A TAKE THAT WAS STOPPED CLEARS THE LOOP SETTINGS (Arlo 12-22): a take ended with the stop
// button, or by the tape running out, plays whole and from its start the first time, wherever the Scrub and
// Length knobs were left; each takes charge again when it is next moved. Later stops and starts keep the loop.
// (Matrix offsets on those two destinations are patching, not knob positions, and stand.)
static bool s_first_play;
static void tp_loop_clear(void)
{
    cvmtx_scale_from(&tp.mtx, TPM_WIN, 0.0f);       // Scrub at home, Length full, wherever the knobs are:
    cvmtx_scale_from(&tp.mtx, TPM_LEN, 0.5f);       // the first turn of each is scaled from there
    tp.len_fr = 0; tp.len_off = 0; tp.mov_fr = 0; tp.win_move = 0.0f;
    rt.k725_s_wlive = false; rt.k724_widx = -1;
    rt.k809_s_lset = false; rt.k808_lcell = 0; rt.k810_plen = 0;
    s_lbias = 0;
}

static void tp_transport(const machine_io_t *io)
{
    // A load streams into the SAME bank for seconds and only checked "stopped"
    // when it began: a TR2 take mid-load recorded into it, then the load set len
    // and take_dirty=false over the take (code review 11.4). The transport holds
    // still while a load (incl. Crop's load-back) is in flight: gates read idle.
    machine_io_t io_held;
    if (tp.loading) {
        io_held = *io;
        io_held.trig_rising = 0;
        io_held.trig_level |= 0x03;       // active low: both TRs idle
        io = &io_held;
    }

    // TRIGGER MODES of the transport gate. RETRIG: every hit starts the window
    // again, now (a sampler's one-shot or a re-pitched loop from a sequencer).
    // GATE: as RETRIG, and letting go stops. Neither waits for the bar line, and
    // both stand aside while a take is being recorded (the toggle finishes it).
    if (tp.play_trig != TPT_TOGGLE && !tp.recording && tp.len) {
        if (io->trig_rising & TP_PLAYBIT) {
            uint32_t ein, eout; tape_eff_window(&ein, &eout);
            tp.play_cue = false;
            tp.pos = (double)ein; tp_ovr_seek(ein);
            tp.playing = true;
        } else if (tp.play_trig == TPT_GATE && tp.playing && (io->trig_level & TP_PLAYBIT)) {
            tp.playing = false;                        // active low: the bit set = let go
        }
    } else
    // transport edges: TR1 play/stop, TR2 record punch
    if (io->trig_rising & TP_PLAYBIT) {
        if (tp.play_cue) tp.play_cue = false;      // a second press while waiting: cancel
        else if (tp.playing) {
            if (tp.recording && !tp.rec_extend) {
                // stopping DURING AN OVERDUB: the same ~3 ms blend back to the
                // old audio as a punch-out, then stop. A hard stop left the new
                // audio butting against the old on the tape, a step that played
                // on every pass.
                if (!s_ovr_out) s_ovr_out = TP_OVR_N;
                s_ovr_stop = true;
            } else {
                if (tp.recording) { tp_take_done(tp.len, tp.pos); s_first_play = true; }   // stopping a fresh take: finalize + save (and cancel any pending bar-stop)
                tp.playing = false;
            }
        }
        else if (tp.len) {                         // (a blank tape has nothing to play: TR1 used to "play" it, which only muted the monitor)
            if (s_first_play) { s_first_play = false; tp_loop_clear(); }
            uint32_t ein, eout; tape_eff_window(&ein, &eout);
            double b; float bf;
            // a stamped loop under a locked clock comes in ON ITS BAR LINE: wait
            // (at most a bar) for the clock to reach the bar phase this window
            // start was recorded at. One-shots and unstamped tapes start now.
            if (tp.sync && tp.tape_bf > 0.0f && tp.len && !(tape_pmode_eff() & 1) && tp_clock_beats(&b, &bf)) {
                double d = b - ((double)tp.tape_g0 + (double)ein / (double)tp.tape_bf);
                tp.cue_prev = (float)(d - 4.0 * floor(d / 4.0));
                tp.play_cue = true;
            } else {
                tp.pos = (double)ein;
                tp.playing = true;
            }
        }
    }
    // TR2 record. PUNCH: each validated gate edge toggles record in/out.
    // MOMENTARY: record only while the gate is HELD (active low -> bit clear).
    if (tp.rec_mode == TPR_MOMENTARY) {
        bool gate = !(io->trig_level & TP_RECBIT);
        if (!gate) tp.full_latch = false;                // released: the next hold may record
        if (gate && !tp.recording && !tp.full_latch) {
            if (tp.playing) tape_rec_start();            // overdub while held
            else            tape_begin_fresh();          // fresh take (auto-saves the old one)
        }
        // a pending beat-stop runs to its target; re-requesting every released
        // block fell through to an immediate stop (#95)
        else if (!gate && tp.recording && !tp.rec_stop_target) tape_rec_stop_request();
    } else {
        if (io->trig_rising & TP_RECBIT) {   // the rtr pick, not a hard-wired TR2 (review 11.2)
            tp.tr2_hold = 0; tp.tr2_armed = false;
            if (tp.recording)    { tape_rec_stop_request(); tp.tr2_recgest = false; }  // punch out (quantized)
            else if (tp.playing) { tape_rec_start();   tp.tr2_recgest = true;  }  // overdub (erasable by holding)
            else                 { tape_begin_fresh(); tp.tr2_recgest = true;  }  // stopped: fresh (also erasable)
        }
        // Holding TR2 ~0.7 s after a press that STARTED a recording erases the
        // tape (armed) and the fresh take ROLLS ON RELEASE, so you place the
        // downbeat when you let go. This covers BOTH entry points now (Arlo
        // 2026-07-25): an overdub started from playing, and a fresh take started
        // from stopped — previously only the overdub case armed, so holding from
        // a stopped tape just recorded the hold. A punch-OUT press never arms.
        if (!(io->trig_level & TP_RECBIT)) {             // gate held (active low)
            if (tp.tr2_recgest) {
                tp.tr2_hold += (uint32_t)(MACHINE_BLOCK / 2);
                if (!tp.tr2_armed && tp.tr2_hold >= (uint32_t)(TP_RATE * 7 / 10)) {
                    tp.tr2_armed = true;
                    tape_erase();                        // wipe now (the loop was saved on its finalize)
                }
            }
        } else {                                         // released
            if (tp.tr2_armed) tape_rec_start();          // erased + armed -> the take rolls HERE, on release
            tp.tr2_hold = 0; tp.tr2_armed = false; tp.tr2_recgest = false;
        }
    }

}

// SPEED: clock lock and the Speed knob. Also ends a fresh take that was rolling
// to its bar, and starts a cued play on its bar line. Returns frames of tape
// per output frame for this block.
// PLAY MODE (12-23, Arlo: once / loop / reverse / reverse loop, mappable, playback only).
// REVERSE IS A MIRRORED READ, not a head running backwards: tp.pos still counts forward through the window, so the
// seam, the clock lock, the window knobs and the declicker are untouched, and only the frame that is READ is
// reflected inside the effective window. Recording and overdub always read forward.
static volatile uint8_t s_pm;                           // the mode in force this block (matrix included)
const char *const tape_pmode_name[4] = { "loop", "once", "rev loop", "rev once" };
int tape_pmode_eff(void) { return s_pm; }
static inline uint32_t tp_mirror(uint32_t i, uint32_t ein, uint32_t hi) { return (i >= ein && i < hi) ? hi - 1 - (i - ein) : i; }
uint32_t tape_head_frame(void)
{
    uint32_t p = (uint32_t)tp.pos;
    if (!(s_pm & 2) || tp.recording) return p;
    uint32_t ein, eout; tape_eff_window(&ein, &eout);
    return tp_mirror(p, ein, eout < tp.len ? eout : tp.len);
}
static void tp_pmode_step(const int cvm[8])
{
    static int8_t q;                                    // the source's step, with hysteresis so a level near an edge does not chatter
    int base = (tp.play_rev ? 2 : 0) + (tp.play_oneshot ? 1 : 0);
    float kk, x;
    if (cvmtx_abs(&tp.mtx, TPM_PMODE, &kk)) { x = kk * 3.0f; base = 0; }     // a knob picks the mode outright
    else {
        // a CV steps on from the Setup choice: full depth = all four modes across the input. CV3 and CV4 are the
        // bipolar jacks and rest at mid-scale, so they count from the middle: 0 V is the Setup choice, about
        // 1.7 V a step (up or down); the others count from the bottom.
        const int sc = cvmtx_src(&tp.mtx, TPM_PMODE);
        x = cvmtx_val(&tp.mtx, cvm, TPM_PMODE);
        if (sc == 2 || sc == 3) x = (x - 0.5f * tp.mtx.amt[TPM_PMODE]) * 2.0f;
        x *= 3.0f;
    }
    if (fabsf(x - (float)q) > 0.65f) q = (int8_t)lroundf(x);
    int m = base + q;
    s_pm = (uint8_t)(m < 0 ? 0 : m > 3 ? 3 : m);
}

static double tp_speed_step(float mx_spd, uint32_t ein, uint32_t eout)
{
    double spd = 1.0;
    // ---- clock lock, once per block ---------------------------------------------
    {
        double cb = 0.0; float cbf = 0.0f;
        bool clk = tp_clock_beats(&cb, &cbf);
        // a fresh take rolling to its boundary: cut it where the clock says
        if (tp.recording && tp.rec_extend && tp.rec_target_b > 0.0f) {
            if (!clk) tape_rec_stop();                            // clock went away: stop here
            else if (cb - tp.rec_b0 >= (double)tp.rec_target_b)
                tape_rec_stop_locked(tp.rec_target_b, cb - tp.rec_b0, cbf);
        }
        // cued play: start when the bar phase wraps, landing sub-block exact
        if (tp.play_cue) {
            if (!clk || tp.tape_bf <= 0.0f || !tp.len) { tp.play_cue = false; tp.pos = (double)ein; tp.playing = true; }
            else {
                double d = cb - ((double)tp.tape_g0 + (double)ein / (double)tp.tape_bf);
                float x = (float)(d - 4.0 * floor(d / 4.0));
                if (x < tp.cue_prev) {
                    tp.play_cue = false; tp.playing = true;
                    tp.pos = (double)ein + (double)x * (double)tp.tape_bf;
                    if (tp.pos >= (double)eout) tp.pos = (double)ein;
                }
                tp.cue_prev = x;
            }
        }
        // playback speed: material tempo -> clock tempo, plus a phase term that
        // keeps each tape position on the beat phase it was recorded at. The
        // phase term only applies to a window that is a whole number of beats
        // (a free crop still follows the TEMPO; it has no beat to hold), and is
        // capped at 6 % so a relock glides instead of chirping. P only: the base
        // rate is exact by construction, so there is no standing error for an
        // integrator to remove, and P alone cannot ring.
        bool held = false;
        bool follow = tp.playing && !tp.rec_extend && tp.sync && tp.tape_bf > 0.0f && clk && eout > ein;
        // TAPE SPEED (K5). Following the clock it has three places, half /
        // straight / double, so the loop stays on the beat; free, it is a
        // varispeed of an octave either way with a flat spot at noon. Either
        // way the change GLIDES (a few tens of ms), as a transport would.
        {
                                           // -1 half, 0 straight, +1 double
            float k = tp_clampf(tp.spd_k + 0.5f * mx_spd, 0.0f, 1.0f);
            float tgt;
            // (the three places stay while the clock is away: the knob must not
            // turn into a varispeed under the hand because a cable came out)
            if (follow || (tp.sync && tp.tape_bf > 0.0f && tp.len)) {
                if (rt.k1080_step == 0) { if (k < 0.20f) rt.k1080_step = -1; else if (k > 0.80f) rt.k1080_step = 1; }
                else if (rt.k1080_step < 0) { if (k > 0.28f) rt.k1080_step = (k > 0.80f) ? 1 : 0; }
                else               { if (k < 0.72f) rt.k1080_step = (k < 0.20f) ? -1 : 0; }
                tgt = rt.k1080_step < 0 ? 0.5f : rt.k1080_step > 0 ? 2.0f : 1.0f;
            } else {
                rt.k1080_step = 0;
                float e = fabsf(k - 0.5f) - 0.04f;
                tgt = e <= 0.0f ? 1.0f : exp2f((k < 0.5f ? -e : e) * (1.0f / 0.46f));
            }
            tp.spd_user += (tgt - tp.spd_user) * 0.08f;
            if (fabsf(tgt - tp.spd_user) < 1e-4f * tgt) tp.spd_user = tgt;
            if (follow) held = (tp.spd_user == tgt);           // hold the beat only once it has arrived
        }
        double m = (double)tp.spd_user;
        if (tp.playing && !tp.rec_extend) spd = m;
        if (follow) {
            double base = (double)tp.tape_bf / (double)cbf * m;
            float lb = (float)(eout - ein) / tp.tape_bf;
            float corr = 0.0f;
            if (lb > 0.5f && fabsf(lb - floorf(lb + 0.5f)) < 0.02f) {
                // at half or double speed the tape's beats still have to land
                // on the clock's: m clock-beats of tape pass per clock beat
                double d = m * cb - ((double)tp.tape_g0 + tp.pos / (double)tp.tape_bf);
                float err = (float)(d - floor(d + 0.5));           // nearest beat: -0.5..0.5
                if (!held) err = 0.0f;                             // still gliding: tempo only
                corr = 0.5f * err;
                if (corr > 0.06f) corr = 0.06f; else if (corr < -0.06f) corr = -0.06f;
            }
            else held = false;
            spd = base * (1.0 + (double)corr);
        }
        // an overdub's head can only cover one skipped frame; playback has more room
        { double hi = tp.recording ? 2.0 : 4.0, lo = tp.recording ? 0.5 : 0.25;
          if (spd < lo) spd = lo; else if (spd > hi) spd = hi; }
        if (fabs(spd - 1.0) < 1e-5) spd = 1.0;                    // dead straight stays bit-exact
        tp.speed = (float)spd;
        tp.locked_now = held;
        tp.follow_now = tp.playing && !tp.rec_extend && tp.sync && tp.tape_bf > 0.0f && clk;
    }
    return spd;
}

static void tape_process(int32_t out[MACHINE_BLOCK],
                         const int32_t in[MACHINE_BLOCK],
                         const machine_io_t *io)
{

    tp_feel_deal();                  // Loop Feel, if the UI changed it
    tp_fit_take();                   // a loop window the UI task worked out (tape_fit_kick)

    
    int cvm[8];
    for (int k = 0; k < 8; k++) cvm[k] = cvmed_step(&rt.k1136_med[k], io->cv[k]);

    // The knobs (K5 speed / K6 scrub / K7 length / K8 filter) are ABSOLUTE
    // entries of the CV matrix (tape_mtx_defaults). CV5..CV8 are knob+jack
    // channels, so the CLOCK's channel must never take over a destination —
    // clocking the module the documented way once slammed Drive with the pulse
    // train and churned the autosave per pulse (2026-07-25); cvmtx holds any
    // entry on skip_src. Drive is Setup-only.
    { int cs = clock_core_src(); tp.mtx.skip_src = (cs >= 0 && cs <= 7) ? (int8_t)cs : -1; }

    // CV matrix: one value per destination per block, from the same
    // conditioned snapshot the knobs use. Written before the card branch so
    // Level/Cutoff modulation reaches the card-record path too.
    cvmtx_track(&tp.mtx, cvm);
    float kk = 0.5f;   // ABSOLUTE entries: the source REPLACES the base once moved (old knob curves)
    bool win_live = cvmtx_abs(&tp.mtx, TPM_WIN, &kk);
    float win_k = kk;
    // THE SCRUB KNOB RUNS END TO END: full left = the start of the tape, full
    // right = its end, so the travel reads like the waveform. (The "noon = start"
    // choice and its Setup row went 12-19.)
    if (win_live) tp.win_move = kk * 0.999f;   // (free tapes)
    if (cvmtx_abs(&tp.mtx, TPM_CUT, &kk)) tp.dj_k = kk;   // around noon: low-pass left, high-pass right
    if (cvmtx_abs(&tp.mtx, TPM_RES, &kk)) tp.res01    = kk;
    if (cvmtx_abs(&tp.mtx, TPM_SPD, &kk)) tp.spd_k    = kk;                       // noon = straight
    // offset reads; an ABS source on a dest with no absolute meaning (crop
    // points, level, FX rows) acts as a bipolar knob around centre
    #define TP_MX(d) (cvmtx_abs(&tp.mtx, (d), &kk) ? (kk - 0.5f) * 2.0f : cvmtx_val(&tp.mtx, cvm, (d)))
    tp.mx_in  = TP_MX(TPM_IN);
    tp.mx_out = TP_MX(TPM_OUT);
    tp.mx_win = cvmtx_val(&tp.mtx, cvm, TPM_WIN);   // ABS Window is win_move above
    tp.mx_lvl = TP_MX(TPM_LVL);
    tp.mx_cut = cvmtx_val(&tp.mtx, cvm, TPM_CUT);   // ABS Cutoff is the base above
    // A tape with a tempo puts both loop controls on its beats (the Deck's
    // rules, quant.h): an index held with hysteresis, adopted once it has
    // stood for a few blocks so an ADC spike cannot move the loop.
    bool grid = tp.sync && tp.tape_bf > 0.0f && tp.len;
    // LOOP CHANGE (Setup): a new scrub place or Length rung can wait for the
    // loop's next sixteenth or beat, so a knob or an LFO moves it in time
    bool qgate = true;
    if (grid && tp.loop_q != TLQ_NOW && tp.playing) {
        float q = tp.loop_q == TLQ_BEAT ? tp.tape_bf : tp.tape_bf * 0.25f;
        long c = (long)floorf((s_tl - (float)tp.in_pt) / q);
        qgate = c != s_tlq; s_tlq = c;
    } else s_tlq = -1;
    const tp_ctl_t ctl = { .grid = grid, .qgate = qgate, .win_live = win_live, .win_k = win_k, .cvm = cvm };
    tp_scrub_step(&ctl);
    tp_length_step(&ctl);
    float mx_spd = cvmtx_val(&tp.mtx, cvm, TPM_SPD); // an offset source: +-1 = an octave either way
    tp_pmode_step(cvm);
    // FX param modulation: hand the rack its per-slot offsets (applied inside
    // fxrack_process around each stage; base values stay menu/preset-clean)
    tp_rk.cv1[0] = TP_MX(TPM_FX1A);
    tp_rk.cv2[0] = TP_MX(TPM_FX1B);
    tp_rk.cv1[1] = TP_MX(TPM_FX2A);
    tp_rk.cv2[1] = TP_MX(TPM_FX2B);
    tp_rk.cv_rv  = TP_MX(TPM_RVMX);
    #undef TP_MX

    tp.scope_out = tp.playing && !tp.recording;      // playing: the scope shows what the tape puts out (Arlo 12-22, in green)
    tp_meter(in, MACHINE_BLOCK / 2);
    if (tp.rec_dest == TPD_CARD) { tape_card_process(out, in, io); return; }

    tp_transport(io);

    uint32_t ein = 0, eout = 0;
    tape_eff_window(&ein, &eout);

    double spd = tp_speed_step(mx_spd, ein, eout);   // clock lock and the Speed knob, once per block
    tape_eff_window(&ein, &eout);                    // a take finalized just above moved the window
    bool empty_rec = tp.rec_extend;                  // a fresh take is filling the tape (read once: it holds for the whole block)

    float coef = 0, q = 0;
    tp_flt_plan(&coef, &q);

    bool have_tape = tp.tape.nblk > 0;
    // FX ROUTE — pre/post the RECORD HEAD; see TPFX_* in tape_priv.h. Read once
    // here and used for BOTH what gets printed and what the chain may touch.
    bool fx_post = tp_fx_is_post();
    // fx_apply gates DRIVE, Tape's preamp; rack_on gates the FX rack. OFF
    // bypasses only the RACK: Drive is its own Setup row, and folding it into
    // the bypass made "off" dump ~10 dB whenever Drive was up (tp_softclip is
    // ~1.5*(1+drive*3)) — read as a "major volume drop" rather than as an
    // effects bypass (Arlo 2026-07-25).
    // Drive is an INPUT-path stage and is always printed, whatever the route.
    // It is deliberately NOT moved by POST: on playback it ran over the take a
    // second time, ~4x gain at drive 0.5 the moment you hit play ("volume
    // seems to double", Arlo 2026-07-25). (The filter is on the output: see
    // tp_flt_out.)
    bool fx_apply = tp.recording || (!tp.playing && tp.monitor);
    // Only the RACK follows the route: PRE colours the input and is printed,
    // POST colours the output (playback included) and is not, OFF never runs.
    bool rack_on = tp.fx_route == TPFX_OFF ? false
                 : fx_post ? (tp.playing || tp.recording || tp.monitor)
                           : fx_apply;
    int frames = MACHINE_BLOCK / 2;

    // The record head taps the FULL chain's OUTPUT (prints od/flg/trem/dly/reverb,
    // not just filter/drive). So the frame loop stages the filtered/driven signal
    // into out[] at UNITY (±32767 = the fxchain reference), the block chain runs,
    // THEN we write the post-chain samples to tape and apply the output level LAST.
    // The write PLAN (target frame, len-extend, cap-stop) is decided here and
    // replayed after the chain — it depends only on the playhead, not the sample
    // value, so deferring the actual store is safe.
    uint32_t wpos[MACHINE_BLOCK / 2];
    bool     wdo[MACHINE_BLOCK / 2];
    bool     wfill[MACHINE_BLOCK / 2];
    int16_t  dryv[MACHINE_BLOCK / 2];   // pre-FX source per frame — what POST route prints
    int16_t  dryr[MACHINE_BLOCK / 2];   // its right channel (stereo)
    const bool st = tp_st();            // two channels end to end; mono runs exactly as before
    bool     mixm[MACHINE_BLOCK / 2];   // this frame is an overdub in MIX mode
    float    tmon[MACHINE_BLOCK / 2], tmonr[MACHINE_BLOCK / 2];   // the tape under the head (its monitor)
    float    wg[MACHINE_BLOCK / 2];     // share of the NEW audio in the write (overdub blend-out)
    if (s_xf_arm) { s_xf_arm = false; s_xf_n = TP_XF_N; }
    const uint32_t mhi = eout < tp.len ? eout : tp.len;
    #define MR(i) (rv ? tp_mirror((i), ein, mhi) : (i))
    for (int f = 0; f < frames; f++) {
        const bool rv = (s_pm & 2) && !tp.recording && mhi > ein;     // reverse: playback only
        // source: input while recording-from-input or monitoring; else tape
        float src = 0.0f, srcr = 0.0f;
        uint32_t p = (uint32_t)tp.pos;
        bool on_tape = tp.playing && have_tape && tp.len && p < tp.len;
        float in_mid = (float)(((int32_t)(int16_t)(in[f*2] >> 16) +
                                (int32_t)(int16_t)(in[f*2+1] >> 16)) >> 1) / 32768.0f;
        float in_l = in_mid, in_r = in_mid;
        if (st) { in_l = (float)(int16_t)(in[f*2] >> 16) / 32768.0f; in_r = (float)(int16_t)(in[f*2+1] >> 16) / 32768.0f; }
        // OVERDUB MIX (Setup): an overdub adds the input to what is on the tape
        // instead of replacing it. The head still reads the tape, for the monitor
        // (you hear the loop under what you play) — the sum is made at the write.
        const bool rec_in = tp.recording && tp.rec_src == TPS_INPUT;
        const bool mixod = rec_in && tp.ovr_mix && !empty_rec && on_tape;
        float tl = 0.0f, tr = 0.0f;                       // the tape under the head
        if (mixod) {
            // Off-speed (the clock lock is rarely dead straight) the head must
            // only read frames the overdub has NOT yet added to: this one and
            // the next. This one is kept in case the head is still on it in the
            // next block, after it has been written.
             
            if (p != rt.k1269_mp) { rt.k1269_mp = p; rt.k1269_ml = (float)tp_rd(p); rt.k1269_mr = st ? (float)tp_rdc(1, p) : 0.0f; }
            uint32_t hi = eout < tp.len ? eout : tp.len;
            uint32_t i2 = p + 1 < hi ? p + 1 : ein;
            float fr = (float)(tp.pos - (double)p);
            tl = (rt.k1269_ml + ((float)tp_rd(i2) - rt.k1269_ml) * fr) / 32768.0f;
            if (st) tr = (rt.k1269_mr + ((float)tp_rdc(1, i2) - rt.k1269_mr) * fr) / 32768.0f;
        }
        else if (on_tape && !rec_in) {
            float fr = (float)(tp.pos - (double)p);
            if (spd == 1.0 && fr == 0.0f) {
                tl = (float)tp_rd(MR(p)) / 32768.0f;
                if (st) tr = (float)tp_rdc(1, MR(p)) / 32768.0f;
            }
            else {
                // off-speed: 4-point Hermite across the loop seam (neighbours wrap
                // inside the window, so the seam is read the way it is played)
                uint32_t hi = eout < tp.len ? eout : tp.len;
                uint32_t i0 = p > ein ? p - 1 : (hi > ein ? hi - 1 : p);
                uint32_t i2 = p + 1 < hi ? p + 1 : ein;
                uint32_t i3 = i2 + 1 < hi ? i2 + 1 : ein;
                float y0 = (float)tp_rd(MR(i0)), y1 = (float)tp_rd(MR(p)), y2 = (float)tp_rd(MR(i2)), y3 = (float)tp_rd(MR(i3));
                float c1 = 0.5f * (y2 - y0);
                float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
                float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
                tl = (((c3 * fr + c2) * fr + c1) * fr + y1) / 32768.0f;
                if (st) {
                    y0 = (float)tp_rdc(1, MR(i0)); y1 = (float)tp_rdc(1, MR(p)); y2 = (float)tp_rdc(1, MR(i2)); y3 = (float)tp_rdc(1, MR(i3));
                    c1 = 0.5f * (y2 - y0);
                    c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
                    c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
                    tr = (((c3 * fr + c2) * fr + c1) * fr + y1) / 32768.0f;
                }
            }
        }
        if (rec_in)                                       { src = in_l; srcr = in_r; }
        else if (on_tape)                                 { src = tl; srcr = tr; }
        else if (!tp.playing && tp.monitor)               { src = in_l; srcr = in_r; }
        mixm[f] = mixod; tmon[f] = tl * 32767.0f; tmonr[f] = tr * 32767.0f;
        // the loop heard under a MIX overdub does not pass the source declicker
        // (the input does), so its seam, or any jump of the head, was heard raw
        {   
          if (mixod) {
              if (!rt.k1310_mwas) { rt.k1310_dm.n = 0; rt.k1310_dmr.n = 0; }
              bool mc = rt.k1310_mwas && (p < rt.k1310_mlp || p > rt.k1310_mlp + 5);
              tmon[f] = tp_dk(&rt.k1310_dm, tmon[f], mc);
              if (st) tmonr[f] = tp_dk(&rt.k1310_dmr, tmonr[f], mc);
              rt.k1310_mlp = p;
          }
          rt.k1310_mwas = mixod; }
        if (s_xf_n) {
            if (on_tape && !(tp.recording && tp.rec_src == TPS_INPUT) && s_xf_pos >= 0.0 && s_xf_pos < (double)tp.len) {
                float x = (float)s_xf_n * (1.0f / TP_XF_N);
                float g = x * x * (3.0f - 2.0f * x);              // 1 -> 0
                src += ((float)tp_rd(MR((uint32_t)s_xf_pos)) / 32768.0f - src) * g;
                if (st) srcr += ((float)tp_rdc(1, MR((uint32_t)s_xf_pos)) / 32768.0f - srcr) * g;
                s_xf_pos += spd; s_xf_n--;
            } else s_xf_n = 0;
        }

        // drive, staged at UNITY into out[] for the chain
        float y = src, yr = srcr;
        if (fx_apply && tp.drive > 0.005f) {
            y = tp_softclip(y, tp.drive);
            if (st) yr = tp_softclip(yr, tp.drive);
        }
        // a cut = the source changed, or the tape head jumped (seam, retrigger,
        // a take finalized back to its start)
        uint8_t sid = (tp.recording && tp.rec_src == TPS_INPUT) ? 1 : on_tape ? (rv ? 3 : 2)     // (a flip of direction is a cut too)
                    : (!tp.playing && tp.monitor) ? 1 : 0;
        bool cut = sid != s_dk_id || (sid >= 2 && (p < s_dk_lastp || p > s_dk_lastp + 5));
        s_dk_id = sid; s_dk_lastp = p;
        // a MIX punch-in adds to the tape: the new part comes up from nothing
        // rather than from where the tape was
        if (cut && mixod) { s_dk_src.prev = 0.0f; s_dk_src_r.prev = 0.0f; }
        // and at its punch-out what was heard was input PLUS tape: carry on from that
        {  
          if (cut && rt.k1345_was && sid == 2) { s_dk_src.prev += rt.k1345_wl; s_dk_src_r.prev += rt.k1345_wr; }
          rt.k1345_was = mixod; rt.k1345_wl = tmon[f]; rt.k1345_wr = tmonr[f]; }
        float u = tp_dk(&s_dk_src, y * 32767.0f, cut);
        if (u > 32767.0f) u = 32767.0f; else if (u < -32768.0f) u = -32768.0f;
        // what the POST route prints: post-tone, PRE-rack. "Dry" here means dry
        // of EFFECTS — the tone stage is the preamp and always reaches the tape.
        dryv[f] = (int16_t)u;
        int32_t su = ((int32_t)(int16_t)u) << 16;
        out[f * 2] = su;
        out[f * 2 + 1] = su;
        if (st) {
            float ur = tp_dk(&s_dk_src_r, yr * 32767.0f, cut);
            if (ur > 32767.0f) ur = 32767.0f; else if (ur < -32768.0f) ur = -32768.0f;
            dryr[f] = (int16_t)ur;
            out[f * 2 + 1] = ((int32_t)(int16_t)ur) << 16;
        }

        // plan the record write (the POST-CHAIN sample is stored below). Fresh take
        // extends len; overdub writes within the existing loop.
        wdo[f] = false; wfill[f] = false; wg[f] = 1.0f;
        bool ovr_end = false;
        if (s_ovr_out && tp.recording) {
            wg[f] = (float)s_ovr_out * (1.0f / TP_OVR_N);
            ovr_end = (--s_ovr_out == 0);
        }
        if (tp.recording && have_tape) {
            uint32_t w = (uint32_t)tp.pos;
            if (empty_rec && w < tp.cap) {
                wpos[f] = w; wdo[f] = true;
                if (w + 1 > tp.len) tp.len = w + 1;
                if (w + 1 >= tp.cap) {                   // tape full
                    tape_rec_stop(); tp.playing = false;
                    s_first_play = true;
                    // a momentary gate still held must not roll a fresh take over
                    // the one just finished before its save starts (#102)
                    tp.full_latch = true;
                }
            } else if (!empty_rec && w < tp.len) {
                wpos[f] = w; wdo[f] = true;
                // slower than straight the head sits on a frame twice: a MIX
                // overdub must add to it once
                if (mixod && w == tp.ovr_last) wdo[f] = false;
                // faster than straight, the head steps over a frame now and then:
                // write that one too or the old audio shows through as a tick
                wfill[f] = (w == tp.ovr_last + 2);
                tp.ovr_last = w;
            }
        }

        if (ovr_end) {                           // the overdub's blend-out is written: disarm
            tape_rec_stop();
            if (s_ovr_stop) { s_ovr_stop = false; tp.playing = false; }
        }

        // advance + loop the crop window (or the whole fill while first-recording)
        if (tp.playing) {
            tp.pos += empty_rec ? 1.0 : spd;
            if (!empty_rec) {
                double end = (double)(eout < tp.len ? eout : tp.len);
                if (tp.pos >= end) {
                    if ((s_pm & 1) && !tp.recording) tp.playing = false;  // once: stop at the end
                    // off-speed, carry the overshoot across the seam (the loop
                    // keeps its exact length); straight playback lands on ein
                    double over = tp.pos - end;
                    tp.pos = (spd != 1.0 && over < (double)(eout - ein)) ? (double)ein + over : (double)ein;
                    tp_ovr_seek(ein);                    // (from ein: a head carried past it fills it)
                }
            }
        }
        // quantized punch-out: finalize once the take reaches the target beat/bar
        if (tp.recording && tp.rec_stop_target && tp.pos >= (double)tp.rec_stop_target)
            tape_rec_stop_at(tp.rec_stop_target);
    }

    // FX rack: FX1/FX2 generic slots (in order) then the fixed reverb. Rate
    // effects (delay/flanger/tremolo) lock to the grid when their Sync is on —
    // Tape feeds the current beat BPM in. What it runs on follows FX Route
    // (rack_on above); the rack unpacks->stages->soft-limits once (fxchain.h).
    float bpm = clock_core_beat_bpm();
    if (bpm <= 0.0f) bpm = clock_core_int_bpm();
    if (rack_on) {
        tp_rk.bpm = bpm;
        fxrack_process_i32(&tp_rk, out, frames);
    }

    // PRINT + output: the record head taps the POST-CHAIN buffer (mono = channel
    // mean) so the whole FX chain is captured to tape. Output level is applied
    // LAST as a master — turning Level down no longer changes what's recorded, and
    // the chain always sees the full-scale reference.
    float lvl = tp_lvl_eff();                     // Level + CV matrix offset
    // ... ramped across the block: stepped once a block, an envelope on Level
    // (the VCA duck) put a 1378 Hz staircase on the output
    
    if (rt.k1437_s_lvl < 0.0f) rt.k1437_s_lvl = lvl;
    const float lvl_d = (lvl - rt.k1437_s_lvl) * (1.0f / (float)(MACHINE_BLOCK / 2));
    bool rack_cut = rack_on != s_dk_rack;
    s_dk_rack = rack_on;
    bool wr_chk = tp.save_busy;                   // a background writer is reading the bank
    for (int f = 0; f < frames; f++) {
        int32_t v = ((out[f * 2] >> 16) + (out[f * 2 + 1] >> 16)) >> 1;   // mono, post-chain
        if (wdo[f]) {
            // PRE prints the post-chain sample; POST prints the dry snapshot, so
            // the chain lives after the head and never lands on the tape
            if (!st) {
            int16_t nv = fx_post ? dryv[f] : (int16_t)v;
            if (mixm[f]) {
                float nw = (float)nv * wg[f];
                const float kp = 1.0f - wg[f] * (1.0f - tp.ovr_keep);   // Setup Dub Keep: what stays of the old layer
                if (wfill[f]) tp_wr(wpos[f] - 1, (int16_t)tp_clampf((float)tp_rd(wpos[f] - 1) * kp + nw, -32768.0f, 32767.0f));
                tp_wr(wpos[f], (int16_t)tp_clampf((float)tp_rd(wpos[f]) * kp + nw, -32768.0f, 32767.0f));
            } else {
            if (wg[f] < 1.0f) nv = (int16_t)((float)tp_rd(wpos[f]) * (1.0f - wg[f]) + (float)nv * wg[f]);
            tp_wr(wpos[f], nv);
            if (wfill[f]) tp_wr(wpos[f] - 1, nv);
            }
            }
            // recording over the region a drop/auto-save is emitting: the file
            // will hold a blend, so mark it instead of shipping a silent lie
            if (wr_chk && wpos[f] >= tp.save_a && wpos[f] < tp.save_b) tp.drop_spoiled = true;
        }
        if (st) {
            // two channels: each side of the post-chain buffer goes to its own
            // bank and its own output
            int32_t vl = out[f * 2] >> 16, vr = out[f * 2 + 1] >> 16;
            if (wdo[f]) {
                int16_t nl = fx_post ? dryv[f] : (int16_t)vl, nr = fx_post ? dryr[f] : (int16_t)vr;
                if (mixm[f]) {
                    float a = (float)nl * wg[f], b = (float)nr * wg[f];
                    const float kp = 1.0f - wg[f] * (1.0f - tp.ovr_keep);
                    if (wfill[f]) {
                        tp_wr(wpos[f] - 1, (int16_t)tp_clampf((float)tp_rd(wpos[f] - 1) * kp + a, -32768.0f, 32767.0f));
                        tp_wrc(1, wpos[f] - 1, (int16_t)tp_clampf((float)tp_rdc(1, wpos[f] - 1) * kp + b, -32768.0f, 32767.0f));
                    }
                    nl = (int16_t)tp_clampf((float)tp_rd(wpos[f]) * kp + a, -32768.0f, 32767.0f);
                    nr = (int16_t)tp_clampf((float)tp_rdc(1, wpos[f]) * kp + b, -32768.0f, 32767.0f);
                    tp_wr(wpos[f], nl); tp_wrc(1, wpos[f], nr);
                } else {
                if (wg[f] < 1.0f) {
                    nl = (int16_t)((float)tp_rd(wpos[f]) * (1.0f - wg[f]) + (float)nl * wg[f]);
                    nr = (int16_t)((float)tp_rdc(1, wpos[f]) * (1.0f - wg[f]) + (float)nr * wg[f]);
                }
                tp_wr(wpos[f], nl); tp_wrc(1, wpos[f], nr);
                if (wfill[f]) { tp_wr(wpos[f] - 1, nl); tp_wrc(1, wpos[f] - 1, nr); }
                }
            }
            if (mixm[f]) { vl += (int32_t)tmon[f]; vr += (int32_t)tmonr[f]; }   // hear the loop under the overdub
            rt.k1437_s_lvl += lvl_d;
            float g = rt.k1437_s_lvl * tp_mute_step() * (28000.0f / 32767.0f);
            float ol = tp_dk(&s_dk_out, (float)vl, f == 0 && rack_cut);
            float orr = tp_dk(&s_dk_out_r, (float)vr, f == 0 && rack_cut);
            { const float fc = tp_flt_coef(); ol = tp_flt_out(&tp.flt, ol, fc, q); orr = tp_flt_out(&tp.flt_r, orr, fc, q); }
            ol *= g; orr *= g;
            if (ol > 32000.0f) ol = 32000.0f; else if (ol < -32000.0f) ol = -32000.0f;
            if (orr > 32000.0f) orr = 32000.0f; else if (orr < -32000.0f) orr = -32000.0f;
            if (tp.scope_out) scope_put(&tp.scope, (int16_t)((ol + orr) * 0.5f));     // (a stereo tape fed it nothing while playing: the trace froze, 12-22)
            out[f * 2] = ((int32_t)(int16_t)ol) << 16;
            out[f * 2 + 1] = ((int32_t)(int16_t)orr) << 16;
            continue;
        }
        if (mixm[f]) v += (int32_t)tmon[f];      // hear the loop under the overdub
        // the rack switching in or out (PRE: on for input, off for playback)
        // is a cut of its own, after the chain
        float vo = tp_dk(&s_dk_out, (float)v, f == 0 && rack_cut);
        vo = tp_flt_out(&tp.flt, vo, tp_flt_coef(), q);
        rt.k1437_s_lvl += lvl_d;
        float o = vo * rt.k1437_s_lvl * tp_mute_step() * (28000.0f / 32767.0f);
        if (o > 32000.0f) o = 32000.0f; else if (o < -32000.0f) o = -32000.0f;
        int32_t s = ((int32_t)(int16_t)o) << 16;
        if (tp.scope_out) scope_put(&tp.scope, (int16_t)o);
        out[f * 2] = s;
        out[f * 2 + 1] = s;
    }
    rt.k1437_s_lvl = lvl;                                  // (exactly: no drift from the sum)
}

// ---- edits (UI context, transport stopped) -------------------------------------
// UI context: get every pending write of the current take onto the card before
// the buffer changes under it — a punch-out's queued autosave, a writer in
// flight, then a take still dirty from edits (as a CUT_ take, adopted).
static void tp_settle_saves(void)
{
    tape_autosave_kick();
    while (tp.save_busy) vTaskDelay(pdMS_TO_TICKS(20));
    if (tp.take_dirty && tp.len > 1) {
        tape_spawn_save(tp.cropped ? tp.in_pt : 0, tp.cropped ? tp.out_pt : tp.len, tp.cropped, true);
        while (tp.save_busy) vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (tp.persist_req) { tp.persist_req = false; tp_persist_last(); }
}

// an edit changed the buffer: it is unsaved again, so leaving Tape or loading
// over it writes it out (review #100). Bumping dirty_gen stops a writer still
// running from marking it clean; clearing restore_id drops the saved check.
static void tp_edited(void)
{
    tp.edit_pending = true;              // saved once edits go quiet (tape_edit_save_tick)
    tp.edit_us = esp_timer_get_time();
    tp.take_dirty = true;
    tp.dirty_gen++;
    tp.restore_id[0] = 0;
}

// edits refuse while a writer is reading the banks: the file would hold a blend
// that save_task then marks clean (review #98)
static bool tp_can_edit(void) { return tp_stopped() && !tp.save_busy && tp.len != 0; }
// AN EDIT HOLDS THE TRANSPORT, as a load does (tp.loading: the gates read idle
// and the monitor is ducked). Each edit checked "stopped" once and then walked
// the tape for up to seconds: a TR2 press in that time started a take in a
// buffer being shifted (and Cut's `len -= n` then wrapped), a TR1 press played it.
#define TP_EDIT(ret, name) \
    static ret name##_held(void); \
    ret name(void) { tp.loading = true; machine_block_wait(); ret r = name##_held(); tp.loading = false; return r; } \
    static ret name##_held(void)

static void crop_clamp(void)
{
    if (tp.len == 0) { tp.in_pt = tp.out_pt = 0; return; }
    if (tp.out_pt > tp.len) tp.out_pt = tp.len;
    if (tp.in_pt >= tp.out_pt) tp.in_pt = tp.out_pt > 64 ? tp.out_pt - 64 : 0;
}

int tape_set_len_sel(int sel)
{
    if (!tp_stopped()) return -1;
    tp_settle_saves();                          // bank_free below must not run under the writer
    sel = tp_clampi(sel, 0, TP_LEN_OPTS - 1);
    uint32_t want = TP_LEN_SECS[sel] * TP_RATE;
    tp.cap = 0; tp.len = 0;                     // nothing to play or record into meanwhile
    if (tp_tape_alloc(want) < 0) { tp.cap = 0; return -2; }
    tp.cap = tp.tape.cap;                       // may be trimmed (fail-soft)
    tp.len_sel = sel;
    tp.len = 0; tp.in_pt = tp.out_pt = 0; tp.pos = 0;
    tp.tape_bf = 0.0f;
    memset(tp.peaks, 0, sizeof(tp.peaks));
    tp.peaks_done = 0; tp.peak_span = 0;
    tp.take_dirty = false; tp.cropped = false; tp.restore_id[0] = 0;
    tp.stamp_src = TPST_NONE; tp.an_state = TPA_IDLE; tp.rec_clip = 0;
    return 0;
}

// Setup "Channels". Like a length change it starts from an empty tape: the
// two layouts cannot hold each other's audio in place.
int tape_set_stereo(bool on)
{
    if (!tp_stopped()) return -1;
    if (on == tp.stereo) return 0;
    tp_settle_saves();
    tp.cap = 0; tp.len = 0;
    tp.stereo = on;
    int r = tape_set_len_sel(tp.len_sel);
    svf_reset(&tp.flt_r);
    return r;
}

// The monitor is muted for the whole load (see tp.loading) — this streams from
// the card and can take a while, and on the crop's load-back it happens
// mid-performance, where sitting on the raw line-in is glaring. Wrapped so every
// early-return path re-opens the monitor.
int tape_load(const char *name)
{
    tp.loading = true;
    int r = tape_load_inner(name);
    tp.loading = false;
    if (r == 0) tp.rec_clip = 0;        // a loaded file carries no record of how it was recorded
    return r;
}

static int tape_load_inner(const char *name)
{
    if (!tp_stopped() || tp.tape.nblk == 0 || !name || !name[0]) return -1;
    char path[64];
    if (sample_resolve(name, path, sizeof(path)) != 0) return -2;
    tp_settle_saves();                              // persist the current take before replacing it

    // stream through sampfile in bursts; staging is INTERNAL DMA RAM (FatFS
    // can hand the buffer straight to SDMMC, which cannot target PSRAM)
    const int BURST = 1024;
    int16_t *stage = heap_caps_malloc((size_t)BURST * 2 * sizeof(int16_t), MALLOC_CAP_DMA);
    if (!stage) return -3;

    sd_lock_take();
    FILE *f = fopen(path, "rb");
    sampfile_t sf;
    bool ok = f && sampfile_probe(f, &sf) == 0;
    sd_lock_give();
    if (!ok) { if (f) { sd_lock_take(); fclose(f); sd_lock_give(); } heap_caps_free(stage); return -4; }
    tp.tape_bf = 0.0f;                              // from here the old take is gone; the incoming file has no stamp (yet)

    uint32_t total = sf.frames;
    if (total > tp.cap) total = tp.cap;
    uint32_t done = 0;
    while (done < total) {
        int n = (int)(total - done > (uint32_t)BURST ? (uint32_t)BURST : total - done);
        sd_lock_take();
        size_t got = sampfile_read(f, &sf, stage, (size_t)n);
        sd_lock_give();
        if (got == 0) break;
        for (size_t i = 0; i < got; i++) {
            if (tp_st()) { tp_wr(done + (uint32_t)i, stage[i*2]); tp_wrc(1, done + (uint32_t)i, stage[i*2+1]); continue; }
            int32_t mid = ((int32_t)stage[i*2] + (int32_t)stage[i*2+1]) >> 1;
            tp_wr(done + (uint32_t)i, (int16_t)mid);
        }
        done += (uint32_t)got;
        if ((done & 0x3FFFF) == 0) vTaskDelay(1);      // breathe every ~256k frames
    }
    sd_lock_take();
    fclose(f);
    sd_lock_give();
    heap_caps_free(stage);
    if (done < 2) return -5;

    tp.len = done;
    tp.in_pt = 0; tp.out_pt = done; tp.pos = 0;
    // the take's clock stamp, if it has one: Tape's own keys, else the Deck's
    // (a Deck-analysed track or a Sampler take locks here too)
    {
        char jp[64];
        sample_resolve_aux(name, ".JSN", jp, sizeof(jp));
        cJSON *root = readJSONFileAsCJSON(jp);
        if (root) {
            cJSON *jb = cJSON_GetObjectItemCaseSensitive(root, "tbf");
            cJSON *jg = cJSON_GetObjectItemCaseSensitive(root, "tg0");
            cJSON *jd = cJSON_GetObjectItemCaseSensitive(root, "bpm");
            cJSON *jr = cJSON_GetObjectItemCaseSensitive(root, "grid");
            if (cJSON_IsNumber(jb) && jb->valuedouble >= 2000.0 && jb->valuedouble <= 200000.0) {
                tp.tape_bf = (float)jb->valuedouble;
                tp.tape_g0 = cJSON_IsNumber(jg) ? (float)fmod(fabs(jg->valuedouble), 4.0) : 0.0f;
            } else if (cJSON_IsNumber(jd) && jd->valuedouble >= 20.0 && jd->valuedouble <= 1000.0) {
                tp.tape_bf = (float)((double)TP_RATE * 60.0 / jd->valuedouble);
                double g = cJSON_IsNumber(jr) ? jr->valuedouble / (double)tp.tape_bf : 0.0;   // downbeat, in beats
                tp.tape_g0 = (float)fmod(4.0 - fmod(g, 4.0), 4.0);
            }
            cJSON_Delete(root);
        }
    }
    // NO STAMP: a file that fitted whole is taken for a LOOP — a power-of-two
    // number of beats at a tempo between 80 and 160 — so a trimmed loop locks at
    // once ("Loop Beats" in Setup corrects a wrong guess). A file cut off by the
    // tape length is not a loop: the Deck's tempo analysis finds its beat instead,
    // in the background.
    tp.stamp_src = tp.tape_bf > 0.0f ? TPST_TAKE : TPST_NONE;
    tp.an_state = TPA_IDLE; tp.an_want = false;
    bool want_an = false;
    if (tp.tape_bf <= 0.0f && tp.lb_bf >= 2000.0f && !strcmp(name, tp.lb_id)) {
        tp.tape_bf = tp.lb_bf; tp.tape_g0 = 0.0f;   // the beat count set by hand for this sample
        tp.stamp_src = TPST_GUESS;
    }
    if (tp.tape_bf <= 0.0f) {
        if (sf.frames <= tp.cap) {
            int n = 1;
            while (n < 256 && 60.0f * (float)n * TP_RATE / (float)done < 80.0f) n *= 2;
            tp.tape_bf = (float)done / (float)n;
            tp.tape_g0 = 0.0f;
            tp.stamp_src = TPST_GUESS;
        } else want_an = true;                      // started after the load returns (restore_id set)
    }
    tp.take_dirty = false; tp.cropped = false;     // loaded content isn't an unsaved recording
    snprintf(tp.restore_id, sizeof(tp.restore_id), "%s", name);   // reload this on return
    tp_persist_last();                                            // survive a reboot, not just a clean leave
    tape_window_to_bars();
    tape_rebuild_peaks(true);
    if (want_an) tape_tempo_start();
    return 0;
}

// ---- tempo for a loaded sample ------------------------------------------------
// A stamped tape whose length is not a whole number of beats (a long file cut off
// by the tape) cannot loop on the beat: the seam lands mid-beat and there is no
// phase to hold. Set the play window to the whole BARS that fit, from the first
// bar line. A tape that is already whole (a take, a trimmed loop) is left alone.
void tape_window_to_bars(void)
{
    if (tp.tape_bf <= 0.0f || !tp.len) return;
    float beats = (float)tp.len / tp.tape_bf;
    if (fabsf(beats - floorf(beats + 0.5f)) < 0.02f) return;
    float first = fmodf(4.0f - tp.tape_g0, 4.0f) * tp.tape_bf;          // frame of the first bar line
    int bars = (int)(((float)tp.len - first) / (4.0f * tp.tape_bf));
    if (bars < 1) { first = 0.0f; bars = (int)((float)tp.len / (4.0f * tp.tape_bf)); }
    if (bars < 1) return;
    tp.in_pt = (uint32_t)(first + 0.5f);
    tp.out_pt = (uint32_t)(first + (float)bars * 4.0f * tp.tape_bf + 0.5f);
    if (tp.out_pt > tp.len) tp.out_pt = tp.len;
}

int tape_loop_beats(void)
{
    return (tp.tape_bf > 0.0f && tp.len) ? (int)((float)tp.len / tp.tape_bf + 0.5f) : 0;
}
void tape_set_loop_beats(int n)
{
    if (!tp.len) return;
    if (n < 1) n = 1;
    if (n > 512) n = 512;
    while (n > 1 && (float)tp.len / (float)n < 2000.0f) n /= 2;   // 2000 frames a beat is the floor everywhere else
    if ((float)tp.len / (float)n < 2000.0f) return;
    tp.tape_bf = (float)tp.len / (float)n;
    tp.stamp_src = TPST_GUESS;
    strlcpy(tp.lb_id, tp.restore_id, sizeof(tp.lb_id));   // remembered for this sample (autosave)
    tp.lb_bf = tp.tape_bf;
    machine_state_dirty();
}

static worker_t s_an;
static char s_an_id[SAMPLE_ID_LEN];
static bool tp_an_busy(void) { return tp.loading || tp.save_busy || recording_is_active(); }

static void tape_tempo_task(void *pv)
{
    (void)pv;
    bpm_result_t res;
    int rc = bpm_analyze(s_an_id, tp_an_busy, &s_an.run, &tp.an_progress, &res);
    // adopt only if that sample is still the one on the tape
    if (rc == 0 && s_an.run && !strcmp(s_an_id, tp.restore_id) && res.bpm >= 20.0f && res.bpm <= 1000.0f) {
        float bf = TP_RATE * 60.0f / res.bpm;
        double g = (double)res.grid / (double)bf;                       // downbeat, in beats
        tp.tape_g0 = (float)fmod(4.0 - fmod(g, 4.0), 4.0);
        tp.tape_bf = bf;
        tp.stamp_src = TPST_FOUND;
        // (this lands a minute after the load: a loop that is playing, or a
        // window set by hand meanwhile, is not moved from under the player)
        if (!tp.playing && !tp.recording && !tp.cropped) tape_window_to_bars();
        // cache it the way the Deck does, so the next load (here or on a Deck) has it
        char jp[64];
        sample_resolve_aux(s_an_id, ".JSN", jp, sizeof(jp));
        sd_lock_take();
        cJSON *root = readJSONFileAsCJSON(jp);
        if (!root) root = cJSON_CreateObject();
        if (root) {
            cJSON_DeleteItemFromObjectCaseSensitive(root, "bpm");
            cJSON_DeleteItemFromObjectCaseSensitive(root, "grid");
            cJSON_DeleteItemFromObjectCaseSensitive(root, "dver");
            cJSON_DeleteItemFromObjectCaseSensitive(root, "conf");
            cJSON_AddNumberToObject(root, "bpm", res.bpm);
            cJSON_AddNumberToObject(root, "grid", (double)res.grid);
            cJSON_AddNumberToObject(root, "dver", 2);
            cJSON_AddNumberToObject(root, "conf", (double)res.conf);
            char *s = cJSON_Print(root);
            cJSON_Delete(root);
            if (s) { writeJSONFile(jp, s); free(s); }
        }
        sd_lock_give();
        tp.an_state = TPA_DONE;
    } else if (!tp.an_want && !strcmp(s_an_id, tp.restore_id)) tp.an_state = TPA_FAIL;   // (not when it was stopped for another sample)
    worker_exit(&s_an);
}

int tape_tempo_start(void)
{
    if (!tp.restore_id[0]) return -1;
    if (s_an.alive) {                    // still on the sample before this one: stop it, start again when it has gone
        s_an.run = false; tp.an_want = true;
        tp.an_progress = 0; tp.an_state = TPA_RUN;
        return 0;
    }
    strlcpy(s_an_id, tp.restore_id, sizeof(s_an_id));
    tp.an_progress = 0;
    tp.an_state = TPA_RUN;
    if (!worker_spawn(&s_an, tape_tempo_task, "tape_an", 6144, NULL, 4, NULL)) { tp.an_state = TPA_FAIL; return -1; }
    return 0;
}

void tape_clear(void)
{
    if (!tp_stopped()) return;
    tp.len = 0; tp.in_pt = tp.out_pt = 0; tp.pos = 0;
    tp.tape_bf = 0.0f;
    memset(tp.peaks, 0, sizeof(tp.peaks));
    tp.peaks_done = 0; tp.peak_span = 0;
    tp.take_dirty = false; tp.cropped = false; tp.restore_id[0] = 0;   // explicit wipe = discard
    tp.stamp_src = TPST_NONE; tp.an_state = TPA_IDLE; tp.rec_clip = 0;
    tp_persist_last();                   // and not back after a reboot
}

TP_EDIT(int, tape_norm_e)
{
    if (!tp_can_edit()) return -1;
    crop_clamp();
    int pk = 1;
    const int nch = TP_NCH;                       // one gain for both sides: the image stays put
    for (int c = 0; c < nch; c++)
    for (uint32_t i = tp.in_pt; i < tp.out_pt; i++) { int v = tp_rdc(c, i); if (v < 0) v = -v; if (v > pk) pk = v; }
    float g = 31000.0f / (float)pk;
    if (g <= 1.001f && g >= 0.999f) return 0;
    for (int c = 0; c < nch; c++)
    for (uint32_t i = tp.in_pt; i < tp.out_pt; i++) {
        float v = (float)tp_rdc(c, i) * g;
        tp_wrc(c, i, (int16_t)tp_clampf(v, -32768.0f, 32767.0f));
    }
    tp_edited();
    tape_rebuild_peaks(true);
    return 0;
}
void tape_norm(void) { tape_norm_e(); }

TP_EDIT(int, tape_reverse_e)
{
    if (!tp_can_edit()) return -1;
    crop_clamp();
    for (int c = 0, nch = TP_NCH; c < nch; c++) {
        uint32_t a = tp.in_pt, b = tp.out_pt - 1;
        while (a < b) { int16_t t = tp_rdc(c, a); tp_wrc(c, a, tp_rdc(c, b)); tp_wrc(c, b, t); a++; b--; }
    }
    tp.tape_bf = 0.0f; tp.stamp_src = TPST_NONE;   // the beat grid is mirrored: the stamp no longer fits
    tp_edited();
    tape_rebuild_peaks(true);
    return 0;
}
void tape_reverse(void) { tape_reverse_e(); }

TP_EDIT(int, tape_fade_e)
{
    if (!tp_can_edit()) return -1;
    crop_clamp();
    uint32_t n = tp.out_pt - tp.in_pt;
    uint32_t F = TP_RATE * TP_FADE_MS / 1000;
    if (F * 2 > n) F = n / 2;
    for (uint32_t i = 0; i < F; i++) {
        float g = (float)i / (float)F;
        for (int c = 0, nch = TP_NCH; c < nch; c++) {
            tp_wrc(c, tp.in_pt + i, (int16_t)((float)tp_rdc(c, tp.in_pt + i) * g));
            tp_wrc(c, tp.out_pt - 1 - i, (int16_t)((float)tp_rdc(c, tp.out_pt - 1 - i) * g));
        }
    }
    if (F) tp_edited();
    tape_rebuild_peaks(true);
    return 0;
}
void tape_fade(void) { tape_fade_e(); }

// ---- save take -> pool take (background job) -----------------------------------
// Writes frames [save_a, save_b) as usr/<id>.WAV. Manual "Save Crop" and the
// auto-save both stage save_a/save_b/save_crop then spawn this.
static void save_task(void *pv)
{
    (void)pv;
    uint32_t a = tp.save_a, b = tp.save_b;
    char path[48];
    snprintf(path, sizeof(path), "/sdcard/usr/TAPE/%s.WAV", tp.save_id);   // Tape home folder (usr/TAPE now in SF_DIRS)
    // chunk on the HEAP, not the task stack (first hw run wedged in
    // "saving...": 2 KB stack buffer + FatFS frames overflowed 4 KB)
    int16_t *chunk = heap_caps_malloc(512 * 2 * sizeof(int16_t), MALLOC_CAP_DMA);
    FILE *f = NULL;
    sd_lock_take();
    f = fopen(path, "wb");
    if (f) sampwav_start(f);
    sd_lock_give();
    if (!f || !chunk) {
        if (f) { sd_lock_take(); fclose(f); sd_lock_give(); }
        if (chunk) heap_caps_free(chunk);
        ESP_LOGE(TAG, "save: %s failed", f ? "alloc" : "fopen");
        tp.save_id[0] = 0; tp.save_ok = false; tp.save_busy = false;
        vTaskDelete(NULL); return;
    }

    bool ok = true;
    for (uint32_t i = a; i < b; ) {
        int n = 0;
        while (n < 512 && i < b) { int16_t v = tp_rd(i); chunk[n*2] = v; chunk[n*2+1] = tp_st() ? tp_rdc(1, i) : v; n++; i++; }
        sd_lock_take();
        if (fwrite(chunk, sizeof(int16_t) * 2, n, f) != (size_t)n) ok = false;   // card full
        sd_lock_give();
        if ((i & 0xFFFF) < 1024) vTaskDelay(1);   // yield ~every 64k frames, not every chunk
    }
    sd_lock_take();
    sampwav_finish(f);
    fclose(f);
    // minimal sidecar: /files lists ONLY ids with a .JSN ("complete sample")
    char jp[48];
    snprintf(jp, sizeof(jp), "/sdcard/usr/TAPE/%s.JSN", tp.save_id);
    FILE *jf = fopen(jp, "w");
    if (jf) {
        fprintf(jf, "{\"src\":\"tape\",\"crop\":%s", tp.save_crop ? "true" : "false");
        if (tp.save_bf > 0.0f) {
            // CLOCK STAMP. tbf/tg0 are Tape's own (exact frames per beat, bar phase
            // at frame 0); bpm/grid/dver/conf are the Deck's convention for the
            // same fact (grid = the first downbeat, in frames), so a Tape take
            // arrives in the Deck already analysed.
            float grid = tp.save_g0 > 0.0005f ? (4.0f - tp.save_g0) * tp.save_bf : 0.0f;
            fprintf(jf, ",\"tbf\":%.4f,\"tg0\":%.5f,\"bpm\":%.4f,\"grid\":%u,\"dver\":2,\"conf\":1.0",
                    (double)tp.save_bf, (double)tp.save_g0,
                    (double)((float)TP_RATE * 60.0f / tp.save_bf), (unsigned)(grid + 0.5f));
        }
        fputs("}", jf);
        fclose(jf);
    }
    sd_lock_give();
    heap_caps_free(chunk);
    if (!ok)
        ESP_LOGE(TAG, "take %s: SHORT WRITE (card full?) — file is truncated", tp.save_id);
    else if (tp.drop_spoiled)
        ESP_LOGW(TAG, "take %s was recorded over WHILE saving — content is a blend", tp.save_id);
    else
        ESP_LOGI(TAG, "saved take -> %s", tp.save_id);
    // The take is now on the card: mark it clean, or every later trigger (the
    // next load, leaving Tape) saved it AGAIN as a new CUT_ file and repointed
    // tapelast (code review 11.5). Only for an ADOPTING save of intact content
    // that nothing has recorded into since the save began.
    if (ok && tp.save_adopt && !tp.save_keep_dirty && !tp.drop_spoiled && tp.dirty_gen == tp.save_gen)
        tp.take_dirty = false;
    // ... and it becomes the restore target only now. Named when the write
    // STARTED, a failed or short write left tapelast pointing at a file that
    // was missing or cut off. (CONFIG is written by the UI task: persist_req.)
    if (ok && tp.save_adopt && !tp.drop_spoiled && tp.dirty_gen == tp.save_gen) {
        snprintf(tp.restore_id, sizeof(tp.restore_id), "%s", tp.save_id);
        tp.persist_req = true;
    }
    tp.save_ok = ok;
    tp.save_busy = false;
    vTaskDelete(NULL);
}

// mint a marked id (TLP_ = the loop as cropped, CUT_ = full take) and spawn the
// writer for [a,b). Must run in a NON-audio task (SD readdir + xTaskCreate).
// ADOPT = "this file now IS the take": it becomes the restore target, so the
// buffer reloads as this id on return. The Crop DROP passes adopt=false — it
// only copies a region out to the card and must leave the take's own identity
// (and its unsaved-ness) alone, or dropping a loop would silently repoint
// tapelast at the excerpt and mark the still-unsaved full take clean.
static int tape_spawn_save_ex(uint32_t a, uint32_t b, bool crop, bool adopt, bool keep_dirty);
static int tape_spawn_save(uint32_t a, uint32_t b, bool crop, bool adopt)
{
    return tape_spawn_save_ex(a, b, crop, adopt, false);
}

static int tape_spawn_save_ex(uint32_t a, uint32_t b, bool crop, bool adopt, bool keep_dirty)
{
    if (b <= a || tp.save_busy) return -1;
    // TLP_ = a saved LOOP (the Crop gesture), CUT_ = a whole take.
    const char *pfx = crop ? "TLP_" : "CUT_";
    int idx = sample_next_index(pfx);
    if (idx < 0) idx = 0;
    // long filenames are on: past 9999 the id just grows (it was clamped for
    // 8.3, so CUT_9999 was overwritten forever after — G2-7)
    snprintf(tp.save_id, sizeof(tp.save_id), "%s%04d", pfx, idx);
    tp.save_a = a; tp.save_b = b; tp.save_crop = crop;
    // the stamp travels with the take: frame `a` of the tape is frame 0 of the file
    tp.save_bf = tp.tape_bf;
    tp.save_g0 = tp.tape_bf > 0.0f ? (float)fmod((double)tp.tape_g0 + (double)a / (double)tp.tape_bf, 4.0) : 0.0f;
    tp.save_adopt = adopt; tp.save_keep_dirty = keep_dirty; tp.save_gen = tp.dirty_gen;
    tp.drop_spoiled = false;          // arm the overwrite detector for THIS write
    tp.save_ok = false;
    tp.save_busy = true;
    if (xTaskCreate(save_task, "tape_sv", 8192, NULL, 4, NULL) != pdPASS) {
        tp.save_busy = false; tp.save_id[0] = 0; return -2;
    }
    return 0;
}

// CROP (Arlo 2026-07-25): write the LOOPED AREA out to a new TLP_ take, then
// load that file back as the tape's content — so the gesture both banks the loop
// and crops down to it.
//
// Deliberately allowed WHILE PLAYING (the old version required a stopped
// transport, which is why the button looked dead — auditioning a loop is
// precisely when you want to keep it). Only RECORDING is refused: the audio task
// is writing the buffer then, so a read pass would capture a moving target.
// The region is the EFFECTIVE window (tape_eff_window), not the raw crop points,
// so the Scrub knob and the CV matrix's In/Out/Scrub modulation are included —
// what you HEAR looping is what lands in the file.
//
// The write itself passes adopt=false so it does not claim the take's identity
// here; the ADOPTION happens in tape_drop_adopt_kick() once the file is closed,
// via tape_load(), which persists an unsaved take WHOLE before replacing the
// buffer. So cropping never costs you the material outside the loop.
int tape_save_crop(void)
{
    if (tp.recording || tp.len == 0 || tp.save_busy || tp.adopt_id[0]) return -1;
    crop_clamp();
    uint32_t a, b;
    tape_eff_window(&a, &b);                 // the audible loop, modulation included
    int r = tape_spawn_save(a, b, true, false);
    if (r == 0) {
        snprintf(tp.adopt_id, sizeof(tp.adopt_id), "%s", tp.save_id);
        tp.adopt_resume = tp.playing;        // rolling before -> keep rolling after
    }
    return r;
}

// UI task: the writer has closed the crop file — load it back as the tape. Runs
// from the menu tick, so it never races the writer or touches SD from audio
// context. tape_load() needs a stopped transport and auto-saves a dirty take
// first (that is the "nothing is lost" guarantee); playback resumes from the
// top of the new take if it was rolling when the crop was pressed.
void tape_drop_adopt_kick(void)
{
    if (!tp.adopt_id[0] || tp.save_busy) return;
    char id[16];
    snprintf(id, sizeof(id), "%s", tp.adopt_id);
    bool resume = tp.adopt_resume;
    tp.adopt_id[0] = 0;                      // one shot, whatever the outcome
    if (tp.drop_spoiled) {                   // file is a blend — don't adopt a bad take
        ESP_LOGW(TAG, "crop %s recorded over mid-write — not adopting", id);
        return;
    }
    if (!tp.save_ok) {                       // fopen/alloc failed or short write (#103)
        ESP_LOGE(TAG, "crop %s: save failed — not adopting", id);
        return;
    }
    // hold the gates (tp.loading) BEFORE the recording check, so a punch-in
    // cannot land between the check and the load (review #99)
    tp.loading = true;
    machine_block_wait();
    if (tp.recording) {
        tp.loading = false;
        ESP_LOGW(TAG, "crop %s: recording — not adopting", id);
        return;
    }
    tp.playing = false;                      // tape_load refuses unless stopped
    int lr = tape_load(id);                  // clears tp.loading on return
    if (lr != 0) {
        ESP_LOGE(TAG, "crop %s: load-back failed (%d)", id, lr);
        if (resume) tp.playing = true;       // keep the take rolling as it was
        return;
    }
    if (resume) { tp.pos = (double)tp.in_pt; tp.playing = true; }
}

// UI task, every slow tick on any Tape page: a take that was edited and then
// left alone for TP_EDIT_QUIET_US is written out once (a CUT_ take, adopted, so
// tapelast points at it). Before, edits reached the card only on leave or
// load, and a power cut lost them; a burst of Norm/Rev/Fade makes ONE file.
// Always the WHOLE take (Arlo 10-11): with a crop set, the take stays dirty,
// so leaving or loading still writes and adopts the crop as before — the quiet
// save is a safety net and never drops the material outside the crop.
#define TP_EDIT_QUIET_US (10LL * 1000000)
void tape_edit_save_tick(void)
{
    if (!tp.edit_pending) return;
    if (tp.recording || tp.save_busy || tp.autosave_req || tp.loading) return;
    if (esp_timer_get_time() - tp.edit_us < TP_EDIT_QUIET_US) return;
    tp.edit_pending = false;
    if (!tp.take_dirty || tp.len <= 1) return;
    if (tape_spawn_save_ex(0, tp.len, false, true, tp.cropped) == 0)
        ESP_LOGI(TAG, "edited take saved after a quiet pause%s", tp.cropped ? " (whole; crop kept)" : "");
}

// ---- the window of a fresh take (UI task) ---------------------------------------
// FAVOUR 32 BEATS, FROM THE BEST FIRST BEAT (Arlo 12-17). A fresh take that ran
// past 32 beats (a late punch-out, a tape that filled) keeps all of its audio,
// but its loop window becomes 32 beats (64, 128 on a longer tape) starting on a
// downbeat that is found in the audio:
//   1. an onset strength per 256 frames, from the level of the take;
//   2. the beat PHASE whose beats, over the whole take, land on the most onset;
//   3. of the four bar positions, the one whose downbeats are strongest;
//   4. the earliest such downbeat that leaves room for the window.
// A take under 32 beats is left as it is. Runs once per take, before its
// autosave is spawned, so the stamp it sets travels in the file's sidecar.
#define TP_FIT_HOP 256
void tape_fit_kick(void)
{
    if (!tp.fit_req) return;
    if (tp.recording) return;                         // rolling again already: that take will ask for itself
    tp.fit_req = false;
    float bf = tp.fit_bf;
    uint32_t len = tp.len;
    if (bf < 2000.0f || len < 64 || tp.rec_dest != TPD_TAPE) return;
    float beats = (float)len / bf;
    // 32 beats when the take holds them, 16 when it holds those (12-18); a shorter take stays whole
    if (beats < 15.95f) return;
    int nb = beats < 31.95f ? 16 : 32;
    const float nbmin = (float)nb - 0.05f;
    uint32_t start = 0;
    int nh = (int)(len / TP_FIT_HOP);
    // (internal RAM on purpose: the tempo search below reads this a million
    // times, which from PSRAM would hold the bus the audio task needs)
    uint16_t *e = nh > 64 ? malloc((size_t)nh * sizeof(uint16_t)) : NULL;
    if (e) {
        const bool st = tp_st();
        for (int h = 0; h < nh; h++) {                // the level, a sample in eight
            int pk = 0;
            for (uint32_t i = (uint32_t)h * TP_FIT_HOP, z = i + TP_FIT_HOP; i < z; i += 8) {
                int v = tp_rd(i); if (v < 0) v = -v; if (v > pk) pk = v;
                if (st) { v = tp_rdc(1, i); if (v < 0) v = -v; if (v > pk) pk = v; }
            }
            e[h] = (uint16_t)pk;
            // ~4,000 PSRAM reads a burst, then a rest: the audio task shares
            // the bus and runs three times slower while a scan holds it. This
            // was 8,000 (16,000 stereo) a burst, on every take of 16 beats or
            // more, a filled tape included.
            if ((h & (st ? 63 : 127)) == (st ? 63 : 127)) vTaskDelay(1);
        }
        // onset = the rise over the two hops before, kept in place (back to front)
        for (int h = nh - 1; h >= 2; h--) { int d = (int)e[h] - ((int)e[h - 1] + (int)e[h - 2]) / 2; e[h] = (uint16_t)(d > 0 ? d : 0); }
        e[0] = e[1] = 0;
        #define ON(i) ((i) < 1 || (i) >= nh - 1 ? 0u : (uint32_t)(e[(i) - 1] > e[(i)] ? (e[(i) - 1] > e[(i) + 1] ? e[(i) - 1] : e[(i) + 1]) : (e[(i)] > e[(i) + 1] ? e[(i)] : e[(i) + 1])))
        // 2. the beat: the clock's tempo is close, not exact (a listener's
        // reading, a player a shade off it), and over 32 beats a tenth of a
        // percent is an audible seam. Try the tempos within 2 % of the clock
        // and keep the one whose beats collect the most onset, with its phase.
        // The clock's own tempo wins unless another is clearly better.
        float bf0 = bf, bestbf = bf; int bestp = 0; uint32_t bests = 0, s_clock = 0;
        for (int t = 0; t <= 40; t++) {
            float tb = bf0 * (1.0f + (float)(t == 0 ? 0 : (t + 1) / 2 * ((t & 1) ? 1 : -1)) * 0.001f);   // 0, +1, -1, +2, -2 ... tenths of a percent
            float hpb = tb / (float)TP_FIT_HOP;
            int np = (int)hpb, nbeat = (int)((float)len / tb);
            uint32_t top = 0; int topp = 0;
            for (int ph = 0; ph < np; ph++) {
                uint32_t sum = 0;
                for (int k = 0; k < nbeat; k++) sum += ON((int)((float)ph + (float)k * hpb + 0.5f));
                if (sum > top) { top = sum; topp = ph; }
            }
            if (t == 0) s_clock = top;
            if (top > bests && (t == 0 || top > s_clock + s_clock / 16)) { bests = top; bestp = topp; bestbf = tb; }
            if ((t & 3) == 3) vTaskDelay(1);
        }
        if ((float)len / bestbf >= nbmin) bf = bestbf; else bestp = bestp % (int)(bf / (float)TP_FIT_HOP);   // (a slower beat that no longer fits the window: keep the clock's)
        beats = (float)len / bf;
        float hpb = bf / (float)TP_FIT_HOP;
        int nbeat = (int)beats;
        while ((float)(nb * 2) <= beats + 0.05f && nb < 256) nb *= 2;
        float slack = (float)len - (float)nb * bf;
        if (slack < 0.0f) slack = 0.0f;
        uint32_t bar[4] = { 0, 0, 0, 0 };             // 3. the bar position
        for (int k = 0; k < nbeat; k++) bar[k & 3] += ON((int)((float)bestp + (float)k * hpb + 0.5f));
        int jmax = (int)((slack - (float)bestp * TP_FIT_HOP) / bf);   // 4. beats that leave room
        if (jmax < 0) jmax = 0;
        int bj = 0; uint32_t bv = 0;
        for (int j = 0; j <= jmax; j++) if (bar[j & 3] > bv) { bv = bar[j & 3]; bj = j; }
        #undef ON
        float s0 = (float)bestp * TP_FIT_HOP + (float)bj * bf;
        if (s0 > slack) s0 = slack;
        if (s0 < 0.0f) s0 = 0.0f;
        start = (uint32_t)(s0 + 0.5f);
        free(e);
        ESP_LOGI(TAG, "take fit: %.1f beats -> %d from %.2f s (beat %.1f frames, clock %.1f; bar pos %d)", (double)beats, nb, (double)(s0 / TP_RATE), (double)bf, (double)bf0, bj & 3);
    } else while ((float)(nb * 2) <= beats + 0.05f && nb < 256) nb *= 2;
    float win = (float)nb * bf;
    if (tp.recording || tp.len != len) return;        // the tape moved on while this ran
    if (!e) ESP_LOGW(TAG, "take fit: no RAM for the downbeat search, window from the start");
    uint32_t out = start + (uint32_t)(win + 0.5f);
    if (out > len) out = len;
    // hand it to the audio task, which takes all of it between two blocks (four
    // stores from here could land either side of a block: a stamp without its
    // window, or a punch-in in between)
    s_fit.bf = bf;
    s_fit.g0 = (float)fmod(4.0 - fmod((double)start / (double)bf, 4.0), 4.0);   // a bar line at the window start
    s_fit.in = start; s_fit.out = out; s_fit.len = len;
    s_fit.ready = true;
    machine_block_wait();                             // (the save that follows carries the stamp)
    if (s_fit.ready) tp_fit_take();                   // no audio block came by: nothing to race with
}

// UI task: spawn the auto-save the audio task requested (buffer is held intact
// while pending), and the other jobs the audio and writer tasks hand over.
// Called every menu tick.
void tape_autosave_kick(void)
{
    tape_fit_kick();                 // the window (and the stamp) first: the save carries them
    if (tp.persist_req) { tp.persist_req = false; tp_persist_last(); }
    if (tp.an_want && !s_an.alive) { tp.an_want = false; tape_tempo_start(); }
    if (tp.save_missed && !tp.save_busy && !tp.autosave_req) {
        tp.save_missed = false;
        if (tp.take_dirty && tp.len > 1 && !tp.recording) {
            tp.save_a = tp.cropped ? tp.in_pt : 0;
            tp.save_b = tp.cropped ? tp.out_pt : tp.len;
            tp.save_crop = tp.cropped;
            tp.autosave_req = true;
        }
    }
    if (!tp.autosave_req || tp.save_busy) return;
    tp.autosave_req = false;
    tape_spawn_save(tp.save_a, tp.save_b, tp.save_crop, true);
}

// UI task: reload the take persisted on the last leave (CONFIG "tapelast"), so
// work-in-progress survives a machine switch. Silent no-op if empty or the file
// is gone (e.g. the take was deleted from the card).
void tape_restore_last(void)
{
    char id[SAMPLE_ID_LEN];
    if (configGetStringSetting("tapelast", id, sizeof(id)) != 1 || !id[0]) return;
    char path[64];
    if (sample_resolve(id, path, sizeof(path)) != 0) return;   // file no longer on card
    tape_load(id);                                             // sets restore_id + peaks
}

// UI task: in card mode keep the streaming recorder armed so a TR2 punch starts
// instantly (prepare does the heavy SD scan + writer-task create off the audio
// task); also consume the writer's "saved" flag so it can't auto-load into the
// next machine. Cancels a parked writer when card mode is left.
void tape_card_service(void)
{
    int v; char fn[48];
    if (recording_poll_load(&v, fn) && tp.rec_dest == TPD_CARD) {   // (also clears a completed-take flag: leak guard)
        // the take that was just saved, for the page's title (12-24): the name alone, no folder, no extension
        const char *b = strrchr(fn, '/'); b = b ? b + 1 : fn;
        strlcpy(tape_card_last, b, sizeof(tape_card_last));
        char *dot = strrchr(tape_card_last, '.'); if (dot) *dot = 0;
    }
    if (tp.rec_dest != TPD_CARD) {
        tape_card_last[0] = 0;
        if (recording_is_prepared() && !recording_is_active()) recording_cancel_prepared();
        return;
    }
    if (!recording_is_active() && !recording_is_prepared()) {
        recording_set_prefix("TAP");
        recording_prepare(-1);                 // re-arm for the next punch-in
    }
}

// ---- peaks (UI task) ------------------------------------------------------------
// What the waveform strip shows. A finished take fills it. A take being
// recorded grows across a span that doubles (2, 4, 8 ... s, up to the tape), so
// it can be drawn column by column as it arrives and only rescales at a doubling.
uint32_t tape_view_span(void)
{
    if (tp.recording && tp.rec_extend) {
        uint32_t s = 2 * TP_RATE;
        while (s < tp.len && s < tp.cap) s *= 2;
        return s < tp.cap ? s : tp.cap;
    }
    return tp.len ? tp.len : tp.cap;
}

// peak columns c0..c1 of a view `span` frames wide, from the audio up to `upto`
static void tp_peak_cols(int c0, int c1, uint32_t span, uint32_t upto)
{
    for (int c = c0 < 0 ? 0 : c0; c <= c1 && c < TP_PEAKS; c++) {
        uint32_t a = (uint32_t)((uint64_t)c * span / TP_PEAKS);
        uint32_t b = (uint32_t)((uint64_t)(c + 1) * span / TP_PEAKS);
        if (b > upto) b = upto;
        if (a >= b) { tp.peaks[c] = 0; continue; }
        uint32_t step = (b - a) / 64 + 1;
        int pk = 0;
        const bool st = tp_st();
        for (uint32_t s = a; s < b; s += step) {
            int v = tp_rd(s); if (v < 0) v = -v; if (v > pk) pk = v;
            if (st) { v = tp_rdc(1, s); if (v < 0) v = -v; if (v > pk) pk = v; }
        }
        pk >>= 7;
        tp.peaks[c] = (uint8_t)(pk > 255 ? 255 : pk);
        // A whole strip is ~38,000 scattered PSRAM reads. Done in one go (about
        // 45 ms for a stereo take) it held the memory bus and the audio task ran
        // three times slower for that long: 30 ms of output lost, the click at
        // the end of every fresh take (measured 2026-12-17). In short bursts
        // with a rest between, the output buffer covers it.
        if (c1 - c0 > 24 && ((c - c0) & 7) == 7) vTaskDelay(1);
    }
}

// The columns are spread over the VIEW (they used to be spread over the whole
// tape, so a 3 s take on a 30 s tape had 30 columns of detail stretched to 300).
void tape_rebuild_peaks(bool full)
{
    if (tp.tape.nblk == 0 || tp.cap == 0) return;
    uint32_t span = tape_view_span();
    if (tp.recording && tp.rec_extend && tp.peak_span && span > tp.peak_span && tp.peaks_done) {
        // A take being recorded zoomed out: squeeze the columns already drawn
        // instead of reading the whole take again. That re-read was tens of
        // thousands of PSRAM reads on the UI task while the audio task was
        // writing the same memory, and it glitched the recording (Arlo 12-16).
        float r = (float)span / (float)tp.peak_span;
        for (int c = 0; c < TP_PEAKS; c++) {
            int a0 = (int)((float)c * r), a1 = (int)((float)(c + 1) * r);
            uint8_t pk = 0;
            for (int k = a0; k <= a1 && k < TP_PEAKS; k++) if (tp.peaks[k] > pk) pk = tp.peaks[k];
            tp.peaks[c] = a0 < TP_PEAKS ? pk : 0;     // (reads run ahead of writes: a0 >= c)
        }
        tp.peak_span = span;
        full = false;
    }
    if (span != tp.peak_span) full = true;           // the view changed: every column moves
    uint32_t upto = tp.len;
    uint32_t from = full ? 0 : tp.peaks_done;
    if (full) memset(tp.peaks, 0, sizeof(tp.peaks));
    tp.peak_span = span;
    if (upto == 0 || span == 0) { tp.peaks_done = 0; return; }
    tp_peak_cols((int)((uint64_t)from * TP_PEAKS / span), (int)((uint64_t)(upto - 1) * TP_PEAKS / span), span, upto);
    tp.peaks_done = upto;
}

void tape_peaks_refresh(uint32_t a, uint32_t b)
{
    uint32_t span = tp.peak_span;
    if (tp.tape.nblk == 0 || span == 0 || b <= a) return;
    tp_peak_cols((int)((uint64_t)a * TP_PEAKS / span), (int)((uint64_t)(b - 1) * TP_PEAKS / span), span, tp.len);
}

// ---- lifecycle / preset ----------------------------------------------------------
fxrack_t tp_rk;                                // pointer-view over tp's FX instances

// CV matrix destinations (order = the TPM_* enum in tape_priv.h). The FX row
// labels are LIVE — refreshed from the rack whenever the CV page opens, so
// "FX1 A" reads as "Dly Mix" when a delay sits in FX1.
const char *tape_mtx_labels[TPM_N] = {
    [TPM_IN] = "Crop In", [TPM_OUT] = "Crop Out", [TPM_WIN] = "Scrub",
    [TPM_LVL] = "Level", [TPM_CUT] = "Cutoff",
    [TPM_FX1A] = "FX1 (off)", [TPM_FX1B] = "FX1 (off)",
    [TPM_FX2A] = "FX2 (off)", [TPM_FX2B] = "FX2 (off)", [TPM_RVMX] = "Rev Mix",
    [TPM_RES] = "Reso", [TPM_SPD] = "Speed", [TPM_LEN] = "Length", [TPM_PMODE] = "Play Mode" };
_Static_assert(TPM_N == 14, "a new CV destination needs a label and a default here");
// the panel knobs as ABSOLUTE matrix entries (CV5..8 = 4..7), since 2026-12-16:
// K5 tape speed, K6 window move (scrub), K7 loop length, K8 output filter
// cutoff. Scrub and Length sit on the middle pair (Arlo). Reso is a Setup value
// unless a jack is given to it. Drive stays Setup-only (Arlo 2026-07-25).
const int8_t tape_mtx_defaults[TPM_N] = {
    [TPM_IN] = -1, [TPM_OUT] = -1, [TPM_LVL] = -1,
    [TPM_FX1A] = -1, [TPM_FX1B] = -1, [TPM_FX2A] = -1, [TPM_FX2B] = -1, [TPM_RVMX] = -1, [TPM_RES] = -1, [TPM_PMODE] = -1,
    [TPM_SPD] = 4, [TPM_WIN] = 5, [TPM_LEN] = 6, [TPM_CUT] = 7 };          // K5, K6, K7, K8

void tape_mtx_refresh_labels(void)
{
    static const char *const off_lab[2][2] =
        { { "FX1 (off)", "FX1 (off)" }, { "FX2 (off)", "FX2 (off)" } };
    for (int s = 0; s < 2; s++)
        for (int w = 0; w < 2; w++) {
            const char *l = fxrack_cv_label(&tp_rk, s, w);
            tape_mtx_labels[TPM_FX1A + s * 2 + w] = l ? l : off_lab[s][w];
        }
}

static esp_err_t tape_start(void)
{
    memset(&tp, 0, sizeof(tp));
    s_feel_set = -1; s_fit.ready = false;
    // nothing of the last session is carried over a machine switch
    tape_rt_reset();
    memset(&s_dk_src, 0, sizeof(s_dk_src)); memset(&s_dk_out, 0, sizeof(s_dk_out));
    memset(&s_dk_src_r, 0, sizeof(s_dk_src_r)); memset(&s_dk_out_r, 0, sizeof(s_dk_out_r));
    s_dk_id = 0; s_dk_lastp = 0; s_dk_rack = false;
    s_xf_pos = 0.0; s_xf_n = 0; s_xf_arm = false;
    s_ovr_out = 0; s_ovr_stop = false;
    s_fhp = false; s_fdry = false; s_fc = 0.0f; s_fc_d = 0.0f;
    s_tl = 0.0f; s_tlq = -1; s_lbias = 0; s_wjump = false;
    tp.len_sel = 1;                            // 30 s default
    tp.tr_play = 8; tp.tr_rec = 9;            // TR1 play, TR2 record unless the preset says otherwise
    tp.level = 0.9f;
    tp.res01 = 0.1f;
    tp.dj_k = 0.5f; tp.ovr_keep = 1.0f;
    tp.loop_view = 1;                // the scope while a loop plays too (Arlo 12-23: "lets try green while looping but make it a setting")
    tp.scope_mode = 1;               // the standing trace (Arlo 12-22: "make that default")
    tp.monitor = true;
    tp.sync = true; tp.tape_bf = 0.0f; tp.speed = 1.0f; tp.play_cue = false; tp.rec_target_b = 0.0f;
    tp.mute_g = 1.0f;                          // monitor open (tp_mute_step ducks it during loads)
    tp.restore_pending = true;                 // reload the persisted take on first screen entry
    svf_reset(&tp.flt);
    fxfilter_init(&tp.filt);
    fxfilter_init(&tp.band);
    // Tape's rate effects default to tempo-SYNCED (the tape identity — dub delays
    // lock to the grid); the rack reads tp_rk.bpm per block. Musical-division
    // defaults match the old Tape (1/8 delay, 1/8 tremolo, 1/4 flanger).
    tp.dly.sync = tp.flg.sync = tp.trem.sync = true;
    tp.dly.div = 2; tp.trem.div = 2; tp.flg.div = 4;
    tp_rk = (fxrack_t){ .od = &tp.od, .flg = &tp.flg, .trem = &tp.trem, .dly = &tp.dly,
                        .filt = &tp.filt, .band = &tp.band, .rv = &tp.rv, .slot = tp.fx_slot, .no_filter = true };
    cvmtx_init(&tp.mtx, (const char *const *)tape_mtx_labels, TPM_N, tape_mtx_defaults);
    tp.mtx.nodirty = (1u << TPM_WIN) | (1u << TPM_SPD) | (1u << TPM_LEN);   // scrub, speed and length are performance-only, never autosaved
    tp.len_fr = 0; tp.mov_fr = 0; tp.spd_k = 0.5f; tp.spd_user = 1.0f;
    if (tp_tape_alloc(TP_LEN_SECS[tp.len_sel] * TP_RATE) < 0) {
        ESP_LOGE(TAG, "tape bank alloc failed");
        return ESP_ERR_NO_MEM;
    }
    tp.cap = tp.tape.cap;
    return ESP_OK;
}

static void tape_stop(void)
{
    worker_stop(&s_an, 4000);                          // the tempo finder, if one is running
    tp.playing = false; tp.recording = false;
    tp.autosave_req = false; tp.save_missed = false;
    if (recording_is_active()) recording_finish();     // finalize a card take in flight
    recording_cancel_prepared();                       // drop a parked (empty) writer
    while (tp.save_busy) vTaskDelay(pdMS_TO_TICKS(20));   // let any in-flight save finish
    if (tp.take_dirty && tp.len > 1) {                    // leaving Tape: persist the take first
        tape_spawn_save(tp.cropped ? tp.in_pt : 0, tp.cropped ? tp.out_pt : tp.len, tp.cropped, true);
        while (tp.save_busy) vTaskDelay(pdMS_TO_TICKS(20));
    }
    // remember what's in the buffer so we can reload it on return (empty = nothing)
    configSetStringSetting("tapelast", tp.len > 1 ? tp.restore_id : "");
    bank_free(&tp.tape);
    bank_free(&tp.tape_r);
    tp.cap = 0; tp.len = 0;
    reverb_free(&tp.rv);
    fxdelay_free(&tp.dly);
    flanger_free(&tp.flg);
}

static cJSON *tape_preset_save(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "lsel", tp.len_sel);
    cJSON_AddBoolToObject(o, "st", tp.stereo);
    cJSON_AddBoolToObject(o, "ovm", tp.ovr_mix);
    cJSON_AddNumberToObject(o, "scp", tp.scope_mode);
    cJSON_AddNumberToObject(o, "lpv", tp.loop_view);
    cJSON_AddNumberToObject(o, "ovk", tp.ovr_keep);
    cJSON_AddNumberToObject(o, "feel", tp.feel);
    cJSON_AddNumberToObject(o, "ptr", tp.tr_play);
    cJSON_AddNumberToObject(o, "rtr", tp.tr_rec);
    cJSON_AddNumberToObject(o, "djk", tp.dj_k);
    cJSON_AddNumberToObject(o, "res", tp.res01);
    cJSON_AddNumberToObject(o, "drv", tp.drive);
    fxrack_save(&tp_rk, o);                     // slots + every effect param (incl. sync/div)
    cvmtx_save(&tp.mtx, o);                     // CV matrix sources + amounts
    cJSON_AddNumberToObject(o, "lvl", tp.level);
    cJSON_AddNumberToObject(o, "rsrc", tp.rec_src);
    cJSON_AddNumberToObject(o, "rmode", tp.rec_mode);
    cJSON_AddNumberToObject(o, "rdest", tp.rec_dest);
    cJSON_AddBoolToObject(o, "sync", tp.sync);
    cJSON_AddBoolToObject(o, "mon", tp.monitor);
    cJSON_AddNumberToObject(o, "fxr2", tp.fx_route);  // FX route
    cJSON_AddBoolToObject(o, "osht", tp.play_oneshot);
    cJSON_AddBoolToObject(o, "prv", tp.play_rev);
    cJSON_AddNumberToObject(o, "ptm", tp.play_trig);
    cJSON_AddStringToObject(o, "lbid", tp.lb_id);
    cJSON_AddNumberToObject(o, "lbf", tp.lb_bf);
    cJSON_AddNumberToObject(o, "win", (double)(tp.out_pt - tp.in_pt) / (tp.tape_bf > 0 ? tp.tape_bf : 1.0f));   // read-only: window, in beats
    cJSON_AddNumberToObject(o, "lbt", tape_loop_beats());        // read-only: beats in the tape by its stamp
    cJSON_AddNumberToObject(o, "ssrc", tp.stamp_src);
    cJSON_AddNumberToObject(o, "tan", tp.an_state == TPA_RUN ? tp.an_progress : -tp.an_state);
    return o;
}

static void tape_preset_load(const cJSON *node)
{
    if (!node) return;
    cJSON *j;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "ovm")) && cJSON_IsBool(j)) tp.ovr_mix = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "scp")) && cJSON_IsNumber(j)) tp.scope_mode = j->valueint == 1 ? 1 : 0;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lpv")) && cJSON_IsNumber(j)) tp.loop_view = j->valueint == 1 ? 1 : 0;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "feel")) && cJSON_IsNumber(j)) tape_set_feel(j->valueint);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "ovk")) && cJSON_IsNumber(j)) tp.ovr_keep = tp_clampf((float)j->valuedouble, 0.5f, 1.0f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "st")) && cJSON_IsBool(j)) tape_set_stereo(cJSON_IsTrue(j));
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lsel")) && cJSON_IsNumber(j)) {
        int s = tp_clampi(j->valueint, 0, TP_LEN_OPTS - 1);
        if (s != tp.len_sel) tape_set_len_sel(s);
    }
    // "clk" / "mbpm" (pre-core-clock presets) are ignored: the clock is a
    // module-wide setting now and a preset must not silently repoint it
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "ptr"))  && cJSON_IsNumber(j)) tp.tr_play = (j->valueint == 9) ? 9 : 8;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "rtr"))  && cJSON_IsNumber(j)) tp.tr_rec  = (j->valueint == 8) ? 8 : 9;
    if (tp.tr_rec == tp.tr_play) tp.tr_rec = tp.tr_play == 8 ? 9 : 8;        // one gate cannot be both
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "djk"))  && cJSON_IsNumber(j)) tp.dj_k = tp_clampf((float)j->valuedouble, 0, 1);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "res"))  && cJSON_IsNumber(j)) tp.res01 = tp_clampf((float)j->valuedouble, 0, 1);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "drv"))  && cJSON_IsNumber(j)) tp.drive = tp_clampf((float)j->valuedouble, 0, 1);
    fxrack_load(&tp_rk, node);                  // slots + effect params; migrates legacy on/off bools + divisions
    cvmtx_load(&tp.mtx, node);                  // CV matrix (absent on old presets = all off)
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lvl"))  && cJSON_IsNumber(j)) tp.level = tp_clampf((float)j->valuedouble, 0, 1.2f);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "rsrc")) && cJSON_IsNumber(j)) tp.rec_src = j->valueint == TPS_TAPE ? TPS_TAPE : TPS_INPUT;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "rmode")) && cJSON_IsNumber(j)) tp.rec_mode = j->valueint == TPR_MOMENTARY ? TPR_MOMENTARY : TPR_PUNCH;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "rdest")) && cJSON_IsNumber(j)) tp.rec_dest = j->valueint == TPD_CARD ? TPD_CARD : TPD_TAPE;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "sync")) && cJSON_IsBool(j))   tp.sync = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "mon"))  && cJSON_IsBool(j))   tp.monitor = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "fxr2")) && cJSON_IsNumber(j))
        tp.fx_route = (j->valueint >= 0 && j->valueint < TPFX_N) ? j->valueint : TPFX_PRE;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "osht")) && cJSON_IsBool(j))   tp.play_oneshot = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "prv")) && cJSON_IsBool(j))    tp.play_rev = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "ptm")) && cJSON_IsNumber(j) && j->valueint >= 0 && j->valueint < TPT_N) tp.play_trig = (int8_t)j->valueint;
    // (once no longer forces TR1 to restart: Play Mode is its own row since 12-23; old one-shot states were saved with restart)
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lbid")) && cJSON_IsString(j)) strlcpy(tp.lb_id, j->valuestring, sizeof(tp.lb_id));
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lbf")) && cJSON_IsNumber(j)) tp.lb_bf = (j->valuedouble >= 2000.0 && j->valuedouble <= 2000000.0) ? (float)j->valuedouble : 0.0f;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "setbeats")) && cJSON_IsNumber(j)) tape_set_loop_beats(j->valueint);   // remote: the tape is n beats
}

extern const machine_ui_t tape_menu_ui;

static int tape_inputs(machine_input_t *o, int max)
{
    int n = 0;
    MI_ADD(mi_pick("Play/stop", "ptr", tp.tr_play, 8, MI_TR));
    MI_ADD(mi_pick("Record punch", "rtr", tp.tr_rec, 9, MI_TR));
    // K5..K8 are ABSOLUTE matrix entries (mxs/mxm), not fixed jobs
    return n;
}

const machine_t machine_tape = {
    .name = "Tape",
    .start = tape_start,
    .stop = tape_stop,
    .process = tape_process,
    .preset_save = tape_preset_save,
    .preset_load = tape_preset_load,
    .inputs = tape_inputs,
    .ui = &tape_menu_ui,
    .feeds_recorder = true,   // card takes are pushed post-FX from tape_card_process
};
