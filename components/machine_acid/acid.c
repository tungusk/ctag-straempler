// "Acid" engine — see acid_priv.h
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "cJSON.h"
#include "machine.h"
#include "cvsmooth.h"
#include "audio.h"
#include "clock.h"
#include "acid_priv.h"

static const char *TAG = "acid";
acid_state_t ac;
// The matrix is by ROLE, not by line: the first four entries play the line the
// page has SELECTED, the last four the OTHER one (Arlo 12-10).
const char *const ac_mtx_labels[ACM_N] = { "Sel Cutoff", "Sel Reso", "Sel EnvMod", "Sel Decay",
                                           "Oth Cutoff", "Oth Reso", "Oth EnvMod", "Oth Decay" };
// the four knobs play the SELECTED line (see ac process): K5 cutoff, K6 resonance, K7 env mod, K8 decay (Arlo 12-12: decay to the right)
// ...and the four jack-only CVs push the other line's the same four UP from where its knobs left them (offsets): CV1 cutoff, CV2 resonance, CV3 env mod, CV4 decay
static const int8_t ac_mtx_defaults[ACM_N] = { 4, 5, 6, 7, 0, 1, 2, 3 };
static const uint8_t k_dest_pot[ACM_PER] = { 0, 1, 2, 3 };      // bass303 pot index of each dest
static uint32_t s_rng = 0x3A5C91u;

void ac_new_line(int v) { if (v >= 0 && v < AC_VOICES) ac.regen |= (uint8_t)(1u << v); }

static void ac_generate(int v, bool reseed)
{
    if (reseed) ac.line[v].gen.seed = tb3po_new_seed((uint32_t)esp_timer_get_time() ^ (s_rng += 0x9E3779B9u));
    tb3po_generate(&ac.line[v]);
}

static void acid_stop(void);
uint8_t acid_pad_psram = 0;      // bit v: line v's pad goes to PSRAM. Set by a host before start().

static esp_err_t acid_start(void)
{
    memset(&ac, 0, sizeof(ac));
    for (int v = 0; v < AC_VOICES; v++) {
        // 8BIT: a bare MALLOC_CAP_INTERNAL can hand back IRAM
        ac.v[v] = heap_caps_malloc(sizeof(bass303_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!ac.v[v]) ac.v[v] = heap_caps_malloc(sizeof(bass303_t), MALLOC_CAP_SPIRAM);
        if (!ac.v[v]) { ESP_LOGE(TAG, "no RAM for voice %d", v); acid_stop(); return ESP_ERR_NO_MEM; }   // (acid_stop: what was taken so far goes back)
        bass303_init(ac.v[v]);
        for (int i = 0; i < AC_POTS && i < bass303_nparams(); i++)
            ac.pot[v][i] = ac.applied[v][i] = (uint8_t)bass303_get(ac.v[v], i);
        ac.line[v].len = AC_STEPS;
        ac.line[v].transpose = 24;
        tb3po_defaults(&ac.line[v].gen, v ? 0xACE1u : 0xBEEFu);
        if (v) { ac.line[v].gen.base_oct = 2; ac.line[v].gen.density = 45; }   // B: a sparser line an octave up
        ac_generate(v, false);
    }
    // the pads (pad.h): a line's other voice. Internal RAM for the delay lines if there is room.
    // One block per line (12-31), so a host can say which may live in PSRAM (acid_pad_psram): Groove's line A is
    // the 303, and its unused pad was holding 4.4 KB of internal RAM that the recorder's writer task needs.
    for (int v = 0; v < AC_VOICES; v++) {
        if (!((acid_pad_psram >> v) & 1)) ac.pad[v] = heap_caps_malloc(sizeof(pad_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!ac.pad[v]) ac.pad[v] = heap_caps_malloc(sizeof(pad_t), MALLOC_CAP_SPIRAM);
        if (!ac.pad[v]) { ESP_LOGE(TAG, "no RAM for the pads"); acid_stop(); return ESP_ERR_NO_MEM; }
    }
    acid_pad_psram = 0;                        // one start's worth: the plain Acid machine keeps both in internal RAM
    for (int v = 0; v < AC_VOICES; v++) { pad_init(ac.pad[v]); ac.pbars[v] = 4; ac.penv[v][0] = 70; ac.penv[v][1] = 90; }
    ac.mute[1] = true;                         // one line to start with; B is a Setup row away
    ac.run = true;
    ac.step = -1;
    cvmtx_init(&ac.mtx, ac_mtx_labels, ACM_N, ac_mtx_defaults);
    // THE JACK CVs ON THE OTHER LINE ARE OFFSETS (Arlo 12-12), up to +64 above its knob at full amount. As direct
    // control an unpatched jack sat at zero and, the first time it twitched, took the line's cutoff and
    // resonance to 0: in Groove that was the string line, which went dull and quiet.
    for (int d = ACM_PER; d < ACM_N; d++) { ac.mtx.mode[d] = CVM_OFFSET; ac.mtx.amt[d] = 1.0f; }
    // (12-19, Arlo) the four knobs CATCH, as the drum page's and the mixer's do: a knob takes a pot only once
    // it has been turned and has reached the pot's value. They jumped to the knob on the first move.
    for (int d = 0; d < ACM_PER; d++) cvmtx_set_takeover(&ac.mtx, d, CVM_TK_CATCH);
    ac.mtx.catch_move = true;
    audio_status_set_voices("acid", "");
    ESP_LOGI(TAG, "voice %u bytes x%d", (unsigned)sizeof(bass303_t), AC_VOICES);
    return ESP_OK;
}

static void acid_stop(void)
{
    for (int v = 0; v < AC_VOICES; v++) { bass303_t *b = ac.v[v]; ac.v[v] = NULL; if (b) heap_caps_free(b); }
    for (int v = 0; v < AC_VOICES; v++) { pad_t *p = ac.pad[v]; ac.pad[v] = NULL; if (p) heap_caps_free(p); }
}

// ---- a line's voice: the 303 or the pad, behind the same four calls ----------
const char *const ac_eng_names[AC_ENG_N] = { "303", "Pad", "303 Mod", "Glass" };
static uint8_t s_eng[AC_VOICES];               // the engine the audio task is using (follows ac.eng between blocks)
static inline void v_on(int v, int note, int acc, int slide)
{ if (AC_IS_PAD(s_eng[v])) pad_note_on(ac.pad[v], note, acc, slide); else bass303_note_on(ac.v[v], note, acc, slide); }
static inline void v_off(int v)
{ if (AC_IS_PAD(s_eng[v])) pad_note_off(ac.pad[v]); else bass303_note_off(ac.v[v]); }
static inline void v_all_off(int v) { pad_all_off(ac.pad[v]); bass303_all_off(ac.v[v]); }
// A LINE THAT CHANGES BETWEEN 303 AND PAD FADES THE OLD VOICE OUT (2026-12-13). The audio task simply stopped
// rendering the engine it left, so a ringing string chord (or a 303 note) was cut dead in one sample: Arlo heard
// "a click right at a drop", where Groove's peak borrows the pad line as a second 303, "and another a little
// after" (the pad came back with its old chord and ensemble line still in it). The old engine now plays on for
// 23 ms under a ramp to nothing, and a pad is emptied when the ramp ends.
#define AC_XF 1024
static uint8_t s_old[AC_VOICES];
static int s_xf[AC_VOICES];
static inline void v_render(int v, float *out, int n)
{
    if (AC_IS_PAD(s_eng[v])) { pad_motion(ac.pad[v], n); pad_render(ac.pad[v], out, n); } else bass303_render(ac.v[v], out, n);
    if (s_xf[v] > 0 && n <= 64) {
        float t[64];
        const bool oldpad = AC_IS_PAD(s_old[v]);
        if (oldpad) pad_render(ac.pad[v], t, n); else bass303_render(ac.v[v], t, n);
        for (int i = 0; i < n; i++) { const int left = s_xf[v] - i; if (left > 0) out[i] += t[i] * (float)left * (1.0f / AC_XF); }
        if ((s_xf[v] -= n) <= 0) { s_xf[v] = 0; if (oldpad) pad_silence(ac.pad[v]); }
    }
}

static bool ac_clock_16(double *pos, double *inc)
{
    const clockin_t *c = clock_core();
    float pf = clock_core_pulse_frames(), ppb = clockin_ppb_eff(c);
    if (clock_core_src() == CLK_SRC_OFF || !c->clk.locked || pf < 8.0f || ppb <= 0) return false;
    float fr = (float)c->clk.since / pf;
    if (fr > 1.0f) fr = 1.0f;
    // (2026-12-13: the two double divisions here ran every block, in both sequencers, and a double divide is
    //  software on this CPU. They depend only on the pulse length and pulses per beat, so they are kept until
    //  one of those changes: a pulse at most, never for the internal clock.)
    static float s_pf, s_ppb; static double s_k, s_inc;
    if (pf != s_pf || ppb != s_ppb) { s_pf = pf; s_ppb = ppb; s_k = 4.0 / (double)ppb; s_inc = 4.0 / ((double)pf * (double)ppb); }
    *pos = ((double)(int32_t)(clock_core_pulses() - ac.pulse0) + (double)fr) * s_k;
    *inc = s_inc;
    return true;
}

// A PAD LINE'S OWN SEQUENCE (Arlo 12-10: "not a bendy acid line"). It takes its key
// from the other line when that is a 303 (else from its own Root / Scale rows) and
// plays chords, never the step line:
//   ROOT  the root, its fifth and the octave, held; it moves only when the key does
//   PROG  a slow walk through the scale, a triad on I, VI, IV, V, `pbars` bars each
//         (1, 2, 4, 8: the row reads 1/4 .. 1/32 of the main loop's speed)
// The line's Octave row places it. (LINE = the old behaviour: the step line's notes.)
const char *const ac_ps_names[AC_PS_N] = { "Root", "Prog", "Line" };
// chord `pos` (0..3; Root has only the one) of line v's pad sequence, as it would sound now
void ac_pad_chord(int v, int pos, int n[3])
{
    const int o = 1 - v;
    const tb3po_cfg_t *key = !AC_IS_PAD(ac.eng[o]) ? &ac.line[o].gen : &ac.line[v].gen;
    int base = 24 + 12 * (int)ac.line[v].gen.base_oct + (int)key->root + ac.host_transpose + ac.host_tr[v];
    if (key->root >= 7) base -= 12;                              // G..B sit under, not over
    if (ac.pseq[v] == AC_PS_PROG) {
        static const int8_t k_prog[4] = { 0, 5, 3, 4 };           // degrees of a seven-note scale
        const int cs = tb3po_scale_chords(key->scale), len = tb3po_scale_len(cs);     // (a sparse set borrows its parent scale's chords)
        int d = (k_prog[pos & 3] * len + 3) / 7;
        for (int k = 0; k < 3; k++) n[k] = tb3po_scale_semis(cs, d + 2 * k);
        if (n[0] > 7) for (int k = 0; k < 3; k++) n[k] -= 12;     // the VI goes under the I
        for (int k = 0; k < 3; k++) n[k] += base;
    } else { n[0] = base; n[1] = base + 7; n[2] = base + 12; }
}
// where the pad sequence is: the chord playing (0..3), and how far through it (*at of *of 16ths)
int ac_pad_pos(int v, int *at, int *of)
{
    const uint32_t i16 = ac.idx16;
    if (ac.pseq[v] != AC_PS_PROG) { if (at) *at = (int)(i16 & 15u); if (of) *of = 16; return 0; }
    const uint32_t bars = ac.pbars[v] ? ac.pbars[v] : 4, bar = i16 >> 4;
    if (at) *at = (int)((bar % bars) * 16u + (i16 & 15u));
    if (of) *of = (int)(bars * 16u);
    return (int)((bar / bars) & 3u);
}
static int32_t s_pchord[AC_VOICES];            // what is being held (a hash; 0 = nothing)
static void ac_pad_seq(int v, int step)
{
    if (ac.mute[v] || ac.silent || (ac.host_mute & (1u << v))) {
        if (ac.sounding[v]) v_off(v);
        ac.sounding[v] = false; s_pchord[v] = 0;
        return;
    }
    if (step != 0 && ac.sounding[v]) return;                     // chords change on the bar
    int n[3];
    const int pos = ac_pad_pos(v, NULL, NULL);
    ac_pad_chord(v, pos, n);
    const int32_t h = 1 + n[0] + (n[1] << 8) + (n[2] << 16);
    if (h == s_pchord[v] && ac.sounding[v]) return;
    pad_chord(ac.pad[v], n, 3, pos == 0);
    s_pchord[v] = h; ac.sounding[v] = true; ac.off_in[v] = 0; ac.prev_slide[v] = false;
}

// one step of one line, the 303's way (after X0X's sequencer): a rest releases;
// a note retriggers, or glides when the step before it carried a slide; a slide
// or a following tie holds the gate through, anything else lets it fall half
// way through the step.
static void ac_fire(int v, int step)
{
    const bpart_t *bp = &ac.line[v];
    const bstep_t *st = &bp->step[step];
    if (AC_IS_PAD(s_eng[v]) && ac.pseq[v] != AC_PS_LINE) { ac_pad_seq(v, step); return; }
    int gate = bstep_gate(st);
    if (ac.mute[v] || ac.silent || (ac.host_mute & (1u << v))) gate = G_REST;
    else if (!AC_IS_PAD(s_eng[v])) {
        // a FILL: the last beat or two are 16ths around the line's first note
        if (ac.host_fill && !(ac.host_loop_n && ((ac.host_loop_mask >> v) & 1)) && step >= 16 - 4 * (ac.host_fill > 1 ? 2 : 1)) {
            static const int8_t k_f[4][8] = {
                { 0, 0, 0, 12, 0, 0, 12, 12 }, { 0, 12, 0, 12, 0, 12, 7, 12 },
                { 0, 0, 7, 7, 12, 12, 19, 24 }, { 12, 0, 0, 12, 0, 12, 12, 24 } };
            int base = 48;
            for (int s = 0; s < bp->len; s++) if (bstep_gate(&bp->step[s]) == G_NOTE) { base = bp->step[s].note; break; }
            const int note = base + k_f[ac.host_fill_var & 3][step - 8] + (int)bp->transpose - 24 + ac.host_transpose + ac.host_tr[v];
            v_on(v, note, (step & 1) || step == 15, false);
            ac.sounding[v] = true; ac.prev_slide[v] = false;
            ac.off_in[v] = ac.step_frames > 2 ? ac.step_frames / 2 : 1;
            return;
        }
        // OFF-BEAT CHANCE: which notes are the "maybe" ones is fixed by the line (its seed), whether one plays is not
        if (gate == G_NOTE && (step & 3) && ac.drop[v]) {
            const uint32_t h = (bp->gen.seed ^ ((uint32_t)step * 0x9E3779B1u)) * 2654435761u;
            if ((h >> 28) < 9) {
                static uint32_t r = 0x51F15EEDu;
                r = r * 1664525u + 1013904223u;
                if ((r >> 16) % 100u < ac.drop[v]) gate = G_REST;
            }
        }
        // A HOST'S DENSITY PUSH: which steps go first (or come in first) is fixed by the line's seed, so a slow
        // CV thins and fills the SAME line. The one stays until the very end; an added step plays the root.
        gate = ac_dens_gate(v, step, gate);
    }
    if (gate == G_REST) {
        if (ac.sounding[v]) v_off(v);
        ac.sounding[v] = false; ac.prev_slide[v] = false; ac.off_in[v] = 0;
        return;
    }
    if (gate == G_NOTE || !ac.sounding[v]) {
        int note = (int)st->note + (int)bp->transpose - 24 + ac.host_transpose + ac.host_tr[v];
        v_on(v, note, (st->flags & BS_ACCENT) != 0, ac.sounding[v] && ac.prev_slide[v]);
    }
    ac.sounding[v] = true;
    ac.prev_slide[v] = (st->flags & BS_SLIDE) != 0;
    bool hold = (st->flags & BS_SLIDE) || bstep_gate(&bp->step[(step + 1) % bp->len]) == G_TIE;
    ac.off_in[v] = hold ? 0 : (ac.step_frames > 2 ? ac.step_frames / 2 : 1);
}

// One block of both lines into mix (float, int16 scale, mono). tr1: TR1 is this
// engine's run/stop. knobs: the panel knobs belong to it this block.
MACHINE_HOT void ac_engine_block(float *mix, const machine_io_t *io, bool tr1, bool knobs)
{
    enum { N = MACHINE_BLOCK / 2 };
    memset(mix, 0, N * sizeof(float));
    if (!ac.v[0] || !ac.v[1]) return;

    if (ac.regen) {                                  // a new line asked for by the UI
        uint8_t r = ac.regen; ac.regen = 0;
        for (int v = 0; v < AC_VOICES; v++) if (r & (1u << v)) ac_generate(v, true);
        if (r & ~ac.regen_quiet) machine_state_dirty();
        ac.regen_quiet = 0;
    }

    // a line changed voice (Setup, a preset): both let go, the new one takes the next note
    for (int v = 0; v < AC_VOICES; v++) {
        const uint8_t e = ac.eng[v] < AC_ENG_N ? ac.eng[v] : AC_ENG_303;
        static uint8_t s_ps[AC_VOICES];
        if (e != s_eng[v] || ac.pseq[v] != s_ps[v]) {
            v_all_off(v); ac.sounding[v] = false; ac.off_in[v] = 0;
            if (AC_IS_PAD(e) != AC_IS_PAD(s_eng[v])) {
                if (s_xf[v] > 0 && AC_IS_PAD(s_old[v])) pad_silence(ac.pad[v]);       // switched back inside a fade: the pad starts clean
                s_old[v] = s_eng[v]; s_xf[v] = AC_XF;
            }
            s_eng[v] = e; s_ps[v] = ac.pseq[v];
        }
    }

    // knobs + CV through the shared matrix, then the pots that moved go to the voices
    // CONTROL RATE: every 4th block (~345 Hz) — see beats.c
    static uint8_t s_ctl;
    if ((s_ctl++ & 3) == 0) {
    static cvmed_t s_med[8];
    int cvm[8];
    for (int k = 0; k < 8; k++) cvm[k] = cvmed_step(&s_med[k], io->cv[k]);
    { int cs = clock_core_src(); ac.mtx.skip_src = (cs >= 0 && cs <= 7) ? (int8_t)cs : -1; }
    // HELD while another engine has the panel: the capture follows the knob, so
    // coming back arms each one where it sits
    for (int d = 0; d < ACM_N; d++) { const int sc = cvmtx_src(&ac.mtx, d); cvmtx_hold(&ac.mtx, d, !knobs || (sc >= 0 && ((ac.host_borrow >> sc) & 1))); }
    // THE KNOBS FOLLOW THE SELECTED LINE, and the last four entries the other one.
    // Changing line re-arms them all, so a knob or CV takes a line's pot over only
    // once it moves (no jump).
    { static int8_t s_sel = -1;
      if (s_sel != (int8_t)ac.sel) { s_sel = (int8_t)ac.sel; cvmtx_rearm(&ac.mtx); } }
    for (int d = 0; d < ACM_PER; d++) cvmtx_set_base(&ac.mtx, d, (float)ac.pot[ac.sel][k_dest_pot[d]] / 127.0f);   // what a knob has to reach
    cvmtx_track(&ac.mtx, cvm);
    for (int v = 0; v < AC_VOICES; v++) {
        int eff[AC_POTS];
        for (int i = 0; i < AC_POTS; i++) eff[i] = ac.pot[v][i];
        for (int d = 0; d < ACM_PER; d++) {
            int md = (v == ac.sel ? 0 : ACM_PER) + d, pi = k_dest_pot[d];
            float k;
            // (under Groove the jacks belong to Groove's matrix: CV1 used to transpose line A AND open line B's filter,
            //  with no page to see it on, 12-23)
            const bool off = ac.host_no_oth && md >= ACM_PER;
            if (!off && cvmtx_abs(&ac.mtx, md, &k)) {
                ac.pot[v][pi] = (uint8_t)(k * 127.0f + 0.5f);
                int e = ac.pot[v][pi] + ac.ext_off[v][d];
                eff[pi] = e < 0 ? 0 : e > 127 ? 127 : e;
            } else {
                int e = eff[pi] + (off ? 0 : (int)(cvmtx_val(&ac.mtx, cvm, md) * 64.0f)) + ac.ext_off[v][d];
                eff[pi] = e < 0 ? 0 : e > 127 ? 127 : e;
            }
        }
        if (ac.eng[v] == AC_ENG_MOD) {             // the modded 303: these four pots are the mod, whatever Setup shows
            eff[5] = 1;                            // Wave: square
            eff[4] = 127;                          // Accent: all the way
            // (no forced Drive: with it the line cost 100 us more and the loop ran late, 12-11)
            eff[10] = 52;                          // Slide: long
            eff[11] = 46;                          // Accent decay: long
        }
        ac.pad[v]->wave = ac.eng[v] == AC_ENG_GLASS;
        for (int d = 0; d < ACM_PER; d++) pad_set(ac.pad[v], d, eff[k_dest_pot[d]]);      // Cutoff, Reso, EnvMod = motion, Decay = spread
        pad_set_env(ac.pad[v], ac.penv[v][0], ac.penv[v][1]);
        for (int i = 0; i < AC_POTS && i < bass303_nparams(); i++)
            if (eff[i] != ac.applied[v][i]) { bass303_set(ac.v[v], i, eff[i]); ac.applied[v][i] = (uint8_t)eff[i]; }
    }
    }

    // TR1 = run / stop, TR2 = a new line for the selected voice
    static uint8_t prev_trig = 0x03;
    uint8_t pressed = prev_trig & (~io->trig_level) & 0x03;
    prev_trig = io->trig_level;
    for (int v = 0; v < AC_VOICES; v++) bass303_set_lite(ac.v[v], ac.lite);
    static bool was_run = true;
    if (tr1 && (pressed & 1)) ac.run = !ac.run;
    if (was_run != ac.run) {                         // TR1, a Setup row or a host
        was_run = ac.run; ac.have_idx = false;
        if (!ac.run) { ac.step = -1; for (int v = 0; v < AC_VOICES; v++) { v_all_off(v); ac.sounding[v] = false; ac.off_in[v] = 0; } }
    }
    if ((pressed & 2) && !ac.host_tr2_off) ac.regen |= (uint8_t)(1u << (ac.sel & 1));

    float tmp[N];
    // (static: the audio task's stack is small, and 12-20 it OVERFLOWED on the unit under Groove; one caller only)
    static int8_t ev[N];                             // step to fire at frame f, -1 = none
    static int8_t evl[N];                                      // ...and the step a LOOPED line plays there (a host's loop)
    static int s_sub_left, s_sub_wait, s_sub_per;    // a host's sub-step loop: retriggers inside the step
    int subf = -1;                                   // the frame of a retrigger in this block (looped lines only)
    for (int f = 0; f < N; f++) ev[f] = -1;
    double pos, inc;
    if (ac.run && ac_clock_16(&pos, &inc)) {
        { static double s_for; static int s_sf; if (inc != s_for) { s_for = inc; s_sf = (int)(1.0 / inc); } ac.step_frames = s_sf; }
        if (!ac.have_idx) ac.host_idx_off = 0;
        pos += (double)ac.host_idx_off;               // (a host's "stays" loop release moved the bar: beats.c)
        if (!ac.have_idx) {
            if (ac.rebar) {                              // a restart: let go of what is held, and the step under the press plays now
                for (int v = 0; v < AC_VOICES; v++) { v_all_off(v); ac.sounding[v] = false; ac.off_in[v] = 0; }
                ac.last_idx = (int64_t)floor(pos) - (pos >= 0.0 && pos < 0.3 ? 1 : 0);      // (beats.c BT_LATE_16)
            } else ac.last_idx = (int64_t)floor(pos) - (pos - floor(pos) < 0.02 ? 1 : 0);
            ac.rebar = 0; ac.have_idx = true;
        }
        const double sw = (double)ac.swing * 0.005;      // an off 16th waits `sw` of a step
        // doubles are SOFTWARE on this CPU (~150 us a block for this loop): look at
        // the block's last frame first, and search frame by frame only when a step
        // boundary falls inside the block
        bool search = true;
        {   double qe = pos + inc * (double)(N - 1), fe = floor(qe);
            int64_t ie = (int64_t)fe;
            if ((ie & 1) && qe - fe < sw) ie--;
            if (ie == ac.last_idx) search = false; }
        for (int f = 0; search && f < N; f++) {
            double q = pos + inc * (double)f, fl = floor(q);
            int64_t idx = (int64_t)fl;
            if ((idx & 1) && q - fl < sw) idx--;
            if (idx == ac.last_idx) continue;
            if (idx < ac.last_idx && ac.last_idx - idx < 8) continue;
            ac.last_idx = idx;
            ev[f] = (int)(((idx % AC_STEPS) + AC_STEPS) % AC_STEPS);
            evl[f] = ev[f];
            if (ac.host_loop_n) {                       // a host's loop: the held lines read a window of steps
                int64_t k = (idx - ac.host_loop_i0) % ac.host_loop_n; if (k < 0) k += ac.host_loop_n;
                evl[f] = (ac.host_loop_s0 + (int)k) & (AC_STEPS - 1);
            }
            s_sub_left = 0;
            if (ac.host_loop_n == 1 && ac.host_loop_sub > 1) {
                s_sub_per = ac.step_frames / ac.host_loop_sub; s_sub_left = ac.host_loop_sub - 1; s_sub_wait = f + s_sub_per;
            }
        }
        ac.idx16 = (uint32_t)ac.last_idx;
        if (s_sub_left && (ac.host_loop_n != 1 || ac.host_loop_sub < 2 || s_sub_per < N)) s_sub_left = 0;
        if (s_sub_left) {
            if (s_sub_wait < N) {
                if (ev[s_sub_wait] < 0) { subf = s_sub_wait; ev[subf] = (int)(((ac.last_idx % AC_STEPS) + AC_STEPS) % AC_STEPS); evl[subf] = ac.host_loop_s0 & (AC_STEPS - 1); }
                s_sub_left--; s_sub_wait += s_sub_per;
            }
            s_sub_wait -= N;
        }
    } else if (ac.have_idx) {                        // the clock went away: let go of held notes
        ac.have_idx = false;
        for (int v = 0; v < AC_VOICES; v++) { if (ac.sounding[v]) v_off(v); ac.sounding[v] = false; ac.off_in[v] = 0; }
    }

    for (int v = 0; v < AC_VOICES; v++) {
        // a muted line costs nothing once its last note has rung out (~1 s)
        static int s_quiet[AC_VOICES];
        if ((ac.mute[v] || ac.silent || (ac.host_mute & (1u << v))) && !ac.sounding[v]) { if (s_quiet[v] < 20000) s_quiet[v]++; } else s_quiet[v] = 0;
        if (s_quiet[v] >= (AC_IS_PAD(s_eng[v]) ? 20000 : 700)) {       // (the pad's release can run 15 s)
            if (v == 0) for (int f = 0; f < N; f++) if (ev[f] >= 0) ac.step = ev[f];
            continue;
        }
        int done = 0;
        for (int f = 0; f < N; f++) {
            if (ev[f] >= 0 && !(f == subf && !((ac.host_loop_mask >> v) & 1))) {
                if (f > done) { v_render(v, tmp + done, f - done); done = f; }
                const int sv = (ac.host_loop_n && ((ac.host_loop_mask >> v) & 1)) ? evl[f] : ev[f];
                ac_fire(v, sv);
                if (v == 0) ac.step = sv;
            } else if (ac.off_in[v] > 0 && --ac.off_in[v] == 0) {      // the gate falls after this frame
                v_render(v, tmp + done, f + 1 - done); done = f + 1;
                v_off(v); ac.sounding[v] = false;
            }
        }
        if (done < N) v_render(v, tmp + done, N - done);
        { const float g = ac.host_gain_on ? ac.host_gain[v] : 1.0f;
          for (int f = 0; f < N; f++) mix[f] += tmp[f] * g; }
    }

    float pk = 0.0f;
    for (int f = 0; f < N; f++) {
        float a = mix[f] * 32767.0f, m = a < 0 ? -a : a;
        if (m > pk) pk = m;
        mix[f] = a;
    }
    ac.peak = pk * (1.0f / 32767.0f);
}

static void acid_process(int32_t out[MACHINE_BLOCK], const int32_t in[MACHINE_BLOCK], const machine_io_t *io)
{
    (void)in;
    enum { N = MACHINE_BLOCK / 2 };
    float mix[N];
    ac_engine_block(mix, io, true, true);
    for (int f = 0; f < N; f++) {
        float a = mix[f];
        if (a > 32767.0f) a = 32767.0f; else if (a < -32768.0f) a = -32768.0f;
        out[f * 2] = out[f * 2 + 1] = (int32_t)a * 65536;
    }
}

// ---- preset ---------------------------------------------------------------
static cJSON *acid_preset_save(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON *ls = cJSON_AddArrayToObject(o, "lines");
    for (int v = 0; v < AC_VOICES; v++) {
        const tb3po_cfg_t *g = &ac.line[v].gen;
        cJSON *l = cJSON_CreateObject();
        int p[AC_POTS];
        for (int i = 0; i < AC_POTS; i++) p[i] = ac.pot[v][i];
        cJSON_AddItemToObject(l, "pots", cJSON_CreateIntArray(p, bass303_nparams() < AC_POTS ? bass303_nparams() : AC_POTS));
        cJSON_AddNumberToObject(l, "seed", (double)g->seed);
        cJSON_AddNumberToObject(l, "dens", g->density);
        cJSON_AddNumberToObject(l, "acc", g->accent);
        cJSON_AddNumberToObject(l, "sld", g->slide);
        cJSON_AddNumberToObject(l, "oct", g->oct_range);
        cJSON_AddNumberToObject(l, "root", g->root);
        cJSON_AddNumberToObject(l, "scale", g->scale);
        cJSON_AddNumberToObject(l, "base", g->base_oct);
        cJSON_AddBoolToObject(l, "mute", ac.mute[v]);
        cJSON_AddNumberToObject(l, "eng", ac.eng[v]);
        cJSON_AddNumberToObject(l, "pseq", ac.pseq[v]);
        cJSON_AddNumberToObject(l, "pbar", ac.pbars[v]);
        cJSON_AddNumberToObject(l, "drop", ac.drop[v]);
        cJSON_AddNumberToObject(l, "patk", ac.penv[v][0]);
        cJSON_AddNumberToObject(l, "prel", ac.penv[v][1]);
        cJSON_AddItemToArray(ls, l);
    }
    cJSON_AddNumberToObject(o, "swing", ac.swing);
    cJSON_AddBoolToObject(o, "run", ac.run);
    cvmtx_save(&ac.mtx, o);
    return o;
}

static int ac_num(const cJSON *o, const char *k, int cur, int lo, int hi)
{
    const cJSON *j = cJSON_GetObjectItemCaseSensitive(o, k);
    if (!cJSON_IsNumber(j)) return cur;
    return j->valueint < lo ? lo : j->valueint > hi ? hi : j->valueint;
}

static void acid_preset_load(const cJSON *node)
{
    if (!node) return;
    const cJSON *ls = cJSON_GetObjectItemCaseSensitive(node, "lines"), *l, *j;
    int v = 0;
    if (cJSON_IsArray(ls)) cJSON_ArrayForEach(l, ls) {
        if (v >= AC_VOICES) break;
        tb3po_cfg_t *g = &ac.line[v].gen;
        const tb3po_cfg_t g0 = *g;
        if ((j = cJSON_GetObjectItemCaseSensitive(l, "pots")) && cJSON_IsArray(j)) {
            int i = 0; const cJSON *e;
            cJSON_ArrayForEach(e, j) {
                const x0x_param_t *p = bass303_param(i);
                if (p && i < AC_POTS && cJSON_IsNumber(e)) ac.pot[v][i] = (uint8_t)(e->valueint < 0 ? 0 : e->valueint > p->max ? p->max : e->valueint);
                i++;
            }
        }
        if ((j = cJSON_GetObjectItemCaseSensitive(l, "seed")) && cJSON_IsNumber(j)) g->seed = (uint32_t)j->valuedouble;
        g->density = (uint8_t)ac_num(l, "dens", g->density, 0, 100);
        g->accent = (uint8_t)ac_num(l, "acc", g->accent, 0, 100);
        g->slide = (uint8_t)ac_num(l, "sld", g->slide, 0, 100);
        g->oct_range = (uint8_t)ac_num(l, "oct", g->oct_range, 1, 3);
        g->root = (uint8_t)ac_num(l, "root", g->root, 0, 11);
        g->scale = (uint8_t)ac_num(l, "scale", g->scale, 0, TB3PO_NSCALES - 1);
        g->base_oct = (uint8_t)ac_num(l, "base", g->base_oct, 0, 4);
        if ((j = cJSON_GetObjectItemCaseSensitive(l, "mute")) && cJSON_IsBool(j)) ac.mute[v] = cJSON_IsTrue(j);
        ac.eng[v] = (uint8_t)ac_num(l, "eng", ac.eng[v], 0, AC_ENG_N - 1);
        ac.pseq[v] = (uint8_t)ac_num(l, "pseq", ac.pseq[v], 0, AC_PS_N - 1);
        ac.pbars[v] = (uint8_t)ac_num(l, "pbar", ac.pbars[v], 1, 8);
        ac.drop[v] = (uint8_t)ac_num(l, "drop", ac.drop[v], 0, 100);
        // (a preset from before 12-13 kept a pad's attack and release in the EnvMod and Decay pots: they move over once)
        if (!cJSON_GetObjectItemCaseSensitive(l, "patk") && cJSON_GetObjectItemCaseSensitive(l, "pots") && cJSON_GetObjectItemCaseSensitive(l, "eng")) {
            ac.penv[v][0] = ac.pot[v][2]; ac.penv[v][1] = ac.pot[v][3];
        }
        ac.penv[v][0] = (uint8_t)ac_num(l, "patk", ac.penv[v][0], 0, 127);
        ac.penv[v][1] = (uint8_t)ac_num(l, "prel", ac.penv[v][1], 0, 127);
        // (only when its generator settings changed: a body naming one line's mute or voice, or the web card's
        // empty entry for the other line, must not write over a line edited by hand - 12-13)
        if (memcmp(&g0, g, sizeof(g0)) != 0) tb3po_generate(&ac.line[v]);
        v++;
    }
    ac.swing = (uint8_t)ac_num(node, "swing", ac.swing, 0, 100);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "run")) && cJSON_IsBool(j)) ac.run = cJSON_IsTrue(j);
    cvmtx_load(&ac.mtx, node);
    cvmtx_rearm(&ac.mtx);
}

extern const machine_ui_t acid_menu_ui;

static int ac_inputs(machine_input_t *o, int max)
{
    int n = 0;
    MI_ADD(mi("run / stop", 8));
    MI_ADD(mi("new line", 9));
    return n;
}

const machine_t machine_acid = {
    .name = "Acid",
    .start = acid_start,
    .stop = acid_stop,
    .process = acid_process,
    .preset_save = acid_preset_save,
    .preset_load = acid_preset_load,
    .inputs = ac_inputs,
    .ui = &acid_menu_ui,
};
