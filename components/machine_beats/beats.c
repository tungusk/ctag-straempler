// "Beats" engine — see beats_priv.h
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "cJSON.h"
#include "machine.h"
#include "audio.h"
#include "clock.h"
#include "fxchain.h"
#include "cvsmooth.h"
#include "beats_priv.h"

static const char *TAG = "beats";
beats_state_t bt;
fxrack_t bt_rk;
static const char *const k_names[BT_KITS][BT_TRACKS] = {
    { "BD", "SD", "LT", "MT", "HT", "RS", "CP", "CB", "CY", "OH", "CH" },      // drum808.h order
    { "BD", "SD", "LT", "MT", "HT", "RS", "CP", "CH", "OH", "CR", "RD" },      // drum909.h order
};
static const char *const k_kit_names[BT_KITS] = { "808", "909" };
static const char *const k_knob_labels[4] = { "Knob 1", "Knob 2", "Knob 3", "Knob 4" };
static const int8_t k_knob_defaults[4] = { 4, 5, 6, 7 };        // K5..K8
// an unaccented hit: the 808's 4 V trigger floor; the 909 sits ~3 dB under an accent (X0X's 88/127)
static const float k_vel_normal[BT_KITS] = { D8_VEL_NORMAL, 88.0f / 127.0f };
// what a pot reads (the UI's truth, and what a preset stores)
static uint8_t s_pots[BT_KITS][BT_TRACKS + 1][BT_POTS];
static uint8_t s_npots[BT_KITS][BT_TRACKS + 1];

const char *bt_kit_name(int kit) { return k_kit_names[kit == BT_909]; }
const char *bt_track_name(int kit, int t) { return (t >= 0 && t < BT_TRACKS) ? k_names[kit == BT_909][t] : "Kit"; }
const x0x_param_t *bt_param(int kit, int t, int i)
{
    if (t < 0 || t > BT_TRACKS || i < 0 || i >= BT_POTS) return NULL;
    return kit == BT_909 ? drum909_param(t, i) : drum808_param(t, i);
}

static uint8_t s_eng[BT_KITS][BT_TRACKS + 1][BT_POTS];      // what each engine pot was last set to
static void bt_eng_set(int k, int t, int i, int v);

bool bt_find_pot(int kit, const char *trk, const char *pot, int *t, int *i)
{
    for (int a = 0; a < BT_TRACKS; a++) {
        if (strcmp(bt_track_name(kit, a), trk)) continue;
        for (int b = 0; b < BT_POTS; b++) {
            const x0x_param_t *p = bt_param(kit, a, b);
            if (p && p->max == 127 && !strcmp(p->name, pot)) { *t = a; *i = b; return true; }
        }
    }
    return false;
}

static void bt_default_pattern(void)
{
    memset(bt.on, 0, sizeof(bt.on)); memset(bt.acc, 0, sizeof(bt.acc));
    uint16_t *a = bt.on[BT_808], *b = bt.on[BT_909];
    a[D8_BD] = 0x0111 | 0x0400 | 0x1000;          // 1 . . . 5 . . . 9 . 11 . 13 . . .
    bt.acc[BT_808][D8_BD] = 0x0001;
    a[D8_SD] = 0x1010;                            // 5, 13
    a[D8_CH] = 0x5555;                            // eighths
    a[D8_OH] = 0x4000;                            // 15
    a[D8_CP] = 0x1000;                            // 13
    a[D8_CB] = 0x0240;                            // 7, 10
    b[DR_BD] = 0x1111;                            // four on the floor
    bt.acc[BT_909][DR_BD] = 0x0001;
    b[DR_CP] = 0x1010;                            // 5, 13
    b[DR_CH] = 0xBBBB;                            // 16ths, the off-beat left to the open hat
    b[DR_OH] = 0x4444;                            // off-beats
    b[DR_SD] = 0x8000;                            // a pickup on 16
    b[DR_RS] = 0x0480;                            // 8, 11
}

void bt_set(int kit, int track, int idx, int val)
{
    const x0x_param_t *p = bt_param(kit, track, idx);
    if (!p) return;
    kit = kit == BT_909;
    if (val < 0) val = 0;
    if (val > p->max) val = p->max;
    s_pots[kit][track][idx] = (uint8_t)val;
    bt.pot_dirty[kit][track] |= (uint16_t)(1u << idx);
}
int bt_get(int kit, int track, int idx)
{
    if (track < 0 || track > BT_TRACKS || idx < 0 || idx >= BT_POTS) return 0;
    return s_pots[kit == BT_909][track][idx];
}

static void *bt_alloc(size_t n)
{
    // 8BIT: a bare MALLOC_CAP_INTERNAL can hand back IRAM
    void *p = heap_caps_malloc(n, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!p) p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    return p;
}

static esp_err_t beats_start(void)
{
    memset(&bt, 0, sizeof(bt));
    for (int m = 0; m < BT_MODS; m++) bt.mod[m].trk = -1;
    memset(s_eng, 0xFF, sizeof(s_eng));
    bt.k808 = bt_alloc(sizeof(drum808_t));
    bt.k909 = bt_alloc(sizeof(drum909_t));
    if (!bt.k808 || !bt.k909) {
        ESP_LOGE(TAG, "no RAM for the kits (%u + %u bytes)", (unsigned)sizeof(drum808_t), (unsigned)sizeof(drum909_t));
        if (bt.k808) heap_caps_free(bt.k808);
        if (bt.k909) heap_caps_free(bt.k909);
        bt.k808 = NULL; bt.k909 = NULL;
        return ESP_ERR_NO_MEM;
    }
    drum808_init(bt.k808);
    drum909_init(bt.k909);
    for (int k = 0; k < BT_KITS; k++)
        for (int t = 0; t <= BT_TRACKS; t++) {
            int n = k ? drum909_nparams(t) : drum808_nparams(t);
            if (n > BT_POTS) n = BT_POTS;
            s_npots[k][t] = (uint8_t)n;
            for (int i = 0; i < n; i++)
                s_pots[k][t][i] = (uint8_t)(k ? drum909_get(bt.k909, t, i) : drum808_get(bt.k808, t, i));
        }
    bt_default_pattern();
    bt.level[BT_808] = 100;
    bt.level[BT_909] = 50;                        // 9W9's kit is hot: it was built to drive its own bus compressor
    bt.run = true;
    bt.step = -1;
    bt.cur_step = -1;
    bt.knob_key = -1;
    fxfilter_init(&bt.filt);
    fxfilter_init(&bt.band);
    bt.fx_slot[0] = bt.fx_slot[1] = FXK_OFF;
    bt_rk = (fxrack_t){ .od = &bt.od, .flg = &bt.flg, .trem = &bt.trem, .dly = &bt.dly,
                        .filt = &bt.filt, .band = &bt.band, .rv = &bt.rv, .slot = bt.fx_slot };
    cvmtx_init(&bt.mtx, k_knob_labels, 4, k_knob_defaults);
    for (int d = 0; d < 4; d++) cvmtx_set_takeover(&bt.mtx, d, CVM_TK_CATCH);
    bt.mtx.nodirty = 0;
    bt.mtx.catch_move = true;      // (12-19, Arlo: arriving on the drum page could take the bass drum's level and tone) a knob takes a
                                   // track's pot only after it has been turned AND has reached the pot's value

    audio_status_set_voices("beats", "");
    ESP_LOGI(TAG, "kits %u + %u bytes", (unsigned)sizeof(drum808_t), (unsigned)sizeof(drum909_t));
    return ESP_OK;
}

static void beats_stop(void)
{
    drum808_t *a = bt.k808; drum909_t *b = bt.k909;
    bt.k808 = NULL; bt.k909 = NULL;
    if (a) heap_caps_free(a);
    if (b) heap_caps_free(b);
    reverb_free(&bt.rv);
    fxdelay_free(&bt.dly);
    flanger_free(&bt.flg);
}

#define BT_LATE_16 0.3     // a restart press this far past its step (in 16ths, ~40 ms at 120) still plays the step

// the clock's position in 16th notes, and how far one frame moves it
static bool bt_clock_16(double *pos, double *inc)
{
    const clockin_t *c = clock_core();
    float pf = clock_core_pulse_frames(), ppb = clockin_ppb_eff(c);
    if (clock_core_src() == CLK_SRC_OFF || !c->clk.locked || pf < 8.0f || ppb <= 0) return false;
    float fr = (float)c->clk.since / pf;
    if (fr > 1.0f) fr = 1.0f;                     // a late pulse: hold at the boundary
    // (2026-12-13: the two double divisions here ran every block, in both sequencers, and a double divide is
    //  software on this CPU. They depend only on the pulse length and pulses per beat, so they are kept until
    //  one of those changes: a pulse at most, never for the internal clock.)
    static float s_pf, s_ppb; static double s_k, s_inc;
    if (pf != s_pf || ppb != s_ppb) { s_pf = pf; s_ppb = ppb; s_k = 4.0 / (double)ppb; s_inc = 4.0 / ((double)pf * (double)ppb); }
    *pos = ((double)(int32_t)(clock_core_pulses() - bt.pulse0) + (double)fr) * s_k;
    *inc = s_inc;
    return true;
}

// tier of each track, by kit (drum808.h / drum909.h order); see bt.shed
const uint8_t bt_tier[2][BT_TRACKS] = {
    { 0, 0, 2, 2, 2, 3, 0, 1, 1, 3, 0 },      // BD SD LT MT HT RS CP CB CY OH CH
    { 0, 0, 2, 2, 2, 3, 0, 0, 3, 1, 1 },      // BD SD LT MT HT RS CP CH OH CR RD
};

// A FILL (a host asks for one: Groove's arranger). Eight of them, over the end of
// the bar on top of whatever the pattern has there (a hit the pattern already plays
// on that step is left to the pattern). A fill announces what follows and must
// not outweigh it (Arlo 12-10): its hits are well under a normal hit and climb
// to just under one, and half the fills are clap, rim, hats and percussion
// rather than snare and toms. Tracks by ROLE, since the kits differ past the clap.
static void bt_fill(int kit, int step)
{
    enum { F_S = 1, F_L, F_M, F_T, F_R, F_C, F_h, F_o, F_p, F_X = 0x10 };   // snare, toms, rim, clap, closed/open hat, perc; accent
    static const uint8_t k_trk[2][10] = {
        { 0, 1, 2, 3, 4, 5, 6, 10, 9, 7 },      // 808: SD LT MT HT RS CP CH OH CB
        { 0, 1, 2, 3, 4, 5, 6, 7, 8, 10 },      // 909: SD LT MT HT RS CP CH OH RD
    };
    static const uint8_t k_fill[8][8] = {       // steps 8..15
        { 0,   0,   F_S, 0,     F_S, F_S, F_S, F_S | F_X },   // snare roll
        { 0,   0,   F_C, 0,     F_C, 0,   F_C, F_C | F_X },    // claps, closing up (Arlo 12-11: "use the claps for a fill"; was a rush of hats)
        { 0,   0,   0,   F_T,   F_T, F_M, F_L, F_L },          // toms down
        { F_R, 0,   F_R, F_R,   0,   F_R, 0,   F_C | F_X },    // rim, landing on a clap
        { F_p, 0,   0,   F_p,   0,   F_p, F_p, 0 },            // percussion
        { 0,   0,   0,   F_C,   0,   F_C, F_C, F_C | F_X },    // a clap roll into the one (was hats and a clap)
        { F_C, 0,   0,   F_C,   F_h, 0,   F_C, F_o },          // claps off the beat, a hat, opening (was snare and hats)
        { F_T, 0,   F_R, 0,     F_M, F_R, F_L, F_p },          // toms, rim, percussion
    };
    // THE SNARE BUILD (Arlo 12-12: "a snare build that ramps up to the drop"): the whole bar, or bars
    if (bt.host_build) {
        const int len = bt.host_build >> 4, at = ((bt.host_build & 15) - 1) * 16 + step, of = (len ? len : 1) * 16;
        const int every = at * 8 < of * 2 ? 4 : at * 8 < of * 5 ? 2 : 1;        // the first quarter in quarters, to five eighths in 8ths, then 16ths
        if (step % every) return;
        const int t = k_trk[kit ? 1 : 0][F_S];
        if ((bt.on[kit][t] & (1u << step)) && !(bt.host_skip & (1u << t))) return;      // the pattern's own snare, if it is playing
        const float lo = k_vel_normal[kit] * 0.3f, vel = lo + (1.0f - lo) * (float)at / (float)(of - 1);   // up to a full accent on the last hit
        if (kit) drum909_trigger(bt.k909, t, vel); else drum808_trigger(bt.k808, t, vel);
        return;
    }
    if (!bt.host_fill || step < (bt.host_fill >= 2 ? 8 : 12)) return;
    const uint8_t f = k_fill[bt.host_fill_var & 7][step - 8];
    if (!(f & 15)) return;
    const int t = k_trk[kit ? 1 : 0][f & 15];
    if (bt.on[kit][t] & (1u << step)) return;
    if (bt.host_shed && bt_tier[kit ? 1 : 0][t] && bt_tier[kit ? 1 : 0][t] <= bt.host_shed) return;
    float vel = k_vel_normal[kit] * ((f & F_X) ? 0.9f : 0.45f + 0.04f * (float)(step - 8));
    if (kit) drum909_trigger(bt.k909, t, vel); else drum808_trigger(bt.k808, t, vel);
}

static bool s_subfire;                             // bt_fire is re-firing a step for a host's sub-step loop
static int s_sub_left, s_sub_wait, s_sub_per, s_step_frames;
static void bt_fire(int kit, int step, long idx)
{
    int ps = step;                                   // the pattern step that sounds
    const bool lp = bt.host_loop_n != 0;
    if (lp) { int64_t k = (idx - bt.host_loop_i0) % bt.host_loop_n; if (k < 0) k += bt.host_loop_n; ps = (bt.host_loop_s0 + (int)k) & (BT_STEPS - 1); }
    uint16_t m = (uint16_t)(1u << ps);
    bt.play_step = (int8_t)ps;
    if (!lp && bt.host_cut_from && step >= bt.host_cut_from) { bt.step = step; if (bt.host_step) bt.host_step(-1, idx); return; }
    if (bt.host_step && !s_subfire) bt.host_step(step, idx);
    if (!lp) bt_fill(kit, step);                     // a loop repeats the pattern: no fill or build over it
    if (bt.host_noseq) { bt.step = step; return; }
    const uint8_t (*const k_tier)[BT_TRACKS] = bt_tier;
    const uint8_t shed = bt.shed > bt.host_shed ? bt.shed : bt.host_shed;
    for (int t = 0; t < BT_TRACKS; t++) {
        if (!(bt.on[kit][t] & m)) continue;
        if (bt.host_skip & (1u << t)) continue;
        if (shed && k_tier[kit ? 1 : 0][t] && k_tier[kit ? 1 : 0][t] <= shed) continue;
        float vel = (bt.acc[kit][t] & m) ? 1.0f : k_vel_normal[kit];
        if (kit) drum909_trigger(bt.k909, t, vel); else drum808_trigger(bt.k808, t, vel);
        if (t == 0) { bt.kick_vel = vel; bt.kick_seq++; }           // BD is track 0 in both kits
    }
    bt.step = step;
}

static inline void bt_render(int kit, float *l, float *r, float *rev, float *dly, int n)
{
    if (kit) drum909_render_st(bt.k909, l, r, rev, dly, n); else drum808_render_st(bt.k808, l, r, rev, dly, n);
}

// One block of the drum machine into l/r (float, int16 scale, before any FX).
// tr1: TR1 is this engine's run/stop. knobs: K5..K8 belong to it this block (a
// host that shares the panel between engines passes false while another has it).
MACHINE_HOT void bt_engine_block(float *l, float *r, const machine_io_t *io, bool tr1, bool knobs)
{
    enum { N = MACHINE_BLOCK / 2 };
    memset(l, 0, N * sizeof(float)); memset(r, 0, N * sizeof(float));
    if (!bt.k808 || !bt.k909) return;
    const int kit = bt.kit == BT_909;

    // pot changes from the UI: at most 8 a block (a preset load is ~90 a kit),
    // the switches first — a track's knobs edit the sound its switch selects.
    // CONTROL RATE: this and the knobs run every 4th block (~345 Hz). A block is
    // 726 us and the loop needs ~180 of it outside the machine (measured 12-10).
    static uint8_t s_ctl;
    const bool ctl = (s_ctl++ & 3) == 0;
    if (ctl) {
        int budget = 8;
        for (int k = 0; k < BT_KITS && budget > 0; k++)
            for (int pass = 0; pass < 2 && budget > 0; pass++)
                for (int t = 0; t <= BT_TRACKS && budget > 0; t++) {
                    uint16_t d = bt.pot_dirty[k][t];
                    for (int i = 0; d && i < BT_POTS && budget > 0; i++) {
                        if (!(d & (1u << i))) continue;
                        const x0x_param_t *p = bt_param(k, t, i);
                        if (p && (p->max != 127) != (pass == 0)) continue;
                        bt.pot_dirty[k][t] &= (uint16_t)~(1u << i);
                        d &= (uint16_t)~(1u << i);
                        if (!p) continue;
                        bt_eng_set(k, t, i, s_pots[k][t][i]);
                        budget--;
                    }
                }
    }

    // the four knobs on the cursor track's first four pots
    // (the knob readings are conditioned on every control tick, page up or not: stepped only while the drums
    //  had the knobs, they climbed from stale values on arriving here and CATCH could take that for a pick-up)
    static cvmed_t s_med[8];
    int cvm[8] = { 0 };
    if (ctl) for (int k = 0; k < 8; k++) cvm[k] = cvmed_step(&s_med[k], io->cv[k]);
    if (!knobs) bt.knob_key = -2;                 // away: pick up afresh on return
    else if (ctl) {
        int trk = bt.cur_track < 0 ? 0 : bt.cur_track >= BT_TRACKS ? BT_TRACKS - 1 : bt.cur_track;
        int key = kit * 16 + trk;
        // a new target: pick up afresh. And not at once — at start the conditioned
        // knob readings climb from zero to where the knobs sit, crossing every
        // value on the way, which CATCH would take for a pick-up
        if (key != bt.knob_key) { if (bt.knob_key < 0) bt.knob_settle = bt.knob_key == -1 ? 90 : 30; bt.knob_key = key; cvmtx_rearm(&bt.mtx); }      // (back from another page: a short settle too)
        if (bt.knob_settle > 0) { bt.knob_settle--; cvmtx_rearm(&bt.mtx); }
        { int cs = clock_core_src(); bt.mtx.skip_src = (cs >= 0 && cs <= 7) ? (int8_t)cs : -1; }
        for (int d = 0; d < 4; d++) {
            const x0x_param_t *p = bt_param(kit, trk, d);
            { const int sc = cvmtx_src(&bt.mtx, d);
              cvmtx_hold(&bt.mtx, d, p == NULL || (sc >= 0 && ((bt.host_borrow >> sc) & 1))); }
            if (p) cvmtx_set_base(&bt.mtx, d, (float)s_pots[kit][trk][d] / (float)p->max);
        }
        cvmtx_track(&bt.mtx, cvm);
        for (int d = 0; d < 4; d++) {
            const x0x_param_t *p = bt_param(kit, trk, d);
            float k;
            if (!p || !cvmtx_abs(&bt.mtx, d, &k)) continue;
            int v = (int)(k * (float)p->max + 0.5f);
            if (v == s_pots[kit][trk][d]) continue;
            s_pots[kit][trk][d] = (uint8_t)v;
            bt_eng_set(kit, trk, d, v);
        }
    }

    // a host's CV offsets: the pot the engine hears = the stored pot + the offset
    if (ctl)
        for (int m = 0; m < BT_MODS; m++) {
            int t = bt.mod[m].trk, i = bt.mod[m].pot;
            // a slot that has let go of a pot (another destination, the other kit): that pot goes back to
            // where it is set. It used to keep the last offset until the pot was next edited.
            static int16_t s_at[BT_MODS];                             // kit, track, pot + 1; 0 = none
            const int16_t at = (int16_t)(t >= 0 ? ((kit << 10) | (t << 5) | i) + 1 : 0);
            if (at != s_at[m]) {
                if (s_at[m]) { const int k0 = (s_at[m] - 1) >> 10, t0 = ((s_at[m] - 1) >> 5) & 31, i0 = (s_at[m] - 1) & 31;
                               if (bt_param(k0, t0, i0) && s_eng[k0][t0][i0] != s_pots[k0][t0][i0]) bt_eng_set(k0, t0, i0, s_pots[k0][t0][i0]); }
                s_at[m] = at;
            }
            const x0x_param_t *p = t >= 0 ? bt_param(kit, t, i) : NULL;
            if (!p || p->max != 127) continue;
            int v = (int)s_pots[kit][t][i] + (int)(bt.mod[m].off * 127.0f);
            v = v < 0 ? 0 : v > 127 ? 127 : v;
            if (v != s_eng[kit][t][i]) bt_eng_set(kit, t, i, v);
        }

    // TR1 (active low, falling edge) = run / stop
    static uint8_t prev_trig = 0x03;
    uint8_t pressed = prev_trig & (~io->trig_level) & 0x03;
    prev_trig = io->trig_level;
    if (tr1 && bt.host_retrig) {
        static uint16_t s_held;
        if (pressed & 1) {
            const float pf = clock_core_pulse_frames();
            uint32_t p = clock_core_pulses();
            if (pf > 8.0f && (float)clock_core()->clk.since > pf * 0.5f) p++;      // the nearest pulse is the one to come
            bt.pulse0 = p; bt.have_idx = false; bt.rebar = 1; bt.retrig_seq++;
            bt.run = true; s_held = 0;
        }
        if (!(io->trig_level & 1)) { if (s_held < 60000) s_held++; if (s_held == 690) bt.run = false; }   // held 0.5 s: stop
        else s_held = 0;
    } else
    if (tr1 && (pressed & 1)) bt.run = !bt.run;
    if (!bt.run) { bt.have_idx = false; bt.step = -1; bt.play_step = -1; }

    float rev[N], dly[N];
    memset(rev, 0, sizeof(rev)); memset(dly, 0, sizeof(dly));

    // Steps fall where the clock's 16th-note count crosses a whole number, to
    // the frame; the block is rendered in pieces between them. The step number
    // is the clock's own bar position, so the pattern sits on the same bar
    // line as everything else that follows the core clock.
    double pos, inc;
    int done = 0;
    if (bt.run && bt_clock_16(&pos, &inc)) {
        // swing: an off 16th (odd step) is due only once the clock is `sw` of a step past it
        const double sw = (double)BT_SWING_EFF() * 0.005;
        { static double s_for; if (inc != s_for) { s_for = inc; s_step_frames = (int)(1.0 / inc); } }
        if (!bt.have_idx) bt.host_idx_off = 0;
        pos += (double)bt.host_idx_off;               // (a host's "stays" release moved the bar)
        if (!bt.have_idx) {
            // (after a restart the step under the press plays now if the press was a hair late; later than
            // that it would flam against what the clock follows, so the pattern joins in place instead: 12-12)
            if (bt.rebar) bt.last_idx = (int64_t)floor(pos) - (pos >= 0.0 && pos < BT_LATE_16 ? 1 : 0);
            else bt.last_idx = (int64_t)floor(pos) - (pos - floor(pos) < 0.02 ? 1 : 0);
            bt.rebar = 0; bt.have_idx = true;
        }
        // doubles are SOFTWARE on this CPU: search frame by frame only in a block
        // whose last frame is on a new step (see acid.c)
        bool search = true;
        {   double qe = pos + inc * (double)(N - 1), fe = floor(qe);
            int64_t ie = (int64_t)fe;
            if ((ie & 1) && qe - fe < sw) ie--;
            if (ie == bt.last_idx) search = false; }
        for (int f = 0; search && f < N; f++) {
            double q = pos + inc * (double)f, fl = floor(q);
            int64_t idx = (int64_t)fl;
            if ((idx & 1) && q - fl < sw) idx--;
            if (idx == bt.last_idx) continue;
            if (idx < bt.last_idx && bt.last_idx - idx < 8) continue;     // clock jitter: never replay a step
            bt.last_idx = idx;
            if (bt.silent) { bt.step = (int)(((idx % BT_STEPS) + BT_STEPS) % BT_STEPS); continue; }
            if (f > done) { bt_render(kit, l + done, r + done, rev + done, dly + done, f - done); done = f; }
            bt_fire(kit, (int)(((idx % BT_STEPS) + BT_STEPS) % BT_STEPS), (long)idx);
            s_sub_left = 0;
            if (bt.host_loop_n == 1 && bt.host_loop_sub > 1) {            // a host's sub-step loop: retrigger inside the step
                s_sub_per = s_step_frames / bt.host_loop_sub; s_sub_left = bt.host_loop_sub - 1; s_sub_wait = f + s_sub_per;
            }
        }
        if (s_sub_left && (bt.host_loop_n != 1 || bt.host_loop_sub < 2 || bt.silent || s_sub_per < N)) s_sub_left = 0;
        if (s_sub_left) {
            if (s_sub_wait < N) {
                const int f = s_sub_wait;
                if (f > done) { bt_render(kit, l + done, r + done, rev + done, dly + done, f - done); done = f; }
                s_subfire = true;
                bt_fire(kit, (int)(((bt.last_idx % BT_STEPS) + BT_STEPS) % BT_STEPS), (long)bt.last_idx);
                s_subfire = false;
                s_sub_left--; s_sub_wait += s_sub_per;
            }
            s_sub_wait -= N;
        }
    } else {
        bt.have_idx = false;
    }
    // switched off: let what is ringing ring out (~1.5 s), then cost nothing
    if (!bt.silent) bt.tail = 0; else if (bt.tail < 2000) bt.tail++;
    if (bt.tail >= 2000) { bt.peak = 0.0f; return; }
    if (done < N) bt_render(kit, l + done, r + done, rev + done, dly + done, N - done);

    const float g = (float)bt.level[kit] * (float)bt.level[kit] * (32767.0f / 10000.0f);
    float pk = 0.0f;
    for (int f = 0; f < N; f++) {
        float a = l[f] * g, b = r[f] * g, m;
        m = a < 0 ? -a : a; if (m > pk) pk = m;
        m = b < 0 ? -b : b; if (m > pk) pk = m;
        l[f] = a; r[f] = b;
    }
    bt.peak = pk * (1.0f / 32767.0f);
}

// float l/r (int16 scale) -> the machine buffer, through the rack
void bt_out_block(const float *l, const float *r, int32_t out[MACHINE_BLOCK])
{
    enum { N = MACHINE_BLOCK / 2 };
    for (int f = 0; f < N; f++) {
        float a = l[f], b = r[f];
        // the rack's chain ends in the shared soft limiter; the clamp here only
        // keeps the int16 hand-over from wrapping
        if (a > 32767.0f) a = 32767.0f; else if (a < -32768.0f) a = -32768.0f;
        if (b > 32767.0f) b = 32767.0f; else if (b < -32768.0f) b = -32768.0f;
        out[f * 2]     = (int32_t)a * 65536;
        out[f * 2 + 1] = (int32_t)b * 65536;
    }
    // FX1 > FX2, synced effects on the clock's tempo. NO reverb here (Arlo,
    // 2026-12-09): the shared reverb costs ~500 us a block, a third of the
    // budget, and Beats with it sat at the edge. The rack still holds a reverb
    // struct (its serializer wants one); it stays off.
    { const clockin_t *c = clock_core();
      bt_rk.bpm = (c->clk.locked && clock_core_src() != CLK_SRC_OFF) ? clock_core_beat_bpm() : 0.0f; }
    fxrack_process_gen_i32(&bt_rk, out, N);
}

static void bt_eng_set(int k, int t, int i, int v)
{
    s_eng[k][t][i] = (uint8_t)v;
    if (k) drum909_set(bt.k909, t, i, v); else drum808_set(bt.k808, t, i, v);
}

static void beats_process(int32_t out[MACHINE_BLOCK], const int32_t in[MACHINE_BLOCK], const machine_io_t *io)
{
    (void)in;
    float l[MACHINE_BLOCK / 2], r[MACHINE_BLOCK / 2];
    bt_engine_block(l, r, io, true, true);
    bt_out_block(l, r, out);
}

// ---- preset ---------------------------------------------------------------
static cJSON *beats_preset_save(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "kit", bt_kit_name(bt.kit));
    cJSON *ks = cJSON_AddArrayToObject(o, "kits");
    for (int k = 0; k < BT_KITS; k++) {
        cJSON *ko = cJSON_CreateObject();
        int v[BT_TRACKS];
        for (int t = 0; t < BT_TRACKS; t++) v[t] = bt.on[k][t];
        cJSON_AddItemToObject(ko, "on", cJSON_CreateIntArray(v, BT_TRACKS));
        for (int t = 0; t < BT_TRACKS; t++) v[t] = bt.acc[k][t];
        cJSON_AddItemToObject(ko, "acc", cJSON_CreateIntArray(v, BT_TRACKS));
        cJSON *pots = cJSON_AddArrayToObject(ko, "pots");
        for (int t = 0; t <= BT_TRACKS; t++) {
            int p[BT_POTS];
            for (int i = 0; i < s_npots[k][t]; i++) p[i] = s_pots[k][t][i];
            cJSON_AddItemToArray(pots, cJSON_CreateIntArray(p, s_npots[k][t]));
        }
        cJSON_AddNumberToObject(ko, "lvl", bt.level[k]);
        cJSON_AddItemToArray(ks, ko);
    }
    cJSON_AddNumberToObject(o, "swing", bt.swing);
    cJSON_AddBoolToObject(o, "run", bt.run);
    fxrack_save(&bt_rk, o);
    return o;
}

static void beats_preset_load(const cJSON *node)
{
    if (!node) return;
    const cJSON *j, *e, *ko;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "kit")) && cJSON_IsString(j))
        bt.kit = strcmp(j->valuestring, "909") == 0 ? BT_909 : BT_808;
    int k = 0;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "kits")) && cJSON_IsArray(j)) cJSON_ArrayForEach(ko, j) {
        if (k >= BT_KITS) break;
        const cJSON *a;
        int t = 0;
        if ((a = cJSON_GetObjectItemCaseSensitive(ko, "on")) && cJSON_IsArray(a))
            cJSON_ArrayForEach(e, a) { if (t < BT_TRACKS && cJSON_IsNumber(e)) bt.on[k][t] = (uint16_t)e->valueint; t++; }
        t = 0;
        if ((a = cJSON_GetObjectItemCaseSensitive(ko, "acc")) && cJSON_IsArray(a))
            cJSON_ArrayForEach(e, a) { if (t < BT_TRACKS && cJSON_IsNumber(e)) bt.acc[k][t] = (uint16_t)e->valueint & bt.on[k][t]; t++; }
        t = 0;
        if ((a = cJSON_GetObjectItemCaseSensitive(ko, "pots")) && cJSON_IsArray(a))
            cJSON_ArrayForEach(e, a) {
                if (t <= BT_TRACKS && cJSON_IsArray(e)) {
                    int i = 0; const cJSON *v;
                    cJSON_ArrayForEach(v, e) { if (cJSON_IsNumber(v) && v->valueint != bt_get(k, t, i)) bt_set(k, t, i, v->valueint); i++; }
                }
                t++;
            }
        if ((a = cJSON_GetObjectItemCaseSensitive(ko, "lvl")) && cJSON_IsNumber(a))
            bt.level[k] = (uint8_t)(a->valueint < 0 ? 0 : a->valueint > 127 ? 127 : a->valueint);
        k++;
    }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "swing")) && cJSON_IsNumber(j))
        bt.swing = (uint8_t)(j->valueint < 0 ? 0 : j->valueint > 100 ? 100 : j->valueint);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "run")) && cJSON_IsBool(j)) bt.run = cJSON_IsTrue(j);
    fxrack_load(&bt_rk, node);
    bt.rv.mode = RV_OFF;
}

extern const machine_ui_t beats_menu_ui;

static int bt_inputs(machine_input_t *o, int max)
{
    int n = 0;
    MI_ADD(mi("run / stop", 8));
    return n;
}

const machine_t machine_beats = {
    .name = "Beats",
    .start = beats_start,
    .stop = beats_stop,
    .process = beats_process,
    .preset_save = beats_preset_save,
    .preset_load = beats_preset_load,
    .inputs = bt_inputs,
    .ui = &beats_menu_ui,
};
