// Multi-mode reverb — Dattorro-style plate tank (Effect Design Part 1
// topology, delays rescaled 29.761 kHz -> 44.1 kHz), modes as parameter sets,
// shimmer via an octave-up dual-head shifter in the tank feed.
//
// Numbers stay float end to end; every delay line is carved out of one PSRAM
// slab. Per sample: ~26 line accesses + ~60 flops — measured live via
// rv->cost_us (EMA, us per 64-frame block; 1450 us = 100% of the audio tick).
// No tank modulation in v1 — add the classic ±8-sample excursion later if the
// tail reads metallic on hardware.
#include "hot_attr.h"
#include <string.h>
#include <math.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "reverb.h"
#include "fxchain.h"

// Declared here rather than by including audio.h: components/audio already
// REQUIRES util, so util cannot require audio back without a cycle. Safe to
// resolve at link time — audio is CORE and present in every image, including the
// machine-less proof build. See audio.h for what these two numbers mean.
void audio_rv_report(int wet_pk_pct, bool nan_flush);
void audio_rv_cost(int us);
void audio_rv_step(int step_pk, int count);
bool audio_fx_meters_armed(void);

static const char *TAG = "REVERB";

// base line capacities (samples @44.1k; Dattorro x1.4818, rounded)
// THE TANK RUNS AT HALF THE SAMPLE RATE (22.05 kHz, 2026-12-10): every length
// below is the 44.1k figure halved, so the times are the same. It halves both
// the arithmetic and the PSRAM traffic; the wet signal tops out near 10 kHz,
// which the damping in every mode but Plate had already taken.
#define L_PRE    (1102 / 2)     // 25 ms predelay
#define L_API0   (210 / 2)
#define L_API1   (159 / 2)
#define L_API2   (562 / 2)
#define L_API3   (410 / 2)
#define L_APA1   (996 / 2)
#define L_DA1    (6598 / 2)
#define L_APA2   (2667 / 2)
#define L_DA2    (5512 / 2)
#define L_APB1   (1345 / 2)
#define L_DB1    (6249 / 2)
#define L_APB2   (3936 / 2)
#define L_DB2    (4687 / 2)
#define L_SHIM   (4096 / 2)     // ~93 ms shifter window
#define RV_SLAB  (L_PRE+L_API0+L_API1+L_API2+L_API3+L_APA1+L_DA1+L_APA2+L_DA2+ \
                  L_APB1+L_DB1+L_APB2+L_DB2+L_SHIM)

// output tap offsets (into the live, size-scaled lines; scaled on mode set)
static const int TAP_BASE[14] = {
    // left: +d_b1[394], +d_b1[4407], -ap_b2[2835], +d_b2[2958],
    //       -d_a1[2949], -ap_a2[277], -d_a2[1580]
    394, 4407, 2835, 2958, 2949, 277, 1580,
    // right: +d_a1[523], +d_a1[5375], -ap_a2[1820], +d_a2[3961],
    //        -d_b1[3128], -ap_b2[496], -d_b2[179]
    523, 5375, 1820, 3961, 3128, 496, 179,
};

static inline float line_read(const rv_line_t *l, int back)
{
    int i = l->w - back;
    if (i < 0) i += l->len;
    return (float)l->buf[i] * 2.0f;
}
// stored at half scale (the tank swings past the int16 range of its input) and
// SATURATED, which also means a runaway or a NaN cannot live in a line
static inline void line_push(rv_line_t *l, float v)
{
    v *= 0.5f;
    l->buf[l->w] = (int16_t)(v > 32767.0f ? 32767.0f : v > -32767.0f ? v : -32767.0f);
    if (++l->w >= l->len) l->w = 0;
}
static int16_t *carve(int16_t **p, rv_line_t *l, int cap)
{
    l->buf = *p;
    l->cap = cap;
    l->len = cap;
    l->w = 0;
    *p += cap;
    return l->buf;
}

esp_err_t reverb_init(reverb_t *rv)
{
    memset(rv, 0, sizeof(*rv));
    rv->slab = heap_caps_calloc(RV_SLAB, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!rv->slab) {
        ESP_LOGE(TAG, "PSRAM slab alloc failed (%u KB)",
                 (unsigned)(RV_SLAB * sizeof(int16_t) / 1024));
        return ESP_ERR_NO_MEM;
    }
    int16_t *p = rv->slab;
    carve(&p, &rv->pre, L_PRE);
    carve(&p, &rv->ap_in[0], L_API0);
    carve(&p, &rv->ap_in[1], L_API1);
    carve(&p, &rv->ap_in[2], L_API2);
    carve(&p, &rv->ap_in[3], L_API3);
    carve(&p, &rv->ap_a1, L_APA1);
    carve(&p, &rv->d_a1,  L_DA1);
    carve(&p, &rv->ap_a2, L_APA2);
    carve(&p, &rv->d_a2,  L_DA2);
    carve(&p, &rv->ap_b1, L_APB1);
    carve(&p, &rv->d_b1,  L_DB1);
    carve(&p, &rv->ap_b2, L_APB2);
    carve(&p, &rv->d_b2,  L_DB2);
    carve(&p, &rv->shim,  L_SHIM);
    rv->mode = RV_OFF;
    rv->wet = 0.35f;
    rv->wet_z = 0.35f;
    rv->yl_z = rv->yr_z = 0.0f;
    rv->fade_g = 1.0f; rv->fade_tgt = 1.0f;   // open; set_mode drives the ramp
    rv->clear_off = -1;                       // not flushing
    ESP_LOGI(TAG, "slab %u KB PSRAM", (unsigned)(RV_SLAB * sizeof(int16_t) / 1024));
    return ESP_OK;
}

void reverb_free(reverb_t *rv)
{
    if (rv->slab) heap_caps_free(rv->slab);
    rv->slab = NULL;
    rv->mode = RV_OFF;
}

// live tap offsets, rebuilt when size scales the tank
static int s_tap[14];

static void tank_resize(reverb_t *rv, float size)
{
    if (size < 0.35f) size = 0.35f;
    if (size > 1.0f) size = 1.0f;
    rv_line_t *tank[8] = { &rv->ap_a1, &rv->d_a1, &rv->ap_a2, &rv->d_a2,
                           &rv->ap_b1, &rv->d_b1, &rv->ap_b2, &rv->d_b2 };
    for (int i = 0; i < 8; i++) {
        int nl = (int)((float)tank[i]->cap * size);
        if (nl < 4) nl = 4;
        tank[i]->len = nl;
        tank[i]->w = 0;
        // NO memset here: these 8 lines are 124 KB and this ran as one unchunked
        // burst, which is most of what overran the audio block (MEASURED: 2282 us
        // against a 1450 us budget at the moment of the switch). rv_clear_slab
        // covers this same memory in bounded chunks and is now the ONLY place
        // the tank is zeroed.
    }
    for (int i = 0; i < 14; i++) {
        s_tap[i] = (int)((float)TAP_BASE[i] * size * 0.5f);
        if (s_tap[i] < 20) s_tap[i] = 20;       // taps are fetched a block ahead (16 tank samples)
    }
    rv->damp_a = rv->damp_b = 0;
    rv->y_l = rv->y_r = rv->xz1 = rv->xz2 = 0;
    rv->in_lp = 0;
    rv->shim_lp = 0;
    rv->shim_dc = 0;
}

// Shimmer feedback stability. The octave-up shifter doubles frequency every
// pass, so without loss the tail BLOOMS upward until it pins at full-scale on
// silence (measured: RMS climbs to clip and stays there). Two brakes:
//   SHIM_FB_LP  — one-pole LP on the return: once energy climbs past this
//                 cutoff it's removed, killing the upward runaway.
//   the mode's shim_gain is the loop gain for the low/mid band the LP can't
//   catch; it must keep the whole loop < 1 so a silent tail DECAYS.
#define SHIM_FB_LP  0.5775f   // 0.35 a sample at 44.1k, restated for the half-rate tank
// ceiling on the shimmer feedback injection (half full scale) — see tank_step
#define SHIM_CEIL   16000.0f

// The heavy part: swap the parameter set, resize and clear the tank. Callable
// from AUDIO context (the NaN guard does) because it never sleeps — the fade
// lives in reverb_set_mode() around it.
// Clearing the tank is ~170 KB of PSRAM writes. As ONE memset that saturates the
// PSRAM bus for 10-15 ms, which starves the audio task's own PSRAM reads (on
// Tape, the tape banks themselves) and clicks no matter what the reverb signal
// is doing — a fade cannot mask it because it is not a signal discontinuity.
// Chunked + yielding when we're in UI context. The NaN guard used to take the
// straight path here because it runs in the audio task with nothing to yield to
// — which made every firing a guaranteed dropout, since 10-15 ms of held bus is
// longer than the WHOLE I2S DMA buffer (8.7 ms). It now hands the work to the
// incremental flush (rv_flush_tick) instead and never calls this.
static void rv_clear_slab(reverb_t *rv, bool may_yield)
{
    rv->clear_off = -1;          // a full clear supersedes any in-flight flush
    const size_t total = (size_t)RV_SLAB * sizeof(int16_t);
    if (!may_yield) { memset(rv->slab, 0, total); return; }
    // 8 KB per chunk ~= 0.5 ms of PSRAM writes, comfortably inside one 1.45 ms
    // audio block. 32 KB was 2.1 ms — a single chunk blew the deadline by itself.
    const size_t CH = 8192;
    for (size_t off = 0; off < total; off += CH) {
        size_t n = (total - off < CH) ? (total - off) : CH;
        memset((uint8_t *)rv->slab + off, 0, n);
        vTaskDelay(1);                      // let the audio task have the bus back
    }
}

static void reverb_apply_mode(reverb_t *rv, int mode, bool may_yield)
{
    if (!rv->slab) { rv->mode = RV_OFF; return; }
    // mute the tank FIRST (the kernel gates on rv->mode) so the audio task
    // outputs dry while we reconfigure — otherwise a torn param read + the
    // residual tail meeting the new decay/shim gain cracks like an explosion
    // on switch-in.
    rv->mode = RV_OFF;
    float size = 1.0f;
    switch (mode) {
        case RV_ROOM:
            size = 0.45f; rv->decay = 0.42f; rv->damp = 0.55f;
            rv->in_bw = 0.55f; rv->shim_gain = 0.0f;
            break;
        case RV_HALL:
            size = 1.0f;  rv->decay = 0.62f; rv->damp = 0.35f;
            rv->in_bw = 0.65f; rv->shim_gain = 0.0f;
            break;
        case RV_PLATE:
            size = 0.75f; rv->decay = 0.55f; rv->damp = 0.10f;
            rv->in_bw = 0.90f; rv->shim_gain = 0.0f;
            break;
        case RV_SHIMMER:
            size = 1.0f;  rv->decay = 0.63f; rv->damp = 0.25f;
            rv->in_bw = 0.70f; rv->shim_gain = 0.38f;
            break;
        default:
            mode = RV_OFF;
            break;
    }
    if (mode != RV_OFF) {
        tank_resize(rv, size);
        // clear EVERY line (pre + diffusers + tank + shim window) so the switch
        // starts from true silence — no residual energy to detonate under the
        // new mode's gain. Chunked (see rv_clear_slab); lengths/states were just
        // reset by tank_resize.
        rv_clear_slab(rv, may_yield);
    }
    rv->shim_pos = 0;
    rv->mode = mode;                 // set LAST: the kernel gates on it
}

// FADED mode change (Arlo 2026-07-25: "a beep or a click when changing
// reverbs"). Clearing the tank cut a ringing tail to zero in ONE sample, and a
// step that size is a click; the new mode then came in at full return level.
// So: ask the audio task to ramp the return down, WAIT for it (UI context — a
// few ticks here is imperceptible), reconfigure into the silence, then ramp
// back up. The wait is bounded: if the kernel isn't running (stopped machine,
// mode already OFF) fade_g never moves and we just proceed.
void reverb_set_mode(reverb_t *rv, int mode)
{
    if (!rv->slab) { rv->mode = RV_OFF; return; }
    if (rv->mode != RV_OFF) {
        rv->fade_tgt = 0.0f;
        for (int i = 0; i < 6 && rv->fade_g > 0.01f; i++) vTaskDelay(pdMS_TO_TICKS(10));
    }
    reverb_apply_mode(rv, mode, true);
    rv->fade_g  = 0.0f;              // new tank starts silent...
    rv->fade_tgt = 1.0f;             // ...and fades in over RV_FADE_MS
}

void reverb_set_mix(reverb_t *rv, float wet)
{
    if (wet < 0) wet = 0;
    if (wet > 1) wet = 1;
    rv->wet = wet;
}

// octave-up dual-head granular over the shifter window: heads advance at 2x,
// half a window apart, triangle-crossfaded — integer reads, no interpolation
static inline float shim_step(reverb_t *rv, float x)
{
    line_push(&rv->shim, x);
    float pos = rv->shim_pos + 2.0f;
    if (pos >= (float)L_SHIM) pos -= (float)L_SHIM;
    rv->shim_pos = pos;
    int n = L_SHIM, h = n / 2;
    int p0 = (int)pos;
    int back0 = rv->shim.w - 1 - p0; if (back0 < 0) back0 += n;
    int back1 = back0 - h; if (back1 < 0) back1 += n;
    // Crossfade window on head 0's phase; head 1 gets the complement.
    // SMOOTHSTEPPED (2026-07-26): the bare triangle is continuous but its
    // DERIVATIVE jumps at the apex and at the wrap, and a kink in an amplitude
    // envelope splatters spectrally — at this grain rate (~21.5 Hz) that is
    // heard as periodic clicks. Alone, the tank's diffusion hides it; behind a
    // FLANGER the two heads read material 46 ms apart at different comb phase,
    // the mismatch at each boundary is far bigger, and it turns into the "clicky
    // scratchyness" Arlo heard on flanger+shimmer. smoothstep has zero slope at
    // both ends, so the boundaries stop being corners. Still complementary
    // (w0 + w1 == 1) and trig-free — this runs per sample in the audio task.
    float ph = pos / (float)n;               // 0..1
    float tri = 2.0f * (ph < 0.5f ? ph : 1.0f - ph);
    float w0 = tri * tri * (3.0f - 2.0f * tri);
    return line_read(&rv->shim, back0) * w0 +
           line_read(&rv->shim, back1) * (1.0f - w0);
}

// On-device wet-step detector. The 07-30 soak's unexplained pops are SINGLE-
// CHANNEL steps in the wet path (one output tap set jumps, the other channel
// barely moves) that appear only in a state the module enters rarely — so this
// runs UNCONDITIONALLY, unlike the stage meters. Two fabsf+compares per sample
// against ~40 PSRAM line reads is noise; rv.us will say so if not.
//   step peak  reported every block, peak-held/cleared on read (baseline is
//              whatever the material does; the bad state should stand out)
//   step count cumulative over an unambiguous bar (~18% FS), never cleared —
//              the nan-counter idiom: it must catch a step nobody was watching
#define RV_STEP_CT_THR 6000.0f
static inline void rv_step_watch(reverb_t *rv, float yl, float yr,
                                 float *spk, int *sct)
{
    float dl = fabsf(yl - rv->yl_z), dr = fabsf(yr - rv->yr_z);
    float dm = dl > dr ? dl : dr;
    if (dm > *spk) *spk = dm;
    if (dm > RV_STEP_CT_THR) (*sct)++;
    rv->yl_z = yl; rv->yr_z = yr;
}

// return-level fade, stepped once per frame. ~20 ms end to end: long enough to
// kill the click, short enough that a mode change still feels instant.
#define RV_FADE_STEP (1.0f / 882.0f)
static inline float rv_fade_step(reverb_t *rv)
{
    if (rv->fade_g != rv->fade_tgt) {
        rv->fade_g += (rv->fade_tgt > rv->fade_g) ? RV_FADE_STEP : -RV_FADE_STEP;
        if (rv->fade_g > 1.0f) rv->fade_g = 1.0f;
        if (rv->fade_g < 0.0f) rv->fade_g = 0.0f;
        if (fabsf(rv->fade_g - rv->fade_tgt) < RV_FADE_STEP) rv->fade_g = rv->fade_tgt;
    }
    return rv->fade_g;
}

// ---- the tank, a BLOCK at a time (2026-12-10) --------------------------------
// Measured on the unit: of ~450 us a block, ~225 was arithmetic done through
// thirteen line structs with a wrap test on every access, and the rest PSRAM
// access interleaved across ~27 places in the slab. Every delay here is longer
// than a block, so everything a block will READ was written before it began:
// fetch each line's block of oldest samples (and each output tap's) into
// internal scratch in one run, compute against plain arrays, and write each
// line's new samples back in one run. Sample for sample the same result.
#define RV_BLK 32
enum { LN_PRE = 0, LN_API0, LN_API1, LN_API2, LN_API3, LN_APA1, LN_DA1, LN_APA2, LN_DA2,
       LN_APB1, LN_DB1, LN_APB2, LN_DB2, LN_N };
static int16_t s_rd[LN_N][RV_BLK], s_wr[LN_N][RV_BLK], s_tp[14][RV_BLK];

static inline rv_line_t *rv_ln(reverb_t *rv, int k)
{
    switch (k) {
        case LN_PRE: return &rv->pre;
        case LN_API0: case LN_API1: case LN_API2: case LN_API3: return &rv->ap_in[k - LN_API0];
        case LN_APA1: return &rv->ap_a1; case LN_DA1: return &rv->d_a1;
        case LN_APA2: return &rv->ap_a2; case LN_DA2: return &rv->d_a2;
        case LN_APB1: return &rv->ap_b1; case LN_DB1: return &rv->d_b1;
        case LN_APB2: return &rv->ap_b2; default: return &rv->d_b2;
    }
}
// n samples from index i (any sign) of a ring, into / out of scratch
static inline void ring_get(const rv_line_t *l, int i, int16_t *dst, int n)
{
    i %= l->len; if (i < 0) i += l->len;
    int a = l->len - i; if (a > n) a = n;
    memcpy(dst, l->buf + i, (size_t)a * sizeof(int16_t));
    if (a < n) memcpy(dst + a, l->buf, (size_t)(n - a) * sizeof(int16_t));
}
static inline void ring_put(rv_line_t *l, const int16_t *src, int n)
{
    int i = l->w, a = l->len - i; if (a > n) a = n;
    memcpy(l->buf + i, src, (size_t)a * sizeof(int16_t));
    if (a < n) memcpy(l->buf, src + a, (size_t)(n - a) * sizeof(int16_t));
    l->w = (i + n) % l->len;
}
// which line each output tap reads (the order of TAP_BASE / s_tap)
static const uint8_t k_tap_ln[14] = { LN_DB1, LN_DB1, LN_APB2, LN_DB2, LN_DA1, LN_APA2, LN_DA2,
                                      LN_DA1, LN_DA1, LN_APA2, LN_DA2, LN_DB1, LN_APB2, LN_DB2 };

static void tank_begin(reverb_t *rv, int frames)
{
    for (int k = 0; k < LN_N; k++) {
        const rv_line_t *l = rv_ln(rv, k);
        // the allpasses and the two tails read the oldest sample BEFORE their push
        // (index w+1); the predelay and d_a1/d_b1 push first (index w+2)
        int first = (k == LN_PRE || k == LN_DA1 || k == LN_DB1) ? 2 : 1;
        ring_get(l, l->w + first, s_rd[k], frames);
    }
    for (int t = 0; t < 14; t++) {
        const rv_line_t *l = rv_ln(rv, k_tap_ln[t]);
        ring_get(l, l->w + 1 - s_tap[t], s_tp[t], frames);      // read after the frame's push
    }
}
static void tank_end(reverb_t *rv, int frames)
{
    for (int k = 0; k < LN_N; k++) ring_put(rv_ln(rv, k), s_wr[k], frames);
}

static inline int16_t rv_q(float v)             // as line_push stores
{
    v *= 0.5f;
    return (int16_t)(v > 32767.0f ? 32767.0f : v > -32767.0f ? v : -32767.0f);
}
#define RV_D(k) ((float)s_rd[k][f] * 2.0f)
#define RV_T(t) ((float)s_tp[t][f] * 2.0f)
static inline float ap_blk(int k, int f, float x, float g)
{
    float y = RV_D(k) - g * x;
    s_wr[k][f] = rv_q(x + g * y);
    return y;
}

// one tank sample (frame f of the block tank_begin fetched): feed x in, get the
// stereo taps out. Shared by the insert and send paths.
static inline void tank_step(reverb_t *rv, int f, float x, float decay, float damp,
                             float bw, float sg, float *yl, float *yr)
{
    // shimmer: blend the octave-up of what the tank just produced, low-passed
    // and gain-limited so the feedback loop stays < 1 (else it blooms to
    // full-scale on silence — see SHIM_FB_LP), and DC-BLOCKED so a tiny offset
    // can't circulate the loop and slowly rail the tank to silence over minutes.
    if (sg > 0) {
        float sh = shim_step(rv, rv->damp_a + rv->damp_b);
        rv->shim_lp += SHIM_FB_LP * (sh - rv->shim_lp);        // LP: tame the upward climb
        rv->shim_dc += 0.0014f * (rv->shim_lp - rv->shim_dc);  // track the slow DC
        // BOUND THE INJECTION: a resonant source (a flanger's comb peaks) raises
        // the loop gain at those frequencies and the octave-up loop blooms
        // (Arlo 2026-07-26). Exactly linear below the knee.
        float si = rv->shim_lp - rv->shim_dc;
        float sa = fabsf(si);
        if (sa > SHIM_CEIL) {
            float over = sa - SHIM_CEIL;
            si = (si < 0 ? -1.0f : 1.0f) * (SHIM_CEIL + over / (1.0f + over / SHIM_CEIL));
        }
        x += sg * si;                                          // inject DC-free
    }

    s_wr[LN_PRE][f] = rv_q(x);
    x = RV_D(LN_PRE);
    rv->in_lp += bw * (x - rv->in_lp);           // input bandwidth
    x = rv->in_lp;
    x = ap_blk(LN_API0, f, x, 0.75f);
    x = ap_blk(LN_API1, f, x, 0.75f);
    x = ap_blk(LN_API2, f, x, 0.625f);
    x = ap_blk(LN_API3, f, x, 0.625f);

    // figure-8 tank: each branch takes the input + the OTHER branch's tail
    float tail_b = RV_D(LN_DA2) * decay;
    float tail_a = RV_D(LN_DB2) * decay;

    float a = ap_blk(LN_APA1, f, x + tail_a, 0.70f);
    s_wr[LN_DA1][f] = rv_q(a);
    float ad = RV_D(LN_DA1);
    rv->damp_a += (1.0f - damp) * (ad - rv->damp_a);   // damping LPF
    a = ap_blk(LN_APA2, f, rv->damp_a * decay, 0.50f);
    s_wr[LN_DA2][f] = rv_q(a);

    float b = ap_blk(LN_APB1, f, x + tail_b, 0.70f);
    s_wr[LN_DB1][f] = rv_q(b);
    float bd = RV_D(LN_DB1);
    rv->damp_b += (1.0f - damp) * (bd - rv->damp_b);
    b = ap_blk(LN_APB2, f, rv->damp_b * decay, 0.50f);
    s_wr[LN_DB2][f] = rv_q(b);

    // output taps (Dattorro accumulator table, size-scaled offsets)
    *yl = 0.6f * (RV_T(0) + RV_T(1) - RV_T(2) + RV_T(3) - RV_T(4) - RV_T(5) - RV_T(6));
    *yr = 0.6f * (RV_T(7) + RV_T(8) - RV_T(9) + RV_T(10) - RV_T(11) - RV_T(12) - RV_T(13));
}

// One OUTPUT frame. The tank is fed every second frame through a 1-2-1 low-pass
// (a null at the old Nyquist, so the fold-back is mild) and its output is
// linearly interpolated back up; tank_begin/tank_end bracket frames/2 samples.
static inline void rv_tick(reverb_t *rv, int f, float x, float decay, float damp,
                           float bw, float sg, float *yl, float *yr)
{
    if (f & 1) {
        float pl = rv->y_l, pr = rv->y_r;
        tank_step(rv, f >> 1, 0.25f * rv->xz2 + 0.5f * rv->xz1 + 0.25f * x, decay, damp, bw, sg, &rv->y_l, &rv->y_r);
        *yl = 0.5f * (pl + rv->y_l);
        *yr = 0.5f * (pr + rv->y_r);
    } else {
        *yl = rv->y_l; *yr = rv->y_r;
    }
    rv->xz2 = rv->xz1; rv->xz1 = x;
}

// NaN guard (svf lesson: a NaN in a recursive network is permanent silence
// that looks like a hardware fault) — flush the tank if poisoned.
// COUNTED (audio_rv_report): the flush is an unchunked ~170 KB PSRAM memset in
// the AUDIO task, i.e. the very stall the chunked UI-context clear exists to
// avoid, so a firing here is audible. Chasing "a burst of noise 1-2 s into the
// first play after changing reverb type" (Arlo 2026-07-26) needs to know whether
// this ever fires, and guessing at that family has been wrong before.
static inline void tank_nan_guard(reverb_t *rv)
{
    if (!(rv->damp_a == rv->damp_a) || !(rv->damp_b == rv->damp_b)) {
        audio_rv_report(0, true);
        // Kill the recursive STATES immediately — cheap, and stops the poison
        // being written back into the lines on the next sample. The LINES
        // themselves hold NaN too, but zeroing 150 KB here is exactly the
        // 10-15 ms bus stall documented above, so it is handed to the
        // incremental flush instead and the reverb passes dry until it finishes
        // (~19 blocks, about 28 ms of no reverb — a gap, not a click).
        rv->in_lp = rv->damp_a = rv->damp_b = 0.0f;
        rv->shim_lp = rv->shim_dc = rv->shim_pos = 0.0f;
        rv->clear_off = 0;
    }
}

// One bounded chunk of the flush. 4 KB is ~0.25 ms of PSRAM writes, comfortably
// inside a 1.45 ms audio block (the UI-context clear uses 8 KB with a yield
// between; there is nothing to yield to here). Returns true while flushing, in
// which case the caller must leave the signal DRY — the lines are still poisoned.
static inline bool rv_flush_tick(reverb_t *rv)
{
    if (rv->clear_off < 0) return false;
    const size_t total = (size_t)RV_SLAB * sizeof(int16_t);
    size_t off = (size_t)rv->clear_off;
    if (off >= total) {
        // done: restart the tank from a known-good zero state
        for (int i = 0; i < 4; i++) rv->ap_in[i].w = 0;
        rv->pre.w = rv->ap_a1.w = rv->d_a1.w = rv->ap_a2.w = rv->d_a2.w = 0;
        rv->ap_b1.w = rv->d_b1.w = rv->ap_b2.w = rv->d_b2.w = rv->shim.w = 0;
        rv->clear_off = -1;
        return false;
    }
    size_t n = (total - off < 4096) ? (total - off) : 4096;
    memset((uint8_t *)rv->slab + off, 0, n);
    rv->clear_off = (int)(off + n);
    return true;
}

// the wet target the slew follows: the user's mix plus the rack's CV offset
static inline float rv_wet_eff(const reverb_t *rv)
{
    float w = rv->wet + rv->cv_wet;
    return w < 0 ? 0 : w > 1 ? 1 : w;
}

void reverb_send_i32(reverb_t *rv, int32_t *dry, const int16_t *send, int frames)
{
    if (!rv->slab) { rv->cost_us = 0; return; }
    // as reverb_block_f: dry is untouched while the tank is being flushed
    if (rv_flush_tick(rv)) { rv->cost_us = 0; return; }
    if (rv->mode == RV_OFF) { rv->cost_us = 0; return; }
    int64_t t0 = esp_timer_get_time();
    // one-pole coefficients are per 44.1k sample: two steps of (1-k) in one
    const float decay = rv->decay, damp = rv->damp * rv->damp, bw = 1.0f - (1.0f - rv->in_bw) * (1.0f - rv->in_bw);
    const float sg = rv->shim_gain;
    // RETURN level (wet doubles as return gain on the send bus) — slewed and
    // ramped across the block for the same reason as gd/gw in reverb_block_f
    const float r0 = rv->wet_z;
    rv->wet_z += 0.15f * (rv_wet_eff(rv) - rv->wet_z);
    float ret = r0;
    const float reti = (rv->wet_z - r0) / (float)frames;
    const bool meter = audio_fx_meters_armed();   // per-sample cost: opt in only
    float wpk = 0.0f;                   // WET-only peak, see audio.h
    float spk = 0.0f; int sct = 0;      // wet-step detector, always on
    if (frames > RV_BLK) frames = RV_BLK;
    frames &= ~1;
    tank_begin(rv, frames / 2);
    for (int f = 0; f < frames; f++) {
        float sl = (float)send[f * 2], sr = (float)send[f * 2 + 1];
        float x = 0.5f * (sl + sr) * 0.6f;
        float yl, yr;
        rv_tick(rv, f, x, decay, damp, bw, sg, &yl, &yr);
        rv_step_watch(rv, yl, yr, &spk, &sct);
        if (meter) {
            float al = fabsf(yl), ar = fabsf(yr);
            if (al > wpk) wpk = al;
            if (ar > wpk) wpk = ar;
        }
        float fg = rv_fade_step(rv);
        float ol = (float)(dry[f * 2] >> 16)     + ret * fg * yl;
        float or_ = (float)(dry[f * 2 + 1] >> 16) + ret * fg * yr;
        if (ol > 32767.0f) ol = 32767.0f;
        if (ol < -32768.0f) ol = -32768.0f;
        if (or_ > 32767.0f) or_ = 32767.0f;
        if (or_ < -32768.0f) or_ = -32768.0f;
        dry[f * 2]     = ((int32_t)ol) << 16;
        dry[f * 2 + 1] = ((int32_t)or_) << 16;
        ret += reti;
    }
    tank_end(rv, frames / 2);
    if (meter) audio_rv_report((int)(wpk * 100.0f / 32767.0f), false);
    audio_rv_step((int)spk, sct);
    tank_nan_guard(rv);
    int us = (int)(esp_timer_get_time() - t0);
    rv->cost_us += (us - rv->cost_us) >> 3;
    audio_rv_cost(rv->cost_us);
}

MACHINE_HOT void reverb_block_f(reverb_t *rv, float *buf, int frames)
{
    if (!rv->slab) { rv->cost_us = 0; return; }
    // flushing after a NaN: pass DRY (buf is already the dry signal) and chip
    // away at the tank a chunk at a time, rather than stalling the bus at once
    if (rv_flush_tick(rv)) { rv->cost_us = 0; return; }
    if (rv->mode == RV_OFF) { rv->cost_us = 0; return; }
    int64_t t0 = esp_timer_get_time();
    const float decay = rv->decay;
    // one-pole coefficients are per 44.1k sample: two steps of (1-k) in one
    const float damp = rv->damp * rv->damp;
    const float bw = 1.0f - (1.0f - rv->in_bw) * (1.0f - rv->in_bw);
    // equal-power dry/wet, SLEWED: wet is a target the UI/CV matrix rewrites
    // at will; applying it raw steps the ratio once per block (audible as a
    // click train when the matrix sweeps the mix). One-pole toward the target
    // (~8 ms), then gd/gw computed at both block ends and interpolated per
    // sample — the flanger LFO idiom, so the trig cost stays 4 calls/block.
    const float w0 = rv->wet_z;
    rv->wet_z += 0.15f * (rv_wet_eff(rv) - rv->wet_z);
    const float w1 = rv->wet_z;
    float gd = cosf(w0 * (float)M_PI_2);
    float gw = sinf(w0 * (float)M_PI_2);
    const float gdi = (cosf(w1 * (float)M_PI_2) - gd) / (float)frames;
    const float gwi = (sinf(w1 * (float)M_PI_2) - gw) / (float)frames;
    const float sg = rv->shim_gain;
    const bool meter = audio_fx_meters_armed();      // per-sample cost: opt in only
    float wpk = 0.0f;                                // WET-only peak, see audio.h
    float spk = 0.0f; int sct = 0;                   // wet-step detector, always on

    if (frames > RV_BLK) frames = RV_BLK;
    frames &= ~1;
    tank_begin(rv, frames / 2);
    for (int f = 0; f < frames; f++) {
        float dl = buf[f * 2];
        float dr = buf[f * 2 + 1];
        float x = 0.5f * (dl + dr) * 0.6f;           // mono tank feed, headroom

        float yl, yr;
        rv_tick(rv, f, x, decay, damp, bw, sg, &yl, &yr);
        rv_step_watch(rv, yl, yr, &spk, &sct);
        if (meter) {
            float al = fabsf(yl), ar = fabsf(yr);
            if (al > wpk) wpk = al;
            if (ar > wpk) wpk = ar;
        }

        // crossfade the whole wet/dry mix toward PURE DRY while fading, so a
        // mode change never dips the dry signal — only the reverb leaves
        float fg = rv_fade_step(rv);
        buf[f * 2]     = dl + fg * (gd * dl + gw * yl - dl);   // no clamp (chain soft-limits)
        buf[f * 2 + 1] = dr + fg * (gd * dr + gw * yr - dr);
        gd += gdi;
        gw += gwi;
    }

    tank_end(rv, frames / 2);
    if (meter) audio_rv_report((int)(wpk * 100.0f / 32767.0f), false);
    audio_rv_step((int)spk, sct);
    tank_nan_guard(rv);
    int us = (int)(esp_timer_get_time() - t0);
    rv->cost_us += (us - rv->cost_us) >> 3;
    audio_rv_cost(rv->cost_us);          // EMA, ~8-block settle
}

// int32<<16 wrapper (single-FX callers, e.g. Slicer): unpack -> worker -> clamp.
void reverb_block_i32(reverb_t *rv, int32_t *out, int frames)
{
    float buf[FX_SCRATCH_N];
    if (frames * 2 > FX_SCRATCH_N) frames = FX_SCRATCH_N / 2;
    fx_unpack_i32(out, buf, frames * 2);
    reverb_block_f(rv, buf, frames);
    for (int i = 0; i < frames * 2; i++) {
        int32_t s = (int32_t)buf[i];
        if (s > 32767) s = 32767; else if (s < -32768) s = -32768;
        out[i] = s << 16;
    }
}
