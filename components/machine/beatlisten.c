// beatlisten — audio-derived clock service. Streaming port of the deck's
// offline analysis (deck_analysis.c): onset envelope in 256-frame hops
// (~172 Hz) -> half-wave-rectified 3-band log flux -> autocorrelation over
// the 60..190 BPM lag range with harmonic disambiguation and peak-salience
// confidence -> beat phase by folding the flux into one period (64 bins,
// parabolic interp). The audio task does only the cheap part (two SVFs, band
// sums, grid advance, level synthesis); the model runs at prio 4, unpinned,
// one ACF pass per 500 ms over a PSRAM ring.
//
// Steadiness state machine: SILENT -> LISTEN -> LOCKED <-> FREEWHEEL.
// While LOCKED the octave CANNOT change (candidates fold to the current
// tempo), the period slews <=0.5 BPM per pass (1 BPM/s) and the anchor moves
// <=2% of a beat per pass; a retrack (>=4% off at conf>0.45 for 10 straight
// passes, ~5 s) freewheels the old grid through re-acquisition and then
// commits the new tempo in ONE clean jump.
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "beatlisten.h"
#include "clock.h"
#include "svf.h"

static const char *TAG = "BLISTEN";

#define BL_RATE        44100
#define BL_BLK         32                     // frames per audio block
#define BL_HOP         256                    // frames per envelope hop
#define BL_HOP_BLOCKS  (BL_HOP / BL_BLK)      // 8
#define BL_ENV_RATE    (44100.0f / BL_HOP)    // ~172.27 Hz
#define BL_RING        2756                   // 16 s of hops (PSRAM)
#define BL_COMB_HOPS   1034                   // ~6 s phase-fold window
#define BL_MIN_HOPS    689                    // ~4 s before the first estimate
#define BL_BINS        64

// ACF lag range, 60..190 BPM at the hop rate. Bounds are compile-time so the
// accumulator arrays are sized from the same numbers the loops use.
#define BL_LAG_MIN     54                     // (int)(BL_ENV_RATE*60/190)
#define BL_LAG_MAX     172                    // (int)(BL_ENV_RATE*60/60)

#define BL_PULSE_FR    441.0f                 // 10 ms grid pulse width
#define BL_HOLD_BLK    14                     // ~10 ms onset pulse hold
#define BL_REFRACT_BLK 55                     // ~40 ms onset refractory (PULSE)
#define BL_REFRACT_KICK 165                   // ~120 ms — one pulse per kick
#define BL_REFRACT_FLUX 82                    // ~60 ms — any transient
// SYNC: a rising edge = the signal going above half its recent peak (never below -27 dBFS), having
// been back under a quarter of it since the last one. 3 ms apart at least (24 ppq at 300 BPM is 8 ms).
#define BL_SYNC_MIN    1500.0f                // of 32768
#define BL_SYNC_REFR   132                    // frames
#define BL_SYNC_HOLD   3                      // blocks the clock line stays high (2.2 ms): shorter than the refractory, so two pulses never merge
#define BL_FLUX_FLOOR  8000.0f                // hop band |x| sum at about -60 dBFS (256 frames x 31)
#define BL_SILENCE     500.0f                 // block |mono| sum ~ -66 dBFS
#define BL_LEAD_FR     0                      // phase-anchor trim (on-device tune)

// output-band fold: LISTEN candidates land in [80,160); LOCKED folds to the
// CURRENT tempo instead, so the band edge can never flap a running grid
#define BL_BPM_LO      80.0f
#define BL_BPM_HI      160.0f

// ---- shared config/status (32-bit reads/writes are atomic on ESP32) ---------
static volatile int      s_mode = BL_OFF;
static volatile int      s_out_ch = 0;          // 0 off, 1 L, 2 R
static volatile uint32_t s_relock_seq = 0;
static volatile int      s_state = BL_ST_OFF;
static volatile float    s_bpm = 0, s_conf = 0;
static volatile int      s_cost_us = 0;

// ---- audio-task side ---------------------------------------------------------
static int      s_amode = BL_OFF;      // mode the audio path last saw (AUTO resolved)
static int      s_cfg_seen = BL_OFF;   // the SETTING it last saw
static svf_t    s_flo, s_fmid;
static float    s_coef_lo, s_coef_mid, s_coef_kick;
static float    s_pblk_lo, s_pblk_mid, s_pblk_hi;      // FLUX: prev BLOCK log energies
static float    s_flux_blk, s_flux_ema;                // FLUX: this block's flux + baseline
static float    s_acc_lo, s_acc_mid, s_acc_hi;         // hop band |x| sums
static float    s_plog_lo, s_plog_mid, s_plog_hi;      // previous hop log energies
static int      s_hop_blk;                             // blocks into the hop
static float   *s_ring;                                // PSRAM flux ring
static volatile uint32_t s_whop = 0;                   // hops written, total
static volatile uint32_t s_hop_frames = 0;             // s_frames at the last hop write
static uint32_t s_frames = 0;                          // frames since init
static volatile float s_lvl_fast = 0;                  // block-energy peak, held (silence gate)
static float    s_floor = 1e9f;                        // onset noise floor
static int      s_hold = 0, s_refract = 0;             // onset pulse timers
static bool     s_emit = false;                        // grid pulses on?
// SYNC edge detector, one per side. AUTO runs both and asks whether the last few edges looked like a clock.
typedef struct {
    float peak; bool armed; int since;            // (as before)
    int rise;                                     // frames since the signal was last under the re-arm level
    int iv[4]; uint8_t n, w;                         // the last intervals between STEEP edges; how many in a row
    int good_age;                                 // frames since an edge that completed a clock-like run
} bl_sy_t;
static bl_sy_t  s_sy[2];
static volatile int s_eff = BL_OFF;               // the mode in effect (AUTO resolved)
static int      s_auto = BL_GROOVE;
static bool     s_auto_both;                      // AUTO: the same clock on both sides (a mono cable): no audio in it
#define BL_AUTO_MIN_IV 1764                       // 40 ms
#define BL_AUTO_KEEP   176400                     // a side stays a clock for 4 s after its last good edge (five pulses of a slow clock take 2.5 s)

static void bl_sy_reset(bl_sy_t *d) { memset(d, 0, sizeof(*d)); d->armed = true; d->since = 100000; d->good_age = 1 << 30; }

// one block of one side; true = a rising edge fired in it
static bool bl_sy_block(bl_sy_t *d, const int32_t *in, int ch, float *e_abs)
{
    bool fired = false;
    float pk = d->peak, e = 0;
    for (int f = 0; f < BL_BLK; f++) {
        const float x = (float)(in[f * 2 + ch] >> 16);
        if (x > pk) pk = x;
        const float hi = pk * 0.5f > BL_SYNC_MIN ? pk * 0.5f : BL_SYNC_MIN;
        d->since++;
        if (d->good_age < (1 << 30)) d->good_age++;
        if (x < hi * 0.5f) { d->rise = 0; d->armed = true; }
        else {
            d->rise++;
            if (d->armed && x > hi && d->since >= BL_SYNC_REFR) {
                // a clock's edge is STEEP (under a quarter of the peak to over half of it inside 4 frames)
                // and evenly spaced: five in a row within 6 % make this side a clock
                // ...and no faster than 25 a second: a saw or square BASS NOTE is steep and even too (the
                // 303 read as a clock for two seconds). So AUTO knows clocks of 1 to 8 pulses a beat; a
                // 24-a-beat one wants SYNC L / SYNC R picked by hand.
                if (d->rise <= 4 && d->since >= BL_AUTO_MIN_IV) {
                    d->iv[d->w++ & 3] = d->since;
                    if (d->n < 200) d->n++;
                    if (d->n >= 5) {
                        int lo = d->iv[0], hi2 = d->iv[0];
                        for (int k = 1; k < 4; k++) { if (d->iv[k] < lo) lo = d->iv[k]; if (d->iv[k] > hi2) hi2 = d->iv[k]; }
                        if ((hi2 - lo) * 16 <= lo) d->good_age = 0;
                    }
                } else d->n = 0;
                fired = true; d->armed = false; d->since = 0;
            }
        }
        e += x > 0 ? x : -x;
    }
    d->peak = pk * 0.9995f;                       // ~1.5 s to fall to a third: follows a level change, ignores one weak pulse
    if (e_abs) *e_abs = e;
    return fired;
}
static float    s_period_fr = 0, s_phase_fr = 0;       // audio-owned grid
static volatile uint16_t s_level = 0;                  // the synthesized clock line

// analysis -> audio handoff (tiny, spinlock-guarded)
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static struct {
    uint32_t seq;
    float    period_fr;
    uint32_t anchor_fr;      // a frame KNOWN to be on a beat (recent)
    uint8_t  set_period, set_anchor, emit;
} s_cmd;
static uint32_t s_cmd_applied = 0;

// ---- analysis side -----------------------------------------------------------
static TaskHandle_t s_task = NULL;
static float  *s_scratch;               // linear copy of the ring (PSRAM)
// ACF accumulator + salience sort, statically sized from the lag bounds so a
// heap failure can't silently pin confidence at 0 and block locking (~1.2 KB)
static float   s_rr[BL_LAG_MAX + 2];
static float   s_srt[BL_LAG_MAX - BL_LAG_MIN + 1];
static double  m_now_fr;                // frame of the newest hop in the last pass

void beatlisten_init(void)
{
    s_coef_lo   = svf_coef(150.0f,  BL_RATE, 2.0f);   // svf's coefficient (tan form since 09-16)
    s_coef_mid  = svf_coef(2000.0f, BL_RATE, 2.0f);
    s_coef_kick = svf_coef(120.0f,  BL_RATE, 2.0f);
    svf_reset(&s_flo);
    svf_reset(&s_fmid);
}

uint16_t beatlisten_level(void) { return s_level; }
int  beatlisten_get_mode(void)  { return s_mode; }
int  beatlisten_effective_mode(void) { const int m = s_mode; return m == BL_AUTO ? s_eff : m; }
int  beatlisten_get_out(void)   { return s_out_ch; }
void beatlisten_relock(void)    { s_relock_seq++; }

void beatlisten_set_out(int ch)
{
    if (ch < 0 || ch > 2) ch = 0;
    s_out_ch = ch;
}

void beatlisten_get_status(bl_status_t *out)
{
    out->mode = s_mode;
    out->state = s_state;
    out->bpm = s_bpm;
    out->conf = s_conf;
    out->cost_us = s_cost_us;
}

// ---- audio task path ----------------------------------------------------------

static void bl_apply_cmd(void)
{
    if (s_cmd.seq == s_cmd_applied) return;
    portENTER_CRITICAL(&s_mux);
    uint32_t seq = s_cmd.seq;
    float    period = s_cmd.period_fr;
    uint32_t anchor = s_cmd.anchor_fr;
    uint8_t  sp = s_cmd.set_period, sa = s_cmd.set_anchor, em = s_cmd.emit;
    portEXIT_CRITICAL(&s_mux);
    s_cmd_applied = seq;
    if (sp && period > 1.0f) s_period_fr = period;
    if (sa && s_period_fr > 1.0f) {
        // anchor is recent (<16 s back), so the delta fits a float exactly
        uint32_t d = s_frames - anchor;
        s_phase_fr = fmodf((float)d, s_period_fr);
    }
    s_emit = em != 0;
    if (!s_emit) s_level = 0;
}

void beatlisten_push(const int32_t in[64])
{
    int mode = s_mode;
    if (mode == BL_OFF) {
        if (s_amode != BL_OFF) {          // just switched off: quiesce
            s_amode = BL_OFF; s_cfg_seen = BL_OFF; s_eff = BL_OFF;
            s_level = 0;
            s_emit = false;
        }
        s_cost_us = 0;
        return;
    }
    int64_t t0 = esp_timer_get_time();

    bool sy_fired[2] = { false, false };
    float sy_e[2] = { 0, 0 };
    if (mode == BL_AUTO || BL_IS_SYNC(mode)) {
        if (mode != s_cfg_seen) { bl_sy_reset(&s_sy[0]); bl_sy_reset(&s_sy[1]); s_auto = BL_GROOVE; }
        for (int c = 0; c < 2; c++) sy_fired[c] = bl_sy_block(&s_sy[c], in, c, &sy_e[c]);
        if (mode == BL_AUTO) {
            const int was = s_auto;
            if (s_auto == BL_SYNC_L && s_sy[0].good_age >= BL_AUTO_KEEP) s_auto = BL_GROOVE;
            if (s_auto == BL_SYNC_R && s_sy[1].good_age >= BL_AUTO_KEEP) s_auto = BL_GROOVE;
            if (s_auto == BL_GROOVE) {
                if (s_sy[0].good_age == 0 || (s_sy[0].good_age < BL_AUTO_KEEP && s_sy[0].n >= 5)) s_auto = BL_SYNC_L;
                else if (s_sy[1].good_age == 0 || (s_sy[1].good_age < BL_AUTO_KEEP && s_sy[1].n >= 5)) s_auto = BL_SYNC_R;
            }
            if (s_auto != was && s_auto == BL_GROOVE) s_relock_seq++;      // back to the music: listen afresh
            s_auto_both = s_auto != BL_GROOVE && s_sy[0].good_age < BL_AUTO_KEEP && s_sy[1].good_age < BL_AUTO_KEEP;
            mode = s_auto;
        }
    }
    s_cfg_seen = s_mode;
    s_eff = mode;

    if (mode != s_amode) {                // mode edge: reset the cheap state
        s_amode = mode;
        svf_reset(&s_flo);
        svf_reset(&s_fmid);
        s_acc_lo = s_acc_mid = s_acc_hi = 0;
        s_plog_lo = s_plog_mid = s_plog_hi = 0;
        s_pblk_lo = s_pblk_mid = s_pblk_hi = 0;
        s_flux_blk = s_flux_ema = 0;
        s_hop_blk = 0;
        s_floor = 1e9f;
        s_hold = s_refract = 0;
        s_level = 0;
        // the grid survives a GROOVE->GROOVE relock via the analysis task;
        // entering a non-GROOVE mode kills it
        if (mode != BL_GROOVE) s_emit = false;
    }

    bl_apply_cmd();

    // band/energy pass over the block
    float e_blk = 0;
    if (mode == BL_GROOVE) {
        float alo = 0, amid = 0, ahi = 0;
        for (int f = 0; f < BL_BLK; f++) {
            float mono = 0.5f * ((float)(in[f * 2] >> 16) + (float)(in[f * 2 + 1] >> 16));
            float lo, m2;
            svf_step(&s_flo,  mono, s_coef_lo,  1.0f, &lo, NULL, NULL);
            svf_step(&s_fmid, mono, s_coef_mid, 1.0f, &m2, NULL, NULL);
            alo  += fabsf(lo);
            amid += fabsf(m2 - lo);
            ahi  += fabsf(mono - m2);
        }
        s_acc_lo += alo; s_acc_mid += amid; s_acc_hi += ahi;
        e_blk = alo + amid + ahi;
    } else if (BL_IS_SYNC(mode)) {
        // per frame, signed: only the upward edge counts. An AC-coupled square clock is a positive spike
        // at its rise and a negative one at its fall; an energy gate (PULSE) fires on both.
        const int c0 = mode == BL_SYNC_R ? 1 : 0;              // (the detectors ran above, both sides)
        e_blk = sy_e[c0];
        if (sy_fired[c0]) s_hold = BL_SYNC_HOLD + 1;
    } else if (mode == BL_KICK) {
        // low band only: the kick's energy, nothing else's
        for (int f = 0; f < BL_BLK; f++) {
            float mono = 0.5f * ((float)(in[f * 2] >> 16) + (float)(in[f * 2 + 1] >> 16));
            float lo;
            svf_step(&s_flo, mono, s_coef_kick, 1.0f, &lo, NULL, NULL);
            e_blk += fabsf(lo);
        }
    } else if (mode == BL_FLUX) {
        // 3-band rectified log flux, per BLOCK: a spectral CHANGE detector —
        // sustained material contributes nothing, any transient spikes it
        float alo = 0, amid = 0, ahi = 0;
        for (int f = 0; f < BL_BLK; f++) {
            float mono = 0.5f * ((float)(in[f * 2] >> 16) + (float)(in[f * 2 + 1] >> 16));
            float lo, m2;
            svf_step(&s_flo,  mono, s_coef_lo,  1.0f, &lo, NULL, NULL);
            svf_step(&s_fmid, mono, s_coef_mid, 1.0f, &m2, NULL, NULL);
            alo  += fabsf(lo);
            amid += fabsf(m2 - lo);
            ahi  += fabsf(mono - m2);
        }
        float llo = logf(alo + 1.0f), lmi = logf(amid + 1.0f), lhi = logf(ahi + 1.0f);
        float fx = 0, d;
        d = llo - s_pblk_lo;  if (d > 0) fx += d;
        d = lmi - s_pblk_mid; if (d > 0) fx += d;
        d = lhi - s_pblk_hi;  if (d > 0) fx += d;
        s_pblk_lo = llo; s_pblk_mid = lmi; s_pblk_hi = lhi;
        s_flux_blk = fx;
        e_blk = alo + amid + ahi;
    } else {
        for (int f = 0; f < BL_BLK; f++) {
            float mono = 0.5f * ((float)(in[f * 2] >> 16) + (float)(in[f * 2 + 1] >> 16));
            e_blk += fabsf(mono);
        }
    }
    // HELD, not instantaneous (12-12): the task reads this once per 500 ms, and on sparse material (a kick
    // alone, a click track) at 120 BPM that instant fell between two hits every time: "silent" for ever,
    // no lock. Peak with a ~2.5 s fall from a loud hit to the gate.
    { float l = s_lvl_fast * 0.998f; s_lvl_fast = e_blk > l ? e_blk : l; }

    if (mode == BL_GROOVE) {
        // hop bookkeeping: one flux sample per 8 blocks into the PSRAM ring
        if (++s_hop_blk >= BL_HOP_BLOCKS) {
            s_hop_blk = 0;
            // the floor under the log is -60 dBFS per band, not 1 count (12-12): from digital silence, a
            // quiet hat was as large a step as a kick, so a kick + off-beat hat track read as a pulse
            // every half beat (128 BPM locked at 85, and the beat phase wandered onto the hats)
            float llo = logf(s_acc_lo + BL_FLUX_FLOOR);
            float lmi = logf(s_acc_mid + BL_FLUX_FLOOR);
            float lhi = logf(s_acc_hi + BL_FLUX_FLOOR);
            float flux = 0;
            float d;
            d = llo - s_plog_lo;  if (d > 0) flux += d;
            d = lmi - s_plog_mid; if (d > 0) flux += d;
            d = lhi - s_plog_hi;  if (d > 0) flux += d;
            s_plog_lo = llo; s_plog_mid = lmi; s_plog_hi = lhi;
            s_acc_lo = s_acc_mid = s_acc_hi = 0;
            if (s_ring) {
                s_ring[s_whop % BL_RING] = flux;
                // hop->frame mapping for the anchor math: this hop ends at
                // the last frame of the current block. The pair must change
                // together (a torn pair shifts the anchor by a whole hop), so
                // both stores sit under the handoff spinlock — once per 8
                // blocks, a few hundred ns.
                portENTER_CRITICAL(&s_mux);
                s_hop_frames = s_frames + (uint32_t)BL_BLK;
                s_whop++;
                portEXIT_CRITICAL(&s_mux);
            }
        }
        // grid: free-run on a fractional period; pulse high for the first 10 ms
        if (s_emit && s_period_fr > 1.0f) {
            s_phase_fr += (float)BL_BLK;
            while (s_phase_fr >= s_period_fr) s_phase_fr -= s_period_fr;
            s_level = (s_phase_fr < BL_PULSE_FR) ? 4095 : 0;
        } else {
            s_level = 0;
        }
    } else {
        // onset modes. PULSE/KICK: adaptive energy floor (dips instant, rises
        // slowly) + fire gate. FLUX: the flux fires against its own baseline.
        if (s_refract > 0) s_refract--;
        if (s_hold > 0) s_hold--;
        bool fire;
        if (BL_IS_SYNC(mode)) fire = false;                    // (its edge detector set s_hold above)
        else if (mode == BL_FLUX) {
            fire = (s_refract == 0 && s_flux_blk > 2.5f * s_flux_ema + 0.8f);
            s_flux_ema += (s_flux_blk - s_flux_ema) * 0.01f;
        } else {
            if (e_blk < s_floor) s_floor = e_blk;
            else s_floor += (e_blk - s_floor) * 0.0005f;
            fire = (s_refract == 0 && e_blk > s_floor * 4.0f + 2000.0f);
        }
        if (fire) {
            s_hold = BL_HOLD_BLK;
            s_refract = (mode == BL_KICK) ? BL_REFRACT_KICK :
                        (mode == BL_FLUX) ? BL_REFRACT_FLUX : BL_REFRACT_BLK;
        }
        s_level = s_hold > 0 ? 4095 : 0;
    }

    s_frames += (uint32_t)BL_BLK;
    int us = (int)(esp_timer_get_time() - t0);
    s_cost_us += (us - s_cost_us) >> 3;
}

bool beatlisten_blank(int32_t in[64])
{
    const int mode = s_amode;
    if (!BL_IS_SYNC(mode) || clock_core_src() != CLK_SRC_AUDIO) return false;
    if (s_mode == BL_AUTO && s_auto_both) { memset(in, 0, 64 * sizeof(int32_t)); return true; }
    const int sy = mode == BL_SYNC_L ? 0 : 1, au = 1 - sy;     // the audio side goes to both
    for (int f = 0; f < BL_BLK; f++) in[f * 2 + sy] = in[f * 2 + au];
    return true;
}

void beatlisten_out_render(int32_t out[64])
{
    int ch = s_out_ch;
    if (ch == 0 || s_mode == BL_OFF) return;
    // replace the chosen channel with the click track: full-scale while the
    // clock line is high — the AC-coupled output turns the edge into a spike
    int off = ch - 1;
    int32_t v = s_level ? (int32_t)0x7FFF0000 : 0;
    for (int f = 0; f < BL_BLK; f++) out[f * 2 + off] = v;
}

// ---- analysis task --------------------------------------------------------------

// model state (analysis-owned)
static double   m_anchor;         // frame of a model beat, kept near "now"
static float    m_bpm;            // current grid tempo
static bool     m_have;           // model exists (locked at least once)
static int      m_retrack;        // consecutive confident-disagreement passes
static float    m_cand[3];        // LISTEN: last candidates for the 3-in-a-row gate
static int      m_ncand;
static uint32_t m_valid_from;     // ignore hops before this (relock fence)
static uint32_t m_seen_relock;

static void bl_post(float period_fr, double anchor, bool set_anchor, bool emit)
{
    if (anchor < 0) anchor = 0;      // negative->uint32 cast is UB; clamp
    portENTER_CRITICAL(&s_mux);
    s_cmd.period_fr = period_fr;
    s_cmd.set_period = period_fr > 1.0f;
    s_cmd.anchor_fr = (uint32_t)anchor;
    s_cmd.set_anchor = set_anchor;
    s_cmd.emit = emit;
    s_cmd.seq++;
    portEXIT_CRITICAL(&s_mux);
}

static void bl_model_reset(bool keep_grid)
{
    m_have = false;
    m_retrack = 0;
    m_ncand = 0;
    m_valid_from = s_whop;
    if (!keep_grid) {
        bl_post(0, 0, false, false);
        s_bpm = 0;
    }
    s_conf = 0;
}

static int cmp_float(const void *a, const void *b)
{
    float d = *(const float *)a - *(const float *)b;
    return d > 0 ? 1 : (d < 0 ? -1 : 0);
}

// one ACF pass over the freshest window; returns candidate beat BPM (folded
// into the output band when free, to the current tempo when locked) and the
// measured beat anchor in frames. Returns 0 on no usable estimate.
static float bl_acf_pass(uint32_t avail, float *out_conf, double *out_anchor,
                         float fold_to_bpm)
{
    // paired snapshot of (hop index, frame of that hop) under the same
    // spinlock the writer holds — the pair is guaranteed coherent
    uint32_t w, wf;
    portENTER_CRITICAL(&s_mux);
    w = s_whop;
    wf = s_hop_frames;
    portEXIT_CRITICAL(&s_mux);
    uint32_t n = avail > BL_RING ? BL_RING : avail;
    uint32_t start = w - n;
    // linear copy, oldest first (torn floats from the live writer are noise)
    uint32_t s0 = start % BL_RING;
    uint32_t first = BL_RING - s0;
    if (first >= n) {
        memcpy(s_scratch, s_ring + s0, n * sizeof(float));
    } else {
        memcpy(s_scratch, s_ring + s0, first * sizeof(float));
        memcpy(s_scratch + first, s_ring, (n - first) * sizeof(float));
    }

    const int lag_min = BL_LAG_MIN, lag_max = BL_LAG_MAX;
    float best = -1;
    int best_lag = 0;
    for (int lag = lag_min; lag <= lag_max; lag++) {
        float acc = 0;
        const float *e = s_scratch;
        for (uint32_t i = 0; i + lag < n; i++) acc += e[i] * e[i + lag];
        acc /= (float)(n - lag);
        s_rr[lag] = acc;
        float bpm = BL_ENV_RATE * 60.0f / lag;
        float wgt = (bpm >= 80 && bpm <= 165) ? 1.0f : 0.7f;
        if (acc * wgt > best) { best = acc * wgt; best_lag = lag; }
        if ((lag & 7) == 0) vTaskDelay(1);        // don't hog prio 4
    }
    if (best_lag == 0 || s_rr[best_lag] <= 0) return 0;

    // harmonic disambiguation: the true beat lag also scores at its double
    {
        int cands[3];
        int nc = 0;
        cands[nc++] = best_lag;
        if (best_lag / 2 >= lag_min) cands[nc++] = best_lag / 2;
        if (best_lag * 2 <= lag_max) cands[nc++] = best_lag * 2;
        float sc_best = -1;
        int chosen = best_lag;
        for (int ci = 0; ci < nc; ci++) {
            int c = cands[ci];
            while (c > lag_min && s_rr[c - 1] > s_rr[c]) c--;
            while (c < lag_max && s_rr[c + 1] > s_rr[c]) c++;
            float a2 = 0;
            if (2 * c <= lag_max) a2 = s_rr[2 * c];
            else {
                const float *e = s_scratch;
                uint32_t lag2 = (uint32_t)(2 * c);
                if (lag2 < n) {
                    for (uint32_t i = 0; i + lag2 < n; i++) a2 += e[i] * e[i + lag2];
                    a2 /= (float)(n - lag2);
                }
            }
            float bpmc = BL_ENV_RATE * 60.0f / c;
            float wgt = (bpmc >= 80 && bpmc <= 165) ? 1.0f : 0.7f;
            float sc = wgt * (s_rr[c] + 0.5f * a2);
            if (sc > sc_best) { sc_best = sc; chosen = c; }
        }
        best_lag = chosen;
    }

    // THREE AGAINST TWO (12-12, Arlo's 120 BPM track read as 80, then as 60): music on an eighth-note grid
    // scores at every multiple of the eighth, and a dotted figure in it makes the beat-and-a-half (0.75 s)
    // the single best lag. But then two thirds of that lag AND four thirds of it (the beat and two beats)
    // score well too, which a true 80 does not show (they fall between its grid lines). So: if both
    // neighbours together carry 1.2x the chosen peak and neither is under half of it, the beat is the
    // two-thirds one.
    {
        int c = (best_lag * 2 + 1) / 3, c4 = (best_lag * 4 + 1) / 3;
        if (c >= lag_min) {
            int lo = c - 2 < lag_min ? lag_min : c - 2, hi = c + 2 > lag_max ? lag_max : c + 2, pk = lo;
            for (int l = lo; l <= hi; l++) if (s_rr[l] > s_rr[pk]) pk = l;
            float r4 = 0;
            if (c4 - 2 <= lag_max) {
                for (int l = c4 - 2; l <= c4 + 2 && l <= lag_max; l++) if (s_rr[l] > r4) r4 = s_rr[l];
            } else {
                const float *e = s_scratch;
                for (uint32_t i = 0; i + (uint32_t)c4 < n; i++) r4 += e[i] * e[i + c4];
                r4 /= (float)(n - (uint32_t)c4);
            }
            const float r = s_rr[best_lag], r2 = s_rr[pk];
            if (r2 >= 0.85f * r || (r2 >= 0.5f * r && r4 >= 0.5f * r && r2 + r4 >= 1.2f * r)) best_lag = pk;
        }
    }

    // peak salience -> confidence (1 - median/peak)
    float conf = 0;
    {
        int nl = lag_max - lag_min + 1;
        memcpy(s_srt, s_rr + lag_min, nl * sizeof(float));
        qsort(s_srt, nl, sizeof(float), cmp_float);
        if (s_rr[best_lag] > 0) conf = 1.0f - s_srt[nl / 2] / s_rr[best_lag];
        if (conf < 0) conf = 0;
        if (conf > 1) conf = 1;
    }
    *out_conf = conf;

    // parabolic refinement around the peak
    float r_best = s_rr[best_lag];
    float r_prev = best_lag > lag_min ? s_rr[best_lag - 1] : r_best;
    float r_next = best_lag < lag_max ? s_rr[best_lag + 1] : r_best;
    float denom = r_prev - 2 * r_best + r_next;
    float shift = (denom != 0) ? 0.5f * (r_prev - r_next) / denom : 0;
    if (shift > 0.5f) shift = 0.5f;
    if (shift < -0.5f) shift = -0.5f;
    float lag_f = (float)best_lag + shift;
    float bpm = BL_ENV_RATE * 60.0f / lag_f;

    // octave fold. Free: into the output band once, here, so the consumer's
    // clockin fold becomes a no-op. Locked: to the CURRENT tempo — an octave
    // jump is impossible inside LOCKED by construction.
    if (fold_to_bpm > 0) {
        int guard = 0;
        while (bpm > fold_to_bpm * 1.5f && guard++ < 4) bpm *= 0.5f;
        guard = 0;
        while (bpm < fold_to_bpm / 1.5f && guard++ < 4) bpm *= 2.0f;
        // ...but never out of the output band: against a wrong 80, a right 120.2 was "more than 1.5x" and
        // was halved to 60, and the listener then moved to 60 (12-12)
        guard = 0;
        while (bpm < BL_BPM_LO && guard++ < 4) bpm *= 2.0f;
        guard = 0;
        while (bpm >= BL_BPM_HI && guard++ < 4) bpm *= 0.5f;
    } else {
        int guard = 0;
        while (bpm >= BL_BPM_HI && guard++ < 4) bpm *= 0.5f;
        guard = 0;
        while (bpm < BL_BPM_LO && guard++ < 4) bpm *= 2.0f;
    }

    // beat phase: fold the freshest ~6 s into one period, strongest bin wins,
    // circular parabolic interp; incremental accumulator, no fmod-per-hop
    double P_h = (double)BL_ENV_RATE * 60.0 / (double)bpm;    // hops per beat
    uint32_t cn = n > BL_COMB_HOPS ? BL_COMB_HOPS : n;
    const float *ce = s_scratch + (n - cn);
    double base = fmod((double)(start + (n - cn)), P_h);
    float bins[BL_BINS];
    memset(bins, 0, sizeof(bins));
    double r = base;
    for (uint32_t i = 0; i < cn; i++) {
        int b = (int)(r / P_h * BL_BINS);
        if (b >= 0 && b < BL_BINS) bins[b] += ce[i];
        r += 1.0;
        if (r >= P_h) r -= P_h;
    }
    int bb = 0;
    for (int b = 1; b < BL_BINS; b++) if (bins[b] > bins[bb]) bb = b;
    float ap = bins[(bb + BL_BINS - 1) % BL_BINS];
    float an = bins[(bb + 1) % BL_BINS];
    float dnb = ap - 2 * bins[bb] + an;
    float shb = (dnb != 0) ? 0.5f * (ap - an) / dnb : 0;
    if (shb > 0.5f) shb = 0.5f;
    if (shb < -0.5f) shb = -0.5f;
    // beats sit at absolute hops H with fmod(H, P_h) == phi
    double phi = ((double)bb + 0.5 + (double)shb) / BL_BINS * P_h;
    double now_h = (double)w;
    double k = floor((now_h - phi) / P_h);
    double beat_h = phi + k * P_h;                 // most recent beat <= now
    // hop -> frame via the paired snapshot (hop w sits at frame wf), so the
    // mapping holds even though s_frames runs in every mode and hops don't
    m_now_fr = (double)wf;
    *out_anchor = (double)wf - (now_h - beat_h) * (double)BL_HOP - (double)BL_LEAD_FR;
    return bpm;
}

static void bl_task(void *pv)
{
    uint32_t last_wf = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));

        // uint32 frame-counter wrap (~27 h of continuous listening): the
        // anchor math assumes a monotonic frame domain, so take one clean
        // relock per wrap instead of an arbitrary phase jump while LOCKED
        uint32_t wf_now = s_hop_frames;
        if (wf_now < last_wf) {
            ESP_LOGI(TAG, "frame counter wrapped — relocking");
            bl_model_reset(m_have && beatlisten_effective_mode() == BL_GROOVE);
        }
        last_wf = wf_now;

        if (s_relock_seq != m_seen_relock) {
            m_seen_relock = s_relock_seq;
            // manual relock / mode change: keep the grid running only if we
            // were locked in GROOVE (freewheel through re-acquisition)
            bl_model_reset(m_have && beatlisten_effective_mode() == BL_GROOVE);
        }

        int mode = beatlisten_effective_mode();
        if (mode != BL_GROOVE) {
            s_state = (mode == BL_OFF) ? BL_ST_OFF : BL_ST_ONSET;
            s_bpm = 0;
            continue;
        }

        bool have_signal = s_lvl_fast > BL_SILENCE;
        bool emitting = m_have;
        if (!have_signal) {
            s_state = emitting ? BL_ST_FREEWHEEL : BL_ST_SILENT;
            m_ncand = 0;                  // acquisition needs contiguous signal
            continue;
        }

        uint32_t avail = s_whop - m_valid_from;
        if (avail < BL_MIN_HOPS) {
            s_state = emitting ? BL_ST_FREEWHEEL : BL_ST_LISTEN;
            continue;
        }
        if (avail > BL_RING) avail = BL_RING;

        float conf = 0;
        double anchor = 0;
        float cand = bl_acf_pass(avail, &conf, &anchor,
                                 (m_have && m_retrack >= 0) ? m_bpm : 0);
        s_conf = conf;
        if (cand <= 0) { s_state = emitting ? BL_ST_LOCKED : BL_ST_LISTEN; continue; }

        if (!m_have || m_retrack < 0) {
            // (re)acquiring: 3 consecutive estimates within +/-2 BPM at conf
            s_state = emitting ? BL_ST_FREEWHEEL : BL_ST_LISTEN;
            if (conf > 0.35f) {
                // fold toward the PREVIOUS candidate before the consistency
                // test: material near the 160 fold edge otherwise alternates
                // ~159.9 / ~80.05 between passes and 3-in-a-row never lands
                if (m_ncand > 0) {
                    float ref = m_cand[m_ncand - 1];
                    int g = 0;
                    while (cand > ref * 1.5f && g++ < 4) cand *= 0.5f;
                    g = 0;
                    while (cand < ref / 1.5f && g++ < 4) cand *= 2.0f;
                    if (fabsf(cand - ref) > 2.0f) m_ncand = 0;
                }
                if (m_ncand < 3) m_cand[m_ncand++] = cand;
                if (m_ncand >= 3) {
                    m_bpm = cand;
                    m_anchor = anchor;
                    m_have = true;
                    m_retrack = 0;
                    m_ncand = 0;
                    float period = 60.0f * BL_RATE / m_bpm;
                    bl_post(period, m_anchor, true, true);   // ONE clean jump
                    s_bpm = m_bpm;
                    s_state = BL_ST_LOCKED;
                    ESP_LOGI(TAG, "locked %.2f BPM (conf %.2f)", m_bpm, conf);
                }
            } else {
                m_ncand = 0;
            }
            continue;
        }

        // LOCKED: candidate is already folded to the current octave
        s_state = BL_ST_LOCKED;
        float dev = fabsf(cand - m_bpm) / m_bpm;
        if (dev <= 0.04f) {
            m_retrack = 0;
            m_ncand = 0;
            // tempo slew: <=0.5 BPM per pass (1 BPM/s)
            float d = cand - m_bpm;
            if (d > 0.5f) d = 0.5f;
            if (d < -0.5f) d = -0.5f;
            float nbpm = m_bpm + d;
            float period = 60.0f * BL_RATE / nbpm;
            double P = (double)period;
            // anchor drift: move the model beat toward the measurement by at
            // most 2% of a beat per pass — phase never jumps while locked
            double err = fmod(anchor - m_anchor, P);
            if (err > P * 0.5) err -= P;
            if (err < -P * 0.5) err += P;
            double lim = P * 0.02;
            if (err > lim) err = lim;
            if (err < -lim) err = -lim;
            m_anchor += err;
            m_bpm = nbpm;
            // keep the anchor near "now" so the uint32/float paths stay exact
            while (m_anchor < m_now_fr - 2.0 * P) m_anchor += P;
            while (m_anchor > m_now_fr) m_anchor -= P;
            bl_post(period, m_anchor, true, true);
            s_bpm = m_bpm;
        } else if (conf > 0.45f) {
            // FIVE disagreeing passes that agree with EACH OTHER (12-12): the window is already mostly
            // the new tempo, so take it now, as one jump. Waiting for ten and then re-acquiring from an
            // empty window made a 120 -> 126 change take 20 s.
            if (m_ncand > 0 && fabsf(cand - m_cand[0]) <= 2.0f) m_ncand++;
            else { m_cand[0] = cand; m_ncand = 1; }
            if (m_ncand >= 5) {
                ESP_LOGI(TAG, "tempo change: %.2f -> %.2f BPM", m_bpm, cand);
                m_bpm = cand;
                m_anchor = anchor;
                m_retrack = 0;
                m_ncand = 0;
                bl_post(60.0f * BL_RATE / m_bpm, m_anchor, true, true);
                s_bpm = m_bpm;
            } else
            if (++m_retrack >= 10) {
                // sustained confident disagreement: re-acquire while the old
                // grid freewheels; the relock commits as one clean jump.
                // FENCE the ring at now — re-acquiring over the mixed window
                // (old tempo still dominates up to 16 s of it) re-locks to
                // the stale tempo and oscillates instead of jumping once.
                ESP_LOGI(TAG, "retrack: %.2f -> ~%.2f BPM candidate", m_bpm, cand);
                m_retrack = -1;           // flag: acquiring with grid alive
                m_ncand = 0;
                m_valid_from = s_whop;
            }
        }
        // low-confidence disagreement (fills, breaks): inertia — do nothing
    }
}

// ---- config entry points ---------------------------------------------------------

// boot: the rings live for the whole boot once enabled — take them before any
// machine so a later first enable can't split PSRAM between machine slabs
void beatlisten_reserve(void)
{
    if (!s_ring)    s_ring    = heap_caps_calloc(BL_RING, sizeof(float), MALLOC_CAP_SPIRAM);   // zeroed, as a first enable
    if (!s_scratch) s_scratch = heap_caps_malloc(BL_RING * sizeof(float), MALLOC_CAP_SPIRAM);
}

void beatlisten_set_mode(int mode)
{
    if (mode < 0 || mode >= BL_NMODES) mode = BL_OFF;
    if (mode != BL_OFF && !s_ring) {
        s_ring = heap_caps_malloc(BL_RING * sizeof(float), MALLOC_CAP_SPIRAM);
        s_scratch = heap_caps_malloc(BL_RING * sizeof(float), MALLOC_CAP_SPIRAM);
        if (!s_ring || !s_scratch) {
            ESP_LOGE(TAG, "PSRAM alloc failed — staying OFF");
            if (s_ring)    { heap_caps_free(s_ring); s_ring = NULL; }
            if (s_scratch) { heap_caps_free(s_scratch); s_scratch = NULL; }
            mode = BL_OFF;
        } else {
            memset(s_ring, 0, BL_RING * sizeof(float));
        }
    }
    if (mode != BL_OFF && !s_task) {
        // unpinned, modest priority — the deck_analysis precedent
        if (xTaskCreate(bl_task, "beatlisten", 4096, NULL, 4, &s_task) != pdPASS) {
            ESP_LOGE(TAG, "task create failed — staying OFF");
            s_task = NULL;
            mode = BL_OFF;
        }
    }
    if (mode != s_mode) s_relock_seq++;   // mode change implies relock
    s_mode = mode;
}
