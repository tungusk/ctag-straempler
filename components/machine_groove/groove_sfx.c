// groove_sfx.c — the arranger's PUNCTUATION (Arlo 12-10: "slow-paced punctuation
// sfx"). Four cheap sounds on one mono bus with its own echo, set off by the
// arranger at section boundaries, never by the patterns:
//   RISER   filtered noise climbing into a big rise, cut dead on the bar line
//   FALL    the same noise coming down from the top, on the one after a drop
//   BOOM    a sine falling from 110 to 38 Hz with a long tail, on the one of a big arrival
//   PING    a short high sine in the line's key, into the echo (three 16ths, feeding back)
//   TOCK    the ping's other voice (Arlo 12-11: "needs an alt sound"): an octave down, a
//           two-operator FM pluck with a woody knock; the arranger uses it while the kick plays
//           and the glass ping while it rests
// The echo feeds back 0.32 (was 0.55; Arlo 12-11: "keep but less repeats"): about three.
// About 10 us a block while something sounds, nothing while silent. Original code.
#include <string.h>
#include "esp_heap_caps.h"
#include "fastmath.h"
#include "groove_priv.h"

#define SFX_SR 44100.0f
// The echo runs at a quarter of the sample rate: its line is in PSRAM, where every
// cache line touched costs microseconds, and at full rate it cost 50 us a block
// (measured 12-10: the loop ran late). A quarter rate is two cache lines a block,
// and an echo that dark suits it.
#define DFX_ST 16384                 // stutter capture, mono frames (PSRAM): 372 ms, an 8th down to 81 BPM (a 16th below that)
#define SFX_DL 8192                  // echo line, quarter-rate frames (PSRAM): 743 ms, three 16ths down to 61 BPM

static struct {
    uint32_t rng;
    // noise sweep (riser / fall): a state-variable bandpass whose pitch moves a little every block
    float lp, bp, f, fmul, amp, ainc; int n_left;
    // boom
    uint32_t b_ph; float b_p, b_env;
    // ping
    uint32_t p_ph, p_inc; float p_env;
    uint32_t m_ph, m_inc; float m_idx, p_dec; uint8_t p_kind, ping_kind, turn;      // the tock's modulator; which voice sounds / is asked for
    // things asked for a little ahead of time (frames until they start; 0 = none)
    int boom_in, fall_in, ping_in; int fall_len; int ping_note;
    float *dl; uint32_t dw; int d_len; int tail;          // echo (d_len in quarter-rate frames); frames of tail still worth rendering
    float e_acc, e_prev, e_cur; int e_k;                  // the quarter-rate echo: send being gathered, last two outputs, phase 0..3
} sx;

// ---- DRUM FX: one move at a time on the drum bus ---------------------------------------------
static struct {
    float ext[64]; int ext_n;                    // the drums' send into the echo, this block (THROW)
    float *st; int st_pos, st_slice; bool st_on; // STUTTER: capture, frames since the move began, slice length
    float hold_l, hold_r; int hold_k;            // CRUSH
    float lp_l, lp_r; bool lp_on;                // DIP
} dx;

void gv_dfx_block(float *l, float *r, int n, int step, int step_frames)
{
    const int mv = gv.dfx_move;
    const bool on = mv && step >= gv.dfx_from && step < gv.dfx_to && n <= 64;
    if (!(on && mv == GV_DFX_STUTTER)) dx.st_on = false;
    if (!(on && mv == GV_DFX_DIP)) dx.lp_on = false;
    if (!on) { dx.hold_k = 0; return; }
    switch (mv) {
    case GV_DFX_THROW:                           // into the SFX echo: three 16ths, a few repeats, dark
        { const float g = GT(GT_DFX_THROW) * (0.005f / 32767.0f);
          for (int i = 0; i < n; i++) dx.ext[i] = (l[i] + r[i]) * g; }
        dx.ext_n = n;
        break;
    case GV_DFX_STUTTER: {
        if (!dx.st) break;
        if (!dx.st_on) {
            dx.st_on = true; dx.st_pos = 0;
            int sl = step_frames * ((gv.dfx_to - gv.dfx_from) >= 8 ? 2 : 1);          // an 8th over a half bar, a 16th over a beat
            while (sl > DFX_ST) sl >>= 1;
            dx.st_slice = sl < 64 ? 64 : sl;
        }
        const int sl = dx.st_slice;
        const int half = step_frames * (gv.dfx_to - gv.dfx_from) / 2;                 // half-way, a long one doubles its rate
        for (int i = 0; i < n; i++, dx.st_pos++) {
            const int p = dx.st_pos;
            if (p < sl) { dx.st[p] = (l[i] + r[i]) * 0.5f; continue; }                // the first slice plays as it is, and is kept
            const int rep = (sl >= 128 && (gv.dfx_to - gv.dfx_from) >= 8 && p >= half) ? sl / 2 : sl;
            const int q = p % rep;
            float g = 1.0f;                                                           // 1.5 ms in and out at each seam
            if (q < 64) g = (float)q * (1.0f / 64.0f); else if (rep - q <= 64) g = (float)(rep - q) * (1.0f / 64.0f);
            l[i] = r[i] = dx.st[q] * g;
        }
    } break;
    case GV_DFX_CRUSH: {                         // sample and hold: 44.1k / 4..7
        const int k = 4 + (gv.dfx_var & 3);
        for (int i = 0; i < n; i++) {
            if (dx.hold_k <= 0) { dx.hold_k = k; dx.hold_l = l[i]; dx.hold_r = r[i]; }
            dx.hold_k--;
            l[i] = dx.hold_l; r[i] = dx.hold_r;
        }
    } break;
    case GV_DFX_DIP: {                           // a low-pass closing over the move: 9 kHz down to 250 Hz
        const float t = (float)(step - gv.dfx_from) / (float)(gv.dfx_to - gv.dfx_from);
        float a = 9000.0f * fm_exp2f(-5.2f * t) * (6.2831853f / 44100.0f);
        if (a > 0.9f) a = 0.9f;
        if (!dx.lp_on) { dx.lp_on = true; dx.lp_l = l[0]; dx.lp_r = r[0]; }
        float zl = dx.lp_l, zr = dx.lp_r;
        for (int i = 0; i < n; i++) { zl += (l[i] - zl) * a; l[i] = zl; zr += (r[i] - zr) * a; r[i] = zr; }
        dx.lp_l = zl; dx.lp_r = zr;
    } break;
    }
}

void gv_sfx_init(void)
{
    if (!dx.st) dx.st = heap_caps_malloc(sizeof(float) * DFX_ST, MALLOC_CAP_SPIRAM);
    dx.ext_n = 0; dx.st_on = dx.lp_on = false;
    float *keep = sx.dl;
    memset(&sx, 0, sizeof(sx));
    sx.dl = keep;
    if (!sx.dl) sx.dl = heap_caps_malloc(sizeof(float) * SFX_DL, MALLOC_CAP_SPIRAM);
    if (sx.dl) memset(sx.dl, 0, sizeof(float) * SFX_DL);
    sx.rng = 0x51F0A3u; sx.d_len = 4000;
}

// the echo's time follows the tempo: three 16ths
void gv_sfx_tempo(int step_frames)
{
    int d = step_frames * 3 / 4;
    if (d < 500) d = 500;
    if (d > SFX_DL - 64) d = SFX_DL - 64;
    sx.d_len = d;
}

static void sweep(float f0, float f1, float a0, float a1, int frames)
{
    if (frames < 64) return;
    const float blocks = (float)frames * (1.0f / 32.0f);
    sx.f = f0 * (6.2831853f / SFX_SR);
    sx.fmul = fm_exp2f(fm_log2f(f1 / f0) / blocks);
    sx.amp = a0; sx.ainc = (a1 - a0) / blocks;
    sx.n_left = frames;
}

void gv_sfx_riser(int frames) { sweep(260.0f, 6500.0f, 0.01f, 0.13f, frames); }   // (levels a third of the first try: Arlo "too loud")
void gv_sfx_fall(int in_frames, int frames) { sx.fall_in = in_frames > 0 ? in_frames : 1; sx.fall_len = frames; }
void gv_sfx_boom(int in_frames) { sx.boom_in = in_frames > 0 ? in_frames : 1; }
// kind: 0 = glass ping, 1 = tock, < 0 = take turns
void gv_sfx_ping(int in_frames, int note, int kind)
{
    sx.ping_in = in_frames > 0 ? in_frames : 1; sx.ping_note = note;
    sx.ping_kind = (uint8_t)(kind < 0 ? (sx.turn++ & 1) : kind);
}
void gv_sfx_stop(void) { sx.n_left = 0; sx.boom_in = sx.fall_in = sx.ping_in = 0; sx.b_env = sx.p_env = 0.0f; }

static inline float sfx_sin(uint32_t ph)
{
    const float x = (float)(int32_t)ph * (1.0f / 2147483648.0f);
    return 4.0f * x * (1.0f - (x < 0.0f ? -x : x));
}

// adds nothing and returns false while silent
bool gv_sfx_render(float *out, int n)
{
    if (sx.boom_in > 0 && (sx.boom_in -= n) <= 0) { sx.boom_in = 0; sx.b_env = 0.26f; sx.b_p = 1.0f; sx.b_ph = 0; }
    if (sx.fall_in > 0 && (sx.fall_in -= n) <= 0) { sx.fall_in = 0; sweep(6500.0f, 180.0f, 0.11f, 0.0f, sx.fall_len); }
    if (sx.ping_in > 0 && (sx.ping_in -= n) <= 0) {
        sx.ping_in = 0; sx.p_kind = sx.ping_kind;
        const float hz = 440.0f * fm_exp2f((float)(sx.ping_note - (sx.p_kind ? 81 : 69)) * (1.0f / 12.0f));
        sx.p_inc = (uint32_t)(hz * (4294967296.0f / SFX_SR));
        sx.m_inc = (uint32_t)(hz * 2.76f * (4294967296.0f / SFX_SR)); sx.m_ph = 0; sx.p_ph = 0;
        sx.m_idx = sx.p_kind ? 1.4e9f : 0.0f;                 // phase swing, of 2^32 a cycle
        sx.p_env = sx.p_kind ? 0.13f : 0.10f;
        sx.p_dec = sx.p_kind ? 0.99962f : 0.99975f;           // ~60 ms / ~90 ms
    }
    const int ext_n = dx.ext_n; dx.ext_n = 0;
    const bool live = sx.n_left > 0 || sx.b_env > 1e-4f || sx.p_env > 1e-4f || ext_n > 0;
    // the tail still worth rendering, in frames: echoes enough to fall under -40 dB at this feedback (d_len is in
    // quarter-rate frames, so 24 x d_len is six echoes: right at the default 32 %, but at 80 % it cut the echo
    // off at -12 dB and the rest came back with the next sound)
    if (live) { const float fb = GT(GT_SFX_ECHO); sx.tail = sx.d_len * (fb <= 40.0f ? 24 : fb <= 60.0f ? 40 : 88); }
    else { if (sx.tail <= 0 || !sx.dl) return false; sx.tail -= n; }

    float lp = sx.lp, bp = sx.bp;
    const float f = sx.f > 0.95f ? 0.95f : sx.f, amp = sx.amp;
    const bool sw = sx.n_left > 0;
    uint32_t rng = sx.rng;
    float be = sx.b_env, bpit = sx.b_p, pe = sx.p_env, mi = sx.m_idx;
    const float pdec = sx.p_dec, efb = GT(GT_SFX_ECHO) * 0.01f;
    for (int i = 0; i < n; i++) {
        float dry = 0.0f, send = i < ext_n ? dx.ext[i] : 0.0f;
        if (sw) {
            rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
            const float x = (float)(int32_t)rng * (1.0f / 2147483648.0f);
            lp += f * bp;
            const float hp = x - lp - 0.35f * bp;
            bp += f * hp;
            const float y = bp * amp;
            dry += y; send += y * 0.35f;
        }
        if (be > 1e-4f) {
            sx.b_ph += (uint32_t)((38.0f + 72.0f * bpit) * (4294967296.0f / SFX_SR));
            dry += sfx_sin(sx.b_ph) * be;
            bpit *= 0.99965f; be *= 0.999955f;                // pitch settles in ~65 ms, the tail runs ~0.5 s a time constant
        }
        if (pe > 1e-4f) {
            sx.p_ph += sx.p_inc;
            uint32_t ph = sx.p_ph;
            if (mi > 1.0f) { sx.m_ph += sx.m_inc; ph += (uint32_t)(int32_t)(sfx_sin(sx.m_ph) * mi); mi *= 0.9990f; }   // the knock is gone in ~25 ms
            const float y = sfx_sin(ph) * pe;
            dry += y; send += y;
            pe *= pdec;
        }
        float echo = 0.0f;
        if (sx.dl) {
            sx.e_acc += send;
            if (++sx.e_k >= 4) {                              // one echo frame every four
                sx.e_k = 0;
                sx.e_prev = sx.e_cur;
                sx.e_cur = sx.dl[(sx.dw - (uint32_t)sx.d_len) & (SFX_DL - 1)];
                sx.dl[sx.dw & (SFX_DL - 1)] = sx.e_acc * 0.25f + sx.e_cur * efb;
                sx.e_acc = 0.0f; sx.dw++;
            }
            echo = sx.e_prev + (sx.e_cur - sx.e_prev) * (float)sx.e_k * 0.25f;
        }
        out[i] = dry + echo * 0.8f;
    }
    sx.rng = rng; sx.b_env = be; sx.b_p = bpit; sx.p_env = pe; sx.m_idx = mi;
    if (sw) {
        sx.lp = lp; sx.bp = bp;
        sx.f *= sx.fmul; sx.amp += sx.ainc;
        if ((sx.n_left -= n) <= 0) { sx.n_left = 0; sx.lp = sx.bp = 0.0f; }
    }
    return true;
}
