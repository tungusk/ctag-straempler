// PAD: see pad.h
#include <string.h>
#include "pad.h"
#include "fastmath.h"

#define PAD_SR 44100.0f
#define PAD_PH_PER_HZ (4294967296.0f / PAD_SR)
#define PAD_LEVEL 0.055f            // per saw; a three-note chord lands near a 303 line's level

const char *pad_pot_name(int which)
{
    static const char *const k[4] = { "Cutoff", "Reso", "Motion", "Spread" };
    return which >= 0 && which < 4 ? k[which] : "";
}

static void pad_filter(pad_t *p, float fc);
static inline float pad_lfo(uint32_t ph);
static void pad_tune(pad_t *p, int v, int note);

static void pad_coefs(pad_t *p)
{
    // cutoff 150 Hz .. 8 kHz
    pad_filter(p, 150.0f * fm_exp2f((float)p->pot[0] * (5.75f / 127.0f)));
    // attack 2 ms .. 1.5 s, release 30 ms .. 6 s (time constants)
    const float ta = 0.002f * fm_exp2f((float)p->atk_v * (9.5f / 127.0f));
    const float tr = 0.030f * fm_exp2f((float)p->rel_v * (7.6f / 127.0f));
    p->atk = 1.0f / (1.0f + ta * PAD_SR);
    p->rel = 1.0f / (1.0f + tr * PAD_SR);
}

// the lowpass at fc; g = tan(pi fc / sr) by its series (good to 8 kHz)
static void pad_filter(pad_t *p, float fc)
{
    const float w = 3.14159265f * fc / PAD_SR;
    const float g = w * (1.0f + w * w * (1.0f / 3.0f));
    p->kq = 1.4f - 1.25f * (float)p->pot[1] * (1.0f / 127.0f);          // 1/Q: 1.4 .. 0.15
    p->a1 = 1.0f / (1.0f + g * (g + p->kq));
    p->a2 = g * p->a1;
    p->a3 = g * p->a2;
}

// MOTION: a slow sine on the cutoff, 0.05 Hz and no depth at zero up to 0.6 Hz over two octaves each way.
// Once a block (the coefficients are cheap: one exp2, one divide).
void pad_motion(pad_t *p, int n)
{
    if (!p->pot[2] || p->idle >= PAD_DL * 2) return;
    const float k = (float)p->pot[2] * (1.0f / 127.0f);
    p->mph += (uint32_t)(0.05f * fm_exp2f(k * 3.6f) * PAD_PH_PER_HZ) * (uint32_t)n;
    float fc = 150.0f * fm_exp2f((float)p->pot[0] * (5.75f / 127.0f) + 2.0f * k * pad_lfo(p->mph));
    pad_filter(p, fc < 80.0f ? 80.0f : fc > 9000.0f ? 9000.0f : fc);
}

void pad_set_env(pad_t *p, int attack, int release)
{
    attack = attack < 0 ? 0 : attack > 127 ? 127 : attack;
    release = release < 0 ? 0 : release > 127 ? 127 : release;
    if (p->atk_v == attack && p->rel_v == release) return;
    p->atk_v = (uint8_t)attack; p->rel_v = (uint8_t)release;
    pad_coefs(p);
}

void pad_init(pad_t *p)
{
    memset(p, 0, sizeof(*p));
    p->held = -1;
    p->pot[0] = 80; p->pot[1] = 20; p->pot[2] = 0; p->pot[3] = 63;
    p->atk_v = 70; p->rel_v = 90;
    for (int v = 0; v < PAD_VOICES; v++) { p->note[v] = -1; p->inc[v][0] = p->inc[v][1] = 1u << 20; p->rinc[v][0] = p->rinc[v][1] = 1.0f / (float)(1u << 20); }
    p->tap[0] = p->tap[1] = p->tap[2] = 300.0f;
    p->idle = PAD_DL * 2;
    pad_coefs(p);
}

void pad_set(pad_t *p, int which, int value)
{
    if (which < 0 || which > 3) return;
    value = value < 0 ? 0 : value > 127 ? 127 : value;
    if (p->pot[which] == value) return;
    p->pot[which] = (uint8_t)value;
    if (which == 3) { for (int v = 0; v < PAD_VOICES; v++) if (p->note[v] >= 0) pad_tune(p, v, p->note[v]); }   // SPREAD: the notes that are sounding move too
    else pad_coefs(p);
}

static void pad_tune(pad_t *p, int v, int note)
{
    // an octave above the line (a 303 line sits in the bass), the pair SPREAD apart: +-1.4 cents at zero,
    // +-6 at the middle (what it always was), +-27 at full
    const float hz = 440.0f * fm_exp2f((float)(note + 12 - 69) * (1.0f / 12.0f));
    const float d = 0.0008f * fm_exp2f((float)p->pot[3] * (4.3f / 127.0f));
    // (GLASS: the second oscillator is the modulator, an octave up and a hair sharp so the tone slowly turns)
    const float a = hz * (p->wave ? 1.0f : 1.0f + d) * PAD_PH_PER_HZ, b = hz * (p->wave ? 2.0f + d * 0.86f : 1.0f - d) * PAD_PH_PER_HZ;
    p->inc[v][0] = (uint32_t)a; p->inc[v][1] = (uint32_t)b;
    p->rinc[v][0] = 1.0f / a;   p->rinc[v][1] = 1.0f / b;
    p->note[v] = (int8_t)note;
}

void pad_note_on(pad_t *p, int note, int accent, int slide)
{
    note = note < 0 ? 0 : note > 108 ? 108 : note;
    int v = -1;
    if (slide && p->held >= 0) v = p->held;                         // a slide retunes the held voice
    else {
        pad_note_off(p);                                            // the line is monophonic: the last note lets go
        for (int i = 0; i < PAD_VOICES; i++) if (p->note[i] == note) v = i;      // the same pitch again: its own voice
        if (v < 0) { v = 0; for (int i = 1; i < PAD_VOICES; i++) if (p->env[i] < p->env[v]) v = i; }   // else the quietest
    }
    pad_tune(p, v, note);
    p->tgt[v] = accent ? 1.0f : 0.7f;
    p->lvl[v] = 0.0f;
    p->held = v;
    p->idle = 0;
}

// A 303 line's gates are half a step long, far shorter than a pad's attack: a
// note that lets go keeps swelling to its level and only then fades (pad_render).
void pad_chord(pad_t *p, const int *notes, int n, int accent)
{
    uint8_t keep = 0;
    if (n > 3) n = 3;
    if (p->held >= 0) { p->lvl[p->held] = p->tgt[p->held]; p->held = -1; }
    for (int k = 0; k < n; k++) {
        const int note = notes[k] < 0 ? 0 : notes[k] > 108 ? 108 : notes[k];
        int v = -1;
        for (int i = 0; i < PAD_VOICES; i++) if ((p->chord & (1u << i)) && p->note[i] == note && !(keep & (1u << i))) v = i;   // already sounding: stays
        if (v < 0) {
            for (int i = 0; i < PAD_VOICES; i++) {
                if ((p->chord | keep) & (1u << i)) continue;
                if (v < 0 || p->env[i] < p->env[v]) v = i;
            }
            if (v < 0) continue;
            pad_tune(p, v, note);
        }
        p->tgt[v] = accent ? 1.0f : 0.7f; p->lvl[v] = 0.0f;
        keep |= (uint8_t)(1u << v);
    }
    for (int i = 0; i < PAD_VOICES; i++) if ((p->chord & (1u << i)) && !(keep & (1u << i))) { p->tgt[i] = 0.0f; p->lvl[i] = 0.0f; }
    p->chord = keep;
    p->idle = 0;
}

void pad_note_off(pad_t *p)
{
    for (int i = 0; i < PAD_VOICES; i++) if (p->chord & (1u << i)) { p->tgt[i] = 0.0f; p->lvl[i] = 0.0f; }
    p->chord = 0;
    if (p->held >= 0) p->lvl[p->held] = p->tgt[p->held];
    p->held = -1;
}

void pad_all_off(pad_t *p)
{
    for (int v = 0; v < PAD_VOICES; v++) { p->tgt[v] = 0.0f; p->lvl[v] = 0.0f; }
    p->held = -1; p->chord = 0;
}

void pad_silence(pad_t *p)
{
    for (int v = 0; v < PAD_VOICES; v++) { p->env[v] = p->tgt[v] = p->lvl[v] = 0.0f; }
    p->held = -1; p->chord = 0;
    p->ic1 = p->ic2 = 0.0f;
    memset(p->dl, 0, sizeof(p->dl));
    p->idle = PAD_DL * 2;
}

// a sine-ish LFO from a phase: parabola, -1..1
static inline float pad_lfo(uint32_t ph)
{
    const float x = (float)(int32_t)ph * (1.0f / 2147483648.0f);    // -1..1
    return 4.0f * x * (1.0f - (x < 0.0f ? -x : x));
}

// a saw with its step smoothed over the frame it falls in (polyBLEP)
static inline float pad_saw(uint32_t ph, uint32_t inc, float rinc)
{
    float s = (float)(int32_t)ph * (1.0f / 2147483648.0f);          // -1..1, the step at ph = 2^31
    const uint32_t q = ph + 0x80000000u;                            // distance past the step
    if (q < inc) { const float x = (float)q * rinc; s -= x + x - x * x - 1.0f; }
    else if (q > 0u - inc) { const float x = -(float)(0u - q) * rinc; s -= x * x + x + x + 1.0f; }
    return s;
}

void pad_render(pad_t *p, float *out, int n)
{
    int live = 0;
    for (int v = 0; v < PAD_VOICES; v++) {
        if (p->lvl[v] > 0.0f && p->env[v] >= p->lvl[v] * 0.85f) { p->tgt[v] = 0.0f; p->lvl[v] = 0.0f; }   // swelled: now it fades
        if (p->tgt[v] == 0.0f && p->env[v] < 1e-4f) p->env[v] = 0.0f; else live++;
    }
    if (!live) {
        if (p->idle >= PAD_DL * 2) { memset(out, 0, sizeof(float) * (size_t)n); return; }
        p->idle += n;
        if (p->idle >= PAD_DL * 2) { p->ic1 = p->ic2 = 0.0f; memset(p->dl, 0, sizeof(p->dl)); }   // nothing left: no denormal tails
    } else p->idle = 0;

    for (int i = 0; i < n; i++) out[i] = 0.0f;
    for (int v = 0; v < PAD_VOICES; v++) {
        float e = p->env[v];
        const float t = p->tgt[v];
        if (e == 0.0f && t == 0.0f) continue;
        const float c = t > e ? p->atk : p->rel;
        uint32_t pa = p->ph[v][0], pb = p->ph[v][1];
        const uint32_t ia = p->inc[v][0], ib = p->inc[v][1];
        const float ra = p->rinc[v][0], rb = p->rinc[v][1];
        if (p->wave) {                               // GLASS: phase modulation, deeper as the note swells
            for (int i = 0; i < n; i++) {
                e += (t - e) * c;
                pa += ia; pb += ib;
                const float mod = pad_lfo(pb) * (0.25f + 1.1f * e);                 // radians
                out[i] += pad_lfo(pa + (uint32_t)(int32_t)(mod * 683565275.0f)) * e * 2.0f;
            }
        } else
        for (int i = 0; i < n; i++) {
            e += (t - e) * c;
            pa += ia; pb += ib;
            out[i] += (pad_saw(pa, ia, ra) + pad_saw(pb, ib, rb)) * e;
        }
        p->ph[v][0] = pa; p->ph[v][1] = pb; p->env[v] = e;
    }

    // the ensemble: three taps around 7 ms, moved by a slow (0.63 Hz) and a fast
    // (6.1 Hz) LFO, each tap a third of a turn on from the last. Tap positions
    // are worked out once a block and ramped.
    p->lfo_slow += (uint32_t)(0.63f * PAD_PH_PER_HZ) * (uint32_t)n;
    p->lfo_fast += (uint32_t)(6.1f * PAD_PH_PER_HZ) * (uint32_t)n;
    float d0[3], dd[3];
    for (int k = 0; k < 3; k++) {
        const uint32_t off = (uint32_t)k * 0x55555555u;
        const float to = 310.0f + 110.0f * pad_lfo(p->lfo_slow + off) + 9.0f * pad_lfo(p->lfo_fast + off);
        d0[k] = p->tap[k]; dd[k] = (to - p->tap[k]) / (float)n; p->tap[k] = to;
    }
    float ic1 = p->ic1, ic2 = p->ic2;
    const float a1 = p->a1, a2 = p->a2, a3 = p->a3;
    uint32_t w = p->w;
    for (int i = 0; i < n; i++) {
        const float v3 = out[i] * PAD_LEVEL - ic2;
        const float v1 = a1 * ic1 + a2 * v3;
        const float v2 = ic2 + a2 * ic1 + a3 * v3;
        ic1 = v1 + v1 - ic1; ic2 = v2 + v2 - ic2;
        p->dl[w & (PAD_DL - 1)] = v2;
        float wet = 0.0f;
        for (int k = 0; k < 3; k++) {
            const float d = d0[k] + dd[k] * (float)i;
            const int di = (int)d;
            const float fr = d - (float)di;
            const float x0 = p->dl[(w - (uint32_t)di) & (PAD_DL - 1)], x1 = p->dl[(w - (uint32_t)di - 1u) & (PAD_DL - 1)];
            wet += x0 + (x1 - x0) * fr;
        }
        out[i] = v2 * 0.45f + wet * 0.40f;
        w++;
    }
    p->w = w; p->ic1 = ic1; p->ic2 = ic2;
}
