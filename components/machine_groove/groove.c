// "Groove" — a drum kit and two 303 lines together: the Beats and Acid engines run
// side by side on the core clock, into Beats' FX rack. The drum grid IS Beats'
// Live page and the line page IS Acid's, working on the same state; Groove adds
// the mixer, the hub, the patterns and arranger (groove_pat.c), the master bus,
// the line input, the knob wander and the load guards. A long press walks
//   acid line > mixer > hub > drum grid > acid line
// and the four knobs belong to whichever of grid / line / mixer was entered last.
#include <string.h>
#include <stdio.h>
#ifdef ESP_PLATFORM
#include "soc/soc_memory_layout.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#define GV_T() esp_timer_get_time()
#else
#define esp_ptr_external_ram(p) 0
#define GV_T() 0
#endif
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "cJSON.h"
#include "machine.h"
#include "audio.h"
#include "clock.h"
#include "menu_types.h"
#include "machine_beats.h"
#include "machine_acid.h"
#include "beats_priv.h"
#include "acid_priv.h"
#include "cvsmooth.h"
#include "groove_priv.h"
#include "recording.h"
#include "audio.h"
#include "fastmath.h"

groove_state_t gv;
const struct gv_tune gv_tune[GT_N] = {
    { "dfx_rate", 30, 0, 120 }, { "dfx_throw", 80, 0, 150 }, { "dfx_hat", 16, 0, 50 }, { "dfx_bd", 10, 0, 50 }, { "dfx_sd", 12, 0, 50 },
    { "w_span", 100, 0, 300 }, { "w_bias", 100, 0, 300 }, { "dual", 60, 0, 100 }, { "solo", 10, 0, 60 }, { "lfo", 100, 0, 400 }, { "sfx_lvl", 100, 0, 300 }, { "sfx_echo", 32, 0, 80 }, { "build", 3, 0, 8 },
};
static const char *const k_mix_labels[GVM_N] = { "Drums", "303 A", "Master", "Pump", "303 B", "Input" };
static const int8_t k_mix_defaults[GVM_N] = { 4, 5, 7, -1, 6, -1 };    // K5 Drums, K6 303 A, K7 303 B, K8 Master: the first four faders, left to right (12-19); the input has no knob, Pump is on the Master page
static const char *const k_cv_labels[GC_N] = {
    "A Cutoff", "A Reso", "A EnvMod", "A Decay", "B Cutoff",
    "BD Decay", "BD Tune", "SD Tone", "Hat Decay",
    "Swing", "Drum Lvl", "303 Lvl", "Beat", "Transpose", "Density", "A Transp", "B Transp", "A Density",
};
// drum destinations by NAME, so they follow the kit: {matrix dest, track, pot}
static const struct { uint8_t d; const char *trk, *pot; } k_drum_dest[BT_MODS] = {
    { GC_BD_DEC, "BD", "Decay" }, { GC_BD_TUNE, "BD", "Tune" }, { GC_SD_TONE, "SD", "Tone" },
    { GC_HAT_DEC, "CH", "Decay" }, { GC_HAT_DEC, "OH", "Decay" }, { GC_HAT_DEC, "", "" },
};

static void gv_drum_step(int step, long idx)             // audio task, from the drum sequencer
{
    const int d = GV_DSRC();
    if (!d) return;
    if (step < 0) { gv_loop_cut(); return; }
    const clockin_t *c = clock_core();
    const float bpm = (gv.loop_tape && c->clk.locked && clock_core_src() != CLK_SRC_OFF) ? clock_core_beat_bpm() : 0.0f;
    gv_loop_step(d - 1, (uint32_t)(idx >> 4), step, bpm);
}

const uint8_t gv_sl_len[GV_SL_N] = { 1, 1, 1, 1, 1, 1, 1, 1, 2, 3, 4, 6, 8, 16 };
const uint8_t gv_sl_sub[GV_SL_N] = { 16, 12, 8, 6, 4, 3, 2, 1, 1, 1, 1, 1, 1, 1 };       // (below one step: the step is retriggered)
const char *const gv_sl_name[GV_SL_N] = { "1/256", "1/192", "1/128", "1/96", "1/64", "1/48", "1/32", "1/16", "1/8", "3/16", "1/4", "3/8", "1/2", "1bar" };
// groove_process's own state between blocks. One struct, zeroed with the machine: as function statics these
// outlived a machine switch (a phantom restart on the first block, a held TR2 remembered, the load guard's
// hold and the knob medians carried over).
static struct {
    int8_t rstep, ls; uint8_t ctl, wt, prev, acc_n; uint16_t hold; int32_t owed;
    int16_t k6, k7, c6, c7; bool m6, m7; uint16_t tr2_held; int64_t p_bi, p_ai;     // the loop: K6 / K7 now, where they were when it came on, moved since
    uint32_t wr, lr, rt, acc[4];
    cvmed_t med[8];
    float cyc, tr[2], tg[2]; int key;
} gst;

// audio task. Which engines hold the window, from the target (all / drums / line A / line B)
// The jacks' jobs out of the box: CV1 / CV2 transpose line A / B (1 V/oct), CV3 Beat Density, CV4 line A's
// note density (nothing while CV4 is the clock). `have` = how many entries a saved map carried: only the
// destinations it did not know yet get their default.
static void gv_cv_defaults(int have)
{
    static const struct { uint8_t d; int8_t src; } k[] = { { GC_DENS, 2 }, { GC_A_TR, 0 }, { GC_B_TR, 1 }, { GC_A_DENS, 3 } };
    for (unsigned i = 0; i < sizeof(k) / sizeof(k[0]); i++)
        if (have <= k[i].d) { gv.cmtx.src[k[i].d] = k[i].src; gv.cmtx.amt[k[i].d] = 1.0f; gv.cmtx.mode[k[i].d] = CVM_OFFSET; }
}
static void gv_sl_apply(void)
{
    const uint8_t n = gv.sl_on ? gv_sl_len[gv.sl_li < GV_SL_N ? gv.sl_li : 10] : 0, t = gv.sl_tgt & 3;
    const uint8_t sub = gv_sl_sub[gv.sl_li < GV_SL_N ? gv.sl_li : 10];
    bt.host_loop_sub = ac.host_loop_sub = sub;
    bt.host_loop_n = (t == 0 || t == 1) ? n : 0;
    ac.host_loop_n = (t != 1) ? n : 0;
    ac.host_loop_mask = t == 0 ? 3 : t == 2 ? 1 : t == 3 ? 2 : 0;
}
// audio task. On: the window starts on the length's own grid at the step that was playing when TR2 went down
// (bi / ai, the engines' 16th counts then), so the loop carries straight on from it; a length that does not
// divide the bar (3, 6 steps) starts at that step itself.
static void gv_sl_set(bool on, int64_t bi, int64_t ai)
{
    if (on && !(bt.run && bt.have_idx)) return;              // nothing is playing: nothing to hold
    if (on) {
        const int n = gv_sl_len[gv.sl_li < GV_SL_N ? gv.sl_li : 10];
        const int bs = (int)(((bi % 16) + 16) % 16), as = (int)(((ai % 16) + 16) % 16);
        const int bo = (16 % n == 0) ? bs % n : 0, ao = (16 % n == 0) ? as % n : 0;
        bt.host_loop_s0 = (uint8_t)(bs - bo); bt.host_loop_i0 = bi - bo;
        ac.host_loop_s0 = (uint8_t)(as - ao); ac.host_loop_i0 = ai - ao;
        gst.c6 = gst.k6; gst.c7 = gst.k7; gst.m6 = gst.m7 = false;
    } else if (gv.sl_on && gv.sl_stay && (gv.sl_tgt & 3) == 0 && bt.host_loop_n) {
        // STAYS (everything held): the song goes on from where the loop is. The bar moves by whole steps, in both
        // engines; the arranger's bar count is not wound back.
        const int n = bt.host_loop_n;
        { int64_t k = (bt.last_idx - bt.host_loop_i0) % n; if (k < 0) k += n;
          const int d = ((bt.host_loop_s0 + (int)k) - (int)(((bt.last_idx % 16) + 16) % 16)) & 15;
          bt.host_idx_off += d; bt.last_idx += d; }
        if (ac.have_idx) {
          int64_t k = (ac.last_idx - ac.host_loop_i0) % n; if (k < 0) k += n;
          const int d = ((ac.host_loop_s0 + (int)k) - (int)(((ac.last_idx % 16) + 16) % 16)) & 15;
          ac.host_idx_off += d; ac.last_idx += d; }
    }
    bt.host_borrow = ac.host_borrow = on ? 0x60 : 0;         // CV6 and CV7: the page's knobs there wait
    gv.sl_on = on ? 1 : 0;
    gv_sl_apply();
}
static void gs_reset(void)
{
    memset(&gst, 0, sizeof(gst));
    gst.rstep = -1; gst.ls = -1; gst.prev = 0x03; gst.wr = 0x2545F491u; gst.lr = 0x9E3779B9u;
    gst.cyc = 120.0f / (60.0f * 344.53f);
    gst.tr[0] = gst.tr[1] = gst.tg[0] = gst.tg[1] = 1.0f; gst.key = -1;
}

static esp_err_t groove_start(void)
{
    memset(&gv, 0, sizeof(gv));
    gs_reset();
    gv.dfx = 2;                                  // Drum FX: Mid
    gv.arr_fixed = 1;                            // the arranger keeps YOUR track; "New Track Each Round" is the opt-in (12-19: it was on, and rewrote the track at every wrap)
    gv.arr_noloop = 1;                           // the loop player is stashed
    for (int i = 0; i < GT_N; i++) gv.tn[i] = gv_tune[i].def;
    gv_pat_start();
    esp_err_t e = machine_beats.start();
    if (e != ESP_OK) return e;
    e = machine_acid.start();
    if (e != ESP_OK) { machine_beats.stop(); return e; }
    gv.cv_beat = -1;
    bt.host_step = gv_drum_step;
    ac.drop[0] = ac.drop[1] = 35;              // off-beat chance: on in Groove (the plain Acid engine repeats exactly)
    gv_sfx_init();
    ac.mute[1] = false; ac.eng[1] = AC_ENG_PAD; ac.pseq[1] = AC_PS_PROG;     // A = the 303, B = a pad on four chords: what the arranger's scenes are written for (12-19; B used to start off)
    bt.long_target = M_ACID_LIVE;
    ac.long_target = M_GROOVE_MIX;
    gv.lite_auto = true;
    ac.lite = true;                            // the 303 without oversampling: both engines at full rate run the
                                               // audio task late (heard as scratchiness, 2026-12-09)
    gv.level[GVM_DRUMS] = 100;
    gv.level[GVM_ACID] = 80; gv.level[GVM_ACIDB] = 80;
    gv.level[GVM_MASTER] = 80;                 // headroom: the two parts' peaks can land together
    cvmtx_init(&gv.mtx, k_mix_labels, GVM_N, k_mix_defaults);
    for (int d = 0; d < GVM_N; d++) cvmtx_set_takeover(&gv.mtx, d, CVM_TK_CATCH);
    gv.mtx.catch_move = true;
    gv.settle = 90;
    cvmtx_init(&gv.cmtx, k_cv_labels, GC_N, NULL);
    gv.tr_ref[0] = gv.tr_ref[1] = 4095;
    gv_cv_defaults(0);       // (Arlo 12-20) the jacks have jobs from the start, all of them matrix entries that can be moved
    gv.part_on[0] = gv.part_on[1] = true;
    gv.mod_kit = -1;
    gv.pat_next = -1; gv.chain_len = 1; gv.prev_step = -1; gv.beat_dens = 50; gv.sl_li = 10; gv.sweep = 1; gv.wander = 0;
    master_init(&gv.mst);
    master_set(&gv.mst, MST_LIMIT, 0);          // the rack's soft limiter follows; this one costs a look-ahead
    master_set(&gv.mst, MST_PUMPSRC, PUMP_BOTH);
    for (int i = 0; i < MST_NPARAMS; i++) gv.mst_want[i] = -1;
    bt.host_pat_adj = ac.host_pat_adj = gv_pat_adj;
    bt.host_line = ac.host_line = gv_btn_line;
    bt.host_strip = ac.host_strip = gv_strip_cells;
    bt.host_beat_adj = gv_bank_adj; gv.bank_cur = -1; gv_bank_tag();   // the beat tag on the drum page
    gv_pat_tag();                                                       // the P tag on the drum and 303 pages
    gv.up = true;
    {   // where the engines' state landed: I = internal RAM, P = PSRAM (slow for per-sample DSP)
        static char w[24];
        snprintf(w, sizeof(w), "808%c 909%c A%c B%c",
                 esp_ptr_external_ram(bt.k808) ? 'P' : 'I', esp_ptr_external_ram(bt.k909) ? 'P' : 'I',
                 esp_ptr_external_ram(ac.v[0]) ? 'P' : 'I', esp_ptr_external_ram(ac.v[1]) ? 'P' : 'I');
        audio_status_set_voices("groove", w);
    }
    return ESP_OK;
}

static void groove_stop(void)
{
    gv.up = false;
    if (gv.rec) { audio_bounce_stop(); gv.rec = GV_REC_OFF; }     // a take must not outlive the machine that ends it
    gv_sfx_stop();
    bt.host_step = NULL; bt.host_noseq = 0; bt.host_retrig = 0;
    machine_acid.stop();
    machine_beats.stop();
    for (int i = 0; i < GV_LOOPS; i++) gv_loop_unload(i);
}

// Record: press = armed, the take starts on the next bar line; press again = it ends on the next bar
// line. With the transport stopped both happen at once.
void gv_rec_toggle(void)
{
    switch (gv.rec) {
        case GV_REC_OFF:    if (audio_bounce_arm()) { gv.rec_bars = 0; gv.rec = GV_REC_ARMED; } break;
        case GV_REC_ARMED:  audio_bounce_stop(); gv.rec = GV_REC_OFF; break;       // not started yet: the empty file goes
        case GV_REC_ON:     gv.rec = GV_REC_ENDING; break;
        default: break;
    }
}

static void groove_process(int32_t out[MACHINE_BLOCK], const int32_t in[MACHINE_BLOCK], const machine_io_t *io)
{
    enum { N = MACHINE_BLOCK / 2 };
    if (!gv.up) { memset(out, 0, MACHINE_BLOCK * sizeof(int32_t)); return; }

    // who has the knobs: whichever page was entered last
    if (bt.focus_seq != gv.seen_bt) { gv.seen_bt = bt.focus_seq; gv.focus = GV_F_DRUMS; }
    if (ac.focus_seq != gv.seen_ac) { gv.seen_ac = ac.focus_seq; gv.focus = GV_F_ACID; }
    if (gv.mix_seq != gv.seen_mix)  { gv.seen_mix = gv.mix_seq;  gv.focus = GV_F_MIX; }

    int64_t t0 = GV_T();
    gv.blocks++;
    if (gv.rec) {                                        // the bar line: the block in which step 0 comes up
        const bool one = (bt.step == 0 && gst.rstep != 0) || !bt.run;
        gst.rstep = (int8_t)bt.step;
        if (!audio_bounce_active()) gv.rec = GV_REC_OFF;                     // it ended by itself (card full, write error)
        else if (gv.rec == GV_REC_ARMED) { if (one && recording_is_prepared()) { audio_bounce_go(); gv.rec = GV_REC_ON; } }
        else if (one) { if (gv.rec == GV_REC_ENDING) { audio_bounce_end(); gv.rec = GV_REC_OFF; } else if (bt.run) gv.rec_bars++; }
    }
    // the Mix page's faders on K5..K7 (CATCH: a knob picks a fader up when it crosses it)
    if ((gst.ctl++ & 3) == 0) {                           // control rate, as the engines
        int cvm[8];
        for (int k = 0; k < 8; k++) cvm[k] = cvmed_step(&gst.med[k], io->cv[k]);
        { int cs = clock_core_src(); gv.mtx.skip_src = (cs >= 0 && cs <= 7) ? (int8_t)cs : -1; }
        if (gv.settle > 0) { gv.settle--; cvmtx_rearm(&gv.mtx); }
        for (int d = 0; d < GVM_N; d++) {
            { const int sc = cvmtx_src(&gv.mtx, d);          // (K6 / K7 are the loop's while it is on)
              cvmtx_hold(&gv.mtx, d, gv.focus != GV_F_MIX || (gv.sl_on && (sc == 5 || sc == 6))); }
            cvmtx_set_base(&gv.mtx, d, (float)gv.level[d] / 127.0f);
        }
        cvmtx_track(&gv.mtx, cvm);
        for (int d = 0; d < GVM_N; d++) { float k; if (cvmtx_abs(&gv.mtx, d, &k)) gv.level[d] = (uint8_t)(k * 127.0f + 0.5f); }
        // THE LOOP'S KNOBS: K6 = where the window sits in the bar, K7 = how long it is. Each does nothing until it
        // has been moved (3 % of its travel) after the loop came on, so turning the loop on never jumps.
        gst.k6 = (int16_t)cvm[5]; gst.k7 = (int16_t)cvm[6];
        if (gv.sl_on) {
            if (!gst.m7 && (gst.k7 - gst.c7 > 120 || gst.c7 - gst.k7 > 120)) gst.m7 = true;
            if (!gst.m6 && (gst.k6 - gst.c6 > 120 || gst.c6 - gst.k6 > 120)) gst.m6 = true;
            if (gst.m7) {                                   // a cell each, with a little hysteresis at the edges
                const float x = (float)gst.k7 * ((float)GV_SL_N / 4096.0f), dx = x - ((float)gv.sl_li + 0.5f);
                if (dx > 0.65f || dx < -0.65f) {
                    int li = (int)x; li = li < 0 ? 0 : li >= GV_SL_N ? GV_SL_N - 1 : li;
                    if (li != gv.sl_li) { gv.sl_li = (uint8_t)li; gv_sl_apply(); machine_state_dirty(); }
                }
            }
            if (gst.m6) {
                const int n = gv_sl_len[gv.sl_li], g = (16 % n == 0) ? n : 1;
                const float x = (float)gst.k6 * (16.0f / 4096.0f), dx = x - ((float)bt.host_loop_s0 + 0.5f * (float)g);
                if (dx > 0.65f * (float)g || dx < -0.65f * (float)g) {
                    int s0 = ((int)x / g) * g; s0 = s0 < 0 ? 0 : s0 > 15 ? 15 : s0;
                    bt.host_loop_s0 = ac.host_loop_s0 = (uint8_t)s0;
                }
            }
        }

        // master pots asked for by the UI or a preset; the Pump fader IS the PUMP pot
        for (int i = 0; i < MST_NPARAMS; i++)
            if (gv.mst_want[i] >= 0) { master_set(&gv.mst, i, gv.mst_want[i]); gv.mst_want[i] = -1; }
        if (gv.level[GVM_PUMP] != gv.mst.pot[MST_PUMP]) master_set(&gv.mst, MST_PUMP, gv.level[GVM_PUMP]);
        gv.gr_db = gv.mst.gr_view;

        // the CV matrix: offsets onto both engines, whatever page is up
        gv.cmtx.skip_src = gv.mtx.skip_src;
        cvmtx_track(&gv.cmtx, cvm);
        float cv[GC_N];
        for (int d = 0; d < GC_N; d++) cv[d] = cvmtx_val(&gv.cmtx, cvm, d);
        // THE ARRANGER'S FILTER MOVES (Arlo 12-10), on top of the CV matrix:
        //   a 303 line: a slow LFO on its cutoff, 16 bars a turn, +-20 pot units (the two lines a quarter turn apart).
        //               THE one thing that moves a 303's knobs (Arlo 12-19: keep the sweep, drop Knob Wander);
        //               hub row Filter Sweep switches it.
        //   a pad line: closed at the start of each pattern and opening all the way through it (-34 .. +8)
        //   the drums:  a highpass that climbs (30 Hz -> 1 kHz) through the bar before a big rise, gone on the one
        float aoff[2] = { 0.0f, 0.0f };
        if (gv.arr_bars) {
            const int step = bt.step < 0 ? 0 : bt.step;
            const float bar = (float)gv.arr_count + (float)step * (1.0f / 16.0f);
            for (int v = 0; v < 2; v++) {
                if (AC_IS_PAD(ac.eng[v])) aoff[v] = -34.0f + 42.0f * bar / (float)gv_arr_len(gv.pat_cur);
                else if (gv.sweep) {
                    const uint32_t ph = ((gv.arr_total * 16u + (uint32_t)step + (uint32_t)v * 64u) & 255u) << 24;
                    const float x = (float)(int32_t)ph * (1.0f / 2147483648.0f);
                    aoff[v] = 20.0f * 4.0f * x * (1.0f - (x < 0.0f ? -x : x));
                }
            }
            if (gv.arr_hp1 > 0.0f) {                                        // this bar's part of the climb (groove_pat.c)
                const float into = gv.arr_hp0 + (gv.arr_hp1 - gv.arr_hp0) * (float)step * (1.0f / 16.0f);
                gv.dhp_a = 30.0f * fm_exp2f(into * 5.0f) * (6.2831853f / 44100.0f);
            } else gv.dhp_a = 0.0f;
        } else gv.dhp_a = 0.0f;
        for (int d = 0; d < 4; d++) ac.ext_off[0][d] = (int8_t)(cv[GC_A_CUT + d] * 64.0f);
        ac.ext_off[1][0] = (int8_t)(cv[GC_B_CUT] * 64.0f);
        for (int d = 1; d < 4; d++) ac.ext_off[1][d] = 0;
        // KNOB WANDER: a 100 ms tick. Each pot's drift is a random walk on its speed (damped), turned back
        // near the ends of its span and near the ends of the pot. A pot that was just moved (knob, encoder,
        // preset) drops its drift at once, holds still 10 s and eases back in over the next 10.
        {
          if (++gst.wt >= 34) {
            gst.wt = 0;
            static const float k_span[4] = { 0.0f, 8.0f, 16.0f, 28.0f };
            static const float k_part[4] = { 1.0f, 0.7f, 0.8f, 0.7f };          // Cutoff moves the most
            for (int v = 0; v < 2; v++) for (int d = 0; d < 4; d++) {
                float *o = &gv.w_off[v][d], *u = &gv.w_vel[v][d];
                const int pot = ac.pot[v][d];
                if (pot - gv.w_seen[v][d] >= 2 || gv.w_seen[v][d] - pot >= 2) { /* one unit is knob noise */ gv.w_seen[v][d] = (uint8_t)pot; gv.w_touch[v][d] = 200; *o = 0.0f; *u = 0.0f; continue; }
                if (gv.w_touch[v][d]) gv.w_touch[v][d]--;
                const float span = k_span[gv.wander & 3] * k_part[d] * GT(GT_W_SPAN) * 0.01f;
                if (span <= 0.0f || AC_IS_PAD(ac.eng[v])) { *o *= 0.9f; *u = 0.0f; continue; }   // off, or a pad line: back to the pot
                if (gv.w_touch[v][d] >= 100) continue;
                const float sc = span * (1.0f / 110.0f);
                #define GV_WR() (gst.wr ^= gst.wr << 13, gst.wr ^= gst.wr >> 17, gst.wr ^= gst.wr << 5, (float)(gst.wr >> 8) * (1.0f / 16777216.0f))
                *u = *u * (gv.w_touch[v][d] ? 0.8f : 0.98f) + (GV_WR() - 0.5f) * sc;
                *o += *u;
                const float at = (float)pot + *o;
                if (*o > 0.6f * span || at > 114.0f) *u -= GV_WR() * sc;
                else if (*o < -0.6f * span || at < 13.0f) *u += GV_WR() * sc;
                #undef GV_WR
                if (*o > span) { *o = span; *u = 0.0f; } else if (*o < -span) { *o = -span; *u = 0.0f; }
            }
          }
        }
        // THE LFO (Arlo 12-13: "occasionally have the 303 parts kick in an lfo for a more dramatic drift"). At a
        // bar line a 303 line that is playing may put its cutoff on a tempo LFO for four or eight bars: a cycle
        // of one, two, four or eight beats, about twice as far as the drift goes, faded in and out over a second.
        // How often follows Knob Wander (off = never) and the "lfo" tuning.
        {
          const bool newbar = bt.step == 0 && gst.ls != 0;
          gst.ls = (int8_t)bt.step;
          // gst.cyc: LFO cycles a control tick at one beat a cycle (read once a bar: the tempo call is not cheap)
          if (newbar) { float bpm = clock_core_beat_bpm(); if (bpm < 30.0f || bpm > 300.0f) bpm = 120.0f; gst.cyc = bpm * (1.0f / (60.0f * 344.53f)); }
          for (int v = 0; v < 2; v++) {
              const bool can = gv.wander && bt.run && gv.part_on[1] && !ac.mute[v] && !AC_IS_PAD(ac.eng[v]) && gv.w_touch[v][0] < 100;
              if (!can) gv.lfo[v].bars = 0;
              else if (newbar) {
                  if (gv.lfo[v].bars) gv.lfo[v].bars--;
                  else if (gv.lfo[v].amt <= 0.0f) {
                      gst.lr ^= gst.lr << 13; gst.lr ^= gst.lr >> 17; gst.lr ^= gst.lr << 5;
                      static const uint16_t k_ch[4] = { 0, 30, 50, 80 };                // in 1000 a bar: about once in 33 / 20 / 12 bars a line
                      if ((gst.lr >> 8) % 1000u < (uint32_t)k_ch[gv.wander & 3] * (uint32_t)GT(GT_LFO) / 100u) {
                          static const float k_beats[4] = { 4.0f, 2.0f, 8.0f, 1.0f };
                          static const float k_dep[4] = { 0.0f, 18.0f, 30.0f, 44.0f };
                          gv.lfo[v].beats = k_beats[(gst.lr >> 20) & 3];
                          gv.lfo[v].bars = (gst.lr >> 24) & 1 ? 8 : 4;
                          gv.lfo[v].depth = k_dep[gv.wander & 3];
                          gv.lfo[v].ph = 0.0f;
                          if (gv.lfo_n < 65000) gv.lfo_n++;
                      }
                  }
              }
              float *const a = &gv.lfo[v].amt;
              if (gv.lfo[v].bars) { *a += 1.0f / 344.0f; if (*a > 1.0f) *a = 1.0f; }
              else if (*a > 0.0f) { *a -= 1.0f / 344.0f; if (*a < 0.0f) *a = 0.0f; }
              if (*a > 0.0f) { gv.lfo[v].ph += gst.cyc / gv.lfo[v].beats; if (gv.lfo[v].ph >= 1.0f) gv.lfo[v].ph -= 1.0f; }
          }
        }
        // ...and the arranger's hand on the same four pots (see w_i0): not on a pad line, and not on a pot just moved
        float woff[2][4];
        { static const float k_lvl[4] = { 0.0f, 0.5f, 0.75f, 1.0f };
          const float in = gv.arr_bars ? gv.w_i0 + (gv.w_i1 - gv.w_i0) * (float)(bt.step < 0 ? 0 : bt.step) * (1.0f / 16.0f) : 0.0f;
          const float up = in > 0.0f ? in : 0.0f, lv = k_lvl[gv.wander & 3] * GT(GT_W_BIAS) * 0.01f;
          const float bias[4] = { in * 24.0f * lv, up * 18.0f * lv, up * 12.0f * lv, in * 14.0f * lv };
          for (int v = 0; v < 2; v++) for (int d = 0; d < 4; d++) {
              const int t = gv.w_touch[v][d];
              const float yield = AC_IS_PAD(ac.eng[v]) || t >= 100 ? 0.0f : 1.0f - (float)t * 0.01f;
              // AN OFFSET ON THE KNOB, and the knob stays in charge (Arlo 12-12: "the knobs don't seem to be doing much
              // any more"): the movement shrinks as the pot nears the end it is moving toward, so a knob all the way
              // down stays down and one all the way up stays up
              float o = gv.w_off[v][d] + bias[d] * yield; const float pot = (float)ac.pot[v][d];
              if ((d == 0 || d == 2) && gv.lfo[v].amt > 0.0f) {                       // the LFO: cutoff, and the envelope's reach with it at a third
                  const float x = gv.lfo[v].ph, s = x < 0.5f ? 16.0f * x * (0.5f - x) : -16.0f * (x - 0.5f) * (1.0f - x);
                  o += s * gv.lfo[v].depth * gv.lfo[v].amt * yield * (d ? 0.33f : 1.0f);
              }
              const float room = (o > 0.0f ? 127.0f - pot : pot) * (1.0f / 48.0f);
              woff[v][d] = o * (room < 1.0f ? room : 1.0f);
          }
        }
        aoff[0] += woff[0][0]; aoff[1] += woff[1][0];
        for (int v = 0; v < 2; v++) for (int d = 1; d < 4; d++) { float e = (float)ac.ext_off[v][d] + woff[v][d]; ac.ext_off[v][d] = (int8_t)(e < -100.0f ? -100.0f : e > 100.0f ? 100.0f : e); }
        for (int v = 0; v < 2; v++) { float e = (float)ac.ext_off[v][0] + aoff[v]; ac.ext_off[v][0] = (int8_t)(e < -100.0f ? -100.0f : e > 100.0f ? 100.0f : e); }
        const int kit = bt.kit == BT_909;
        if (kit != gv.mod_kit) {                         // drum destinations by name, per kit
            gv.mod_kit = (int8_t)kit;
            for (int m = 0; m < BT_MODS; m++) {
                int t, i;
                if (bt_find_pot(kit, k_drum_dest[m].trk, k_drum_dest[m].pot, &t, &i)) { bt.mod[m].trk = (int8_t)t; bt.mod[m].pot = (int8_t)i; }
                else bt.mod[m].trk = -1;
            }
        }
        // DRUM FX, the slow part: the kit's voices follow the track's energy (the arranger's intensity, as the
        // knob wander uses it). Hats open toward a build and tighten in a break, the kick rings longer at the
        // top, the snare's tone drifts over 32 bars.
        float dmv[BT_MODS] = { 0 };
        if (gv.arr_bars && gv.dfx) {
            static const float k_dl[4] = { 0.0f, 0.5f, 0.75f, 1.0f };
            const float lv = k_dl[gv.dfx & 3], st16 = (float)(bt.step < 0 ? 0 : bt.step) * (1.0f / 16.0f);
            const float in = gv.w_i0 + (gv.w_i1 - gv.w_i0) * st16;
            const float x = (float)(int32_t)((uint32_t)(((float)(gv.arr_total & 31u) + st16) * (4294967296.0f / 32.0f))) * (1.0f / 2147483648.0f);
            dmv[0] = (in > 0.0f ? in : 0.0f) * GT(GT_DFX_BD) * 0.01f * lv;
            dmv[2] = GT(GT_DFX_SD) * 0.01f * lv * 4.0f * x * (1.0f - (x < 0.0f ? -x : x));
            dmv[3] = dmv[4] = in * GT(GT_DFX_HAT) * 0.01f * lv;
        }
        for (int m = 0; m < BT_MODS; m++) bt.mod[m].off = cv[k_drum_dest[m].d] * 0.5f + dmv[m];
        bt.swing_off = (int8_t)(cv[GC_SWING] * 50.0f);
        // Beat Density: the source's MIDDLE is no change (0 V on a +-5 V jack, noon on a knob), its ends -+50.
        // A change of 4 or more redoes the beat, at most every 50 ms (beat_build is not free).
        {   static uint8_t s_wait; int off = 0;
            const int sc = cvmtx_src(&gv.cmtx, GC_DENS);
            if (sc >= 0 && sc != gv.cmtx.skip_src && gv.cmtx.mode[GC_DENS] != CVM_ABS) off = (int)(gv.cmtx.amt[GC_DENS] * (cvmtx_cv01(&gv.cmtx, cvm, sc) - 0.5f) * 100.0f);
            if (s_wait) s_wait--;
            else if (off - gv.dens_off >= 4 || gv.dens_off - off >= 4 || (sc < 0 && gv.dens_off)) { gv.dens_off = (int8_t)off; gv.dens_ask = true; s_wait = 17; }
        }
        gv.lvl_off[0] = cv[GC_DRUM_LVL] * 100.0f;
        gv.lvl_off[1] = cv[GC_ACID_LVL] * 100.0f;
        // Transpose: +-100% = +-2 octaves, in semitones, on the next note of both lines
        { float s = cv[GC_TRANSP] * 24.0f; ac.host_transpose = (int8_t)(s < 0.0f ? s - 0.5f : s + 0.5f); }
        // A line's own transpose. From CV1 / CV2 it is 1 V/oct (49 counts a semitone above the jack's rest level,
        // times the amount); from any other source the middle is no change and the ends -+24. Semitones, and a
        // new one is taken only once the CV is well inside it (no flicker on a boundary).
        for (int v = 0; v < 2; v++) {
            static float s_last[2];
            const int d = GC_A_TR + v, sc = cvmtx_src(&gv.cmtx, d);
            float x = 0.0f;
            if (sc >= 0 && sc != gv.cmtx.skip_src && gv.cmtx.mode[d] != CVM_ABS) {
                const float c = cvmtx_cv01(&gv.cmtx, cvm, sc), a = gv.cmtx.amt[d];
                // (CV1 / CV2: NOT the widget's floor, which creeps up under a held voltage and would let a held
                //  transpose sink back to nothing in seconds. The reference is the lowest level seen since the
                //  machine started: the resting jack, or a sequence's lowest note.)
                if (sc < 2 && cvm[sc] < gv.tr_ref[sc]) gv.tr_ref[sc] = (int16_t)cvm[sc];
                x = sc < 2 ? a * (float)(cvm[sc] - gv.tr_ref[sc]) * (1.0f / 49.0f) : a * (c - 0.5f) * 48.0f;
            }
            if (x - s_last[v] > 0.65f || s_last[v] - x > 0.65f || (x == 0.0f && s_last[v] != 0.0f)) s_last[v] = x < 0.0f ? (float)(int)(x - 0.5f) : (float)(int)(x + 0.5f);
            ac.host_tr[v] = (int8_t)(s_last[v] < -48.0f ? -48.0f : s_last[v] > 60.0f ? 60.0f : s_last[v]);
        }
        // Line A's note density: the middle of the source is no change (with a small dead band, a resting jack is
        // never exactly centred), the ends -+100. (The clock's own jack reads as nothing: skip_src.)
        {   const int sc = cvmtx_src(&gv.cmtx, GC_A_DENS); float x = 0.0f;
            if (sc >= 0 && sc != gv.cmtx.skip_src && gv.cmtx.mode[GC_A_DENS] != CVM_ABS) {
                x = cvmtx_cv01(&gv.cmtx, cvm, sc) - 0.5f;
                x = x > 0.05f ? x - 0.05f : x < -0.05f ? x + 0.05f : 0.0f;
                x *= gv.cmtx.amt[GC_A_DENS] * (100.0f / 0.45f);
            }
            ac.host_dens[0] = (int8_t)(x < -100.0f ? -100.0f : x > 100.0f ? 100.0f : x); ac.host_dens[1] = 0;
        }
        // Beat: the bank laid along the CV (100% = all of it). A beat loads when the CV moves
        // into another slot, with a third of a slot of hysteresis; a still CV leaves the grid alone.
        if (gv.blocks > 1400 && cvmtx_src(&gv.cmtx, GC_BEAT) >= 0 && clock_core_src() != cvmtx_src(&gv.cmtx, GC_BEAT)) {
            float p = cv[GC_BEAT]; if (p < 0.0f) p = -p;
            p *= (float)gv_bank_n();
            int q = gv.cv_beat;
            if (q < 0 || p < (float)q - 0.33f || p > (float)q + 1.33f) {
                q = (int)p; if (q >= gv_bank_n()) q = gv_bank_n() - 1;
                if (gv.cv_beat >= 0 && q != gv.cv_beat) gv_bank_load(q);
                gv.cv_beat = (int8_t)q;
            }
        } else gv.cv_beat = -1;
    }

#ifdef ESP_PLATFORM
    { static int n; if (++n >= 64) { n = 0; gv.stack_free = (int)uxTaskGetStackHighWaterMark(NULL); } }
#endif
    // TR2 belongs to the page: a new beat on the drum grid, a new line on the 303's
    {
        uint8_t pressed = gst.prev & (~io->trig_level) & 0x03;
        gst.prev = io->trig_level;
        // TR2 IS THE LOOP on every page (Arlo 12-19; a new line is the encoder press, a new beat the hub row).
        // A tap turns it on and the next tap off (on the release, but the window is where the PRESS was).
        // Held half a second it steps what the loop holds instead: all > drums > line A > line B.
        ac.host_tr2_off = true;
        {   static uint16_t s_dn[2]; uint8_t h = 0;                 // (the UI: which buttons are being HELD)
            for (int t = 0; t < 2; t++) { if (!(io->trig_level & (1 << t))) { if (s_dn[t] < 60000) s_dn[t]++; } else s_dn[t] = 0; if (s_dn[t] > 200) h |= (uint8_t)(1 << t); }
            gv.tr_held = h; }
        if (!bt.run && gv.sl_on) gv_sl_set(false, 0, 0);
        if (pressed & 2) { gst.tr2_held = 1; gst.p_bi = bt.last_idx; gst.p_ai = ac.have_idx ? ac.last_idx : bt.last_idx; }
        else if (gst.tr2_held && !(io->trig_level & 2)) {
            if (gst.tr2_held < 60000) gst.tr2_held++;
            if (gst.tr2_held == 690) { gv.sl_tgt = (uint8_t)((gv.sl_tgt + 1) & 3); gv_sl_apply(); machine_state_dirty(); }
        } else if (gst.tr2_held) {
            if (gst.tr2_held < 690) gv_sl_set(!gv.sl_on, gst.p_bi, gst.p_ai);
            gst.tr2_held = 0;
        }
    }
    // AN EXTERNAL CLOCK IS THE TRANSPORT (Arlo 12-11): Groove starts when a patched
    // clock locks and stops when it goes quiet. Run / TR1 still work by hand in
    // between; the internal clock never starts or stops anything.
    {   const int cs = clock_core_src();
        const uint8_t now = (cs >= 0 && cs <= CLK_SRC_AUDIO) ? (clock_core()->clk.locked ? 2 : 1) : 0;
        // (the first second is left alone: the saved Run setting loads just after start. Then a clock that is
        //  ALREADY locked counts as having just locked: selecting Groove beside a running clock used to wait
        //  for the clock to stop and start again)
        if (gv.blocks > 1400) {
            if (now == 2 && !gv.clk_seen && !bt.run) { bt.run = true; machine_state_dirty(); }
            else if (now && gv.clk_seen && now != gv.clk_seen) { bt.run = now == 2; machine_state_dirty(); }
            gv.clk_seen = now;
        }
    }
    bt.silent = !gv.part_on[0];
    ac.silent = !gv.part_on[1];
    float l[N], r[N], mix[N];
    int64_t t1 = GV_T();
    { const int d = GV_DSRC(); bt.host_noseq = d && gv_loop_ok(d - 1); }
    bt.host_retrig = 1;
    bt_engine_block(l, r, io, true, gv.focus == GV_F_DRUMS);   // TR1 = start / restart on the one, hold = stop: taken by the drums...
    { if (bt.retrig_seq != gst.rt) { gst.rt = bt.retrig_seq; ac.pulse0 = bt.pulse0; ac.have_idx = false; ac.rebar = 1; } }   // ...and the lines restart with them
    {   // a sampled loop in place of the kit (it goes through the arranger's highpass with the drums)
        if (!bt.host_noseq || !bt.run || bt.silent) gv_loop_cut();
        float lp[N];
        memset(lp, 0, sizeof(lp));
        if (gv_loop_render(lp, N)) for (int f = 0; f < N; f++) { const float x = lp[f] * 26000.0f; l[f] += x; r[f] += x; }
    }
    gv_dfx_block(l, r, N, bt.run ? bt.step : -1, ac.step_frames > 100 ? ac.step_frames : 5000);   // the arranger's drum FX move, if this bar has one
    if (gv.dhp_a > 0.0f) {                                     // the arranger's build: the drums lose their bottom
        const float a = gv.dhp_a;
        float zl = gv.dhp_z[0], zr = gv.dhp_z[1];
        for (int f = 0; f < N; f++) { zl += (l[f] - zl) * a; l[f] -= zl; zr += (r[f] - zr) * a; r[f] -= zr; }
        gv.dhp_z[0] = zl; gv.dhp_z[1] = zr;
    } else gv.dhp_z[0] = gv.dhp_z[1] = 0.0f;
    int64_t t2 = GV_T();
    ac.run = bt.run;                                           // ...and the line follows
    // the 303 oversamples unless that would run the loop late: drive on, or both
    // lines playing (measured 12-10: full + drive 613 us = late, lite + drive 540)
    // (with the drums switched off there is room for everything at full quality)
    if (gv.lite_auto) ac.lite = gv.part_on[0] && (ac.pot[0][8] > 0 || ac.pot[1][8] > 0 || !ac.mute[1]);
    ac.swing = (uint8_t)BT_SWING_EFF();
    // the two lines have a fader each (square law, 100 = unity); the 303 bus itself is at unity
    ac.host_gain_on = true;
    // LINE BALANCE BY WHAT IS PLAYING (Arlo 12-13). The two faders are set for a 303 beside a string; when a peak
    // turns the string line into a second 303 it came in low, so there the second one comes up ("dual", 6 dB) and
    // the first goes down a touch (a quarter of it); and a 303 beside a pad line sits a little higher ("solo", 1 dB).
    // The trims glide (about 40 ms): a step in gain at the section line would click.
    {
      const int key = (gv_arr_borrowed(0) ? 1 : 0) | (gv_arr_borrowed(1) ? 2 : 0) | (AC_IS_PAD(ac.eng[0]) ? 4 : 0) | (AC_IS_PAD(ac.eng[1]) ? 8 : 0)
                    | (gv.tn[GT_DUAL] << 4) | (gv.tn[GT_SOLO] << 12);
      if (key != gst.key) {
          gst.key = key;
          for (int v = 0; v < 2; v++) {
              float db = 0.0f;
              if (!AC_IS_PAD(ac.eng[v])) {
                  if (gv_arr_borrowed(v)) db = (float)gv.tn[GT_DUAL] * 0.1f;                       // the second 303
                  else if (gv_arr_borrowed(1 - v)) db = (float)gv.tn[GT_DUAL] * -0.025f;            // the first, beside it
                  else if (AC_IS_PAD(ac.eng[1 - v])) db = (float)gv.tn[GT_SOLO] * 0.1f;            // the one 303 beside a pad
              }
              gst.tg[v] = fm_exp2f(db * (1.0f / 6.0206f));
          }
      }
      for (int v = 0; v < 2; v++) gst.tr[v] += (gst.tg[v] - gst.tr[v]) * 0.02f;
      ac.host_gain[0] = (float)gv.level[GVM_ACID] * (float)gv.level[GVM_ACID] * (1.0f / 10000.0f) * gst.tr[0];
      ac.host_gain[1] = (float)gv.level[GVM_ACIDB] * (float)gv.level[GVM_ACIDB] * (1.0f / 10000.0f) * gst.tr[1];
    }
    ac_engine_block(mix, io, false, gv.focus == GV_F_ACID);
    gv_pat_block();                                            // pattern changes land on the bar line
    int64_t t3 = GV_T();
    const float sq = 1.0f / 10000.0f;
    const float gm = (float)gv.level[GVM_MASTER] * (float)gv.level[GVM_MASTER] * sq;
    float ld = (float)gv.level[GVM_DRUMS] + gv.lvl_off[0], la = 100.0f + gv.lvl_off[1];
    ld = ld < 0.0f ? 0.0f : ld > 127.0f ? 127.0f : ld;
    la = la < 0.0f ? 0.0f : la > 127.0f ? 127.0f : la;
    float sfx[N];
    const bool sfx_on = gv_sfx_render(sfx, N);
    const float gs = sfx_on ? 32767.0f * gm * GT(GT_SFX_LVL) * 0.01f : 0.0f;
    const float gd = ld * ld * sq * gm;
    const float ga = la * la * sq * gm;
    float pk = gv.peak * 32767.0f;
    for (int f = 0; f < N; f++) {
        float a = mix[f] * ga + (sfx_on ? sfx[f] * gs : 0.0f), x = l[f] * gd + a, y = r[f] * gd + a, m;
        m = x < 0 ? -x : x; if (m > pk) pk = m;
        m = y < 0 ? -y : y; if (m > pk) pk = m;
        l[f] = x; r[f] = y;
    }
    // THE LINE INPUT (see GV_IG_* in groove_priv.h), after the parts' faders. The fader at 0 costs nothing.
    if (gv.level[GVM_IN]) {
        const float gi = (float)gv.level[GVM_IN] * (float)gv.level[GVM_IN] * sq * gm * (1.0f / 65536.0f);
        const int mode = gv.in_gate, st = bt.step;
        float tgt = 1.0f;                                    // stopped, or between patterns: open
        if (bt.run && st >= 0 && st < 16) {
            const int kit = bt.kit ? 1 : 0;
            if (mode == GV_IG_CH) tgt = (bt.on[kit][kit ? 7 : 10] >> st) & 1u ? 1.0f : 0.0f;       // 909 CH OH = 7 8, 808 OH CH = 9 10
            else if (mode == GV_IG_OH) tgt = (bt.on[kit][kit ? 8 : 9] >> st) & 1u ? 1.0f : 0.0f;
            else if (mode == GV_IG_A || mode == GV_IG_B) tgt = bstep_gate(&ac.line[mode - GV_IG_A].step[st]) ? 1.0f : 0.0f;
        }
        if (bt.kick_seq != gv.seen_kick_in) { gv.seen_kick_in = bt.kick_seq; if (mode == GV_IG_PUMP) gv.in_att = 96; }
        if (mode != GV_IG_PUMP) { gv.in_att = 0; gv.in_duck = 0.0f; }
        // the duck comes back over about a step and a half, so the off-beat is clear of it
        const float rel = 1.0f - 1.0f / (1.5f * (float)(ac.step_frames > 1000 ? ac.step_frames : 5000));
        float e = gv.in_env, dk = gv.in_duck; int att = gv.in_att;
        for (int f = 0; f < N; f++) {
            e += (tgt - e) * (tgt > e ? 0.03f : 0.004f);     // opens in ~1 ms, closes in ~6: no click, and a tail
            if (att > 0) { att--; dk += (1.0f - dk) * 0.05f; } else dk *= rel;
            const float g = gi * e * (1.0f - dk);
            float x = l[f] + (float)in[f * 2] * g, y = r[f] + (float)in[f * 2 + 1] * g, m;
            m = x < 0 ? -x : x; if (m > pk) pk = m;
            m = y < 0 ? -y : y; if (m > pk) pk = m;
            l[f] = x; r[f] = y;
        }
        gv.in_env = e < 1e-6f ? 0.0f : e; gv.in_duck = dk < 1e-6f ? 0.0f : dk; gv.in_att = att;
    }
    gv.peak = pk * (1.0f / 32767.0f);
    // master bus: compressor (keyed by the kick for PUMP), filter, limiter. Skipped
    // sample for sample while all three are off.
    if (bt.kick_seq != gv.seen_kick) { gv.seen_kick = bt.kick_seq; master_key(&gv.mst, bt.kit == BT_909 ? 0 : 1, bt.kick_vel); }
    if (gv.mst.comp_on || gv.mst.pot[MST_MODE] || gv.mst.pot[MST_LIMIT]) {
        for (int f = 0; f < N; f++) { l[f] *= (1.0f / 32768.0f); r[f] *= (1.0f / 32768.0f); }
        master_process_st(&gv.mst, l, r, N, 1.0f);
        for (int f = 0; f < N; f++) { l[f] *= 32768.0f; r[f] *= 32768.0f; }
    }
    bt_out_block(l, r, out);                             // FX1 > FX2 > limiter
    {   int64_t t4 = GV_T(); uint32_t d[4] = { (uint32_t)(t1 - t0), (uint32_t)(t2 - t1), (uint32_t)(t3 - t2), (uint32_t)(t4 - t3) };
        for (int i = 0; i < 4; i++) gv.t_us[i] += ((int32_t)(d[i] * 256u) - (int32_t)gv.t_us[i]) / 256;     // x256, ~0.2 s average
        {   // the costliest 16 blocks in a row (12 ms: what the output buffer cannot ride out), by stage, and
            // what the arranger was doing then (12-12: scratchy in a build). One block alone says little:
            // the engines do their control work every fourth block, so blocks are uneven by design.
            for (int i = 0; i < 4; i++) gst.acc[i] += d[i];
            if (++gst.acc_n >= 16) {
                const uint32_t tot = (gst.acc[0] + gst.acc[1] + gst.acc[2] + gst.acc[3]) / 16u;
                if (tot > 640u && gv.t_over < 65000) gv.t_over++;
                // THE FAST GUARD (12-13). The governor below works a beat at a time on a slow average, and the bar
                // before a section change (drum fill + 303 fill + riser, 680 us measured) was over before it looked:
                // Arlo heard "big scratchy sounds on some transitions". The output buffer forgives about 8 ms of
                // lateness, so the lateness itself is counted here, and past 1.5 ms one more tier of drum rows
                // (fill hits too) is left out at once. A tier comes back after two seconds with nothing owed.
                {
                  gst.owed += ((int32_t)tot - 630) * 16;
                  if (gst.owed < 0) gst.owed = 0;
                  // (same day: it gave the rows back after 2 s, the same bar came round and ran late again, and Arlo
                  //  heard "lots of scratchiness". Now 1 ms trips it and a tier stays out 16 s: about eight bars.)
                  if (gst.owed > 1000) {
                      if (bt.host_shed < 3) { bt.host_shed++; if (gv.t_rush < 65000) gv.t_rush++; }
                      gst.owed = 0; gst.hold = 1378;
                  } else if (bt.host_shed) {
                      if (gst.owed > 0 && gst.hold < 344) gst.hold = 344;
                      else if (gst.hold && --gst.hold == 0) { bt.host_shed--; gst.hold = 1378; }
                  }
                }
                if (tot > (uint32_t)gv.t_wst[0] + gv.t_wst[1] + gv.t_wst[2] + gv.t_wst[3]) {
                    for (int i = 0; i < 4; i++) gv.t_wst[i] = (uint16_t)(gst.acc[i] / 16u);
                    gv.t_wst[4] = (uint16_t)gv.pat_cur; gv.t_wst[5] = (uint16_t)gv.arr_count; gv.t_wst[6] = gv.dfx_move;
                    gv.t_wst[7] = bt.host_build; gv.t_wst[8] = (uint16_t)(bt.host_fill * 10 + ac.host_fill);
                }
                gst.acc[0] = gst.acc[1] = gst.acc[2] = gst.acc[3] = 0; gst.acc_n = 0;
            }
        }
        // THE DRUM LOAD GOVERNOR. A tom costs ~100 us of the 726 us block and an
        // 808 cymbal 230 (measured 2026-12-10), so a busy beat beside two 303s and
        // the master runs the loop late, which is heard as scratchy dropouts. Once
        // a beat, if the drums averaged over what the other parts leave them, one
        // more tier of rows is left out (bt.shed). It comes back when the pattern
        // changes or the other parts get cheaper. A cost reading alone would flap
        // (the reading falls BECAUSE the rows went), so on that evidence a tier is
        // given back only after two quiet bars with 150 us to spare, and at most
        // twice a pattern: enough to undo a shed taken on a kit switch's transient.
        // (Both kits run from IRAM since 12-10 and cost about a third less.)
        gv.gov_sum += d[1]; gv.gov_n++;
        const int kit = bt.kit ? 1 : 0;
        uint32_t h = (uint32_t)kit + 1u;
        for (int t = 0; t < BT_TRACKS; t++) h = h * 31u + bt.on[kit][t];
        const int budget = 565 - (int)((gv.t_us[0] + gv.t_us[2] + gv.t_us[3]) / 256u);    // 726 less the loop's own ~90 and a margin (600 until 12-13: a dense
                                                                                          // pattern averaged under it while its loud beats ran the loop late)
        if (h != gv.gov_hash || (bt.shed && budget > gv.gov_budget + 60)) { gv.gov_hash = h; bt.shed = 0; gv.gov_sum = 0; gv.gov_n = 0; gv.gov_step = (int8_t)bt.step; gv.gov_skip = 2; gv.gov_quiet = 0; gv.gov_back = 0; }
        if ((bt.step & 3) == 0 && bt.step != gv.gov_step) {                 // a beat has gone by
            gv.gov_step = (int8_t)bt.step;
            const int avg = gv.gov_n > 200 ? (int)(gv.gov_sum / gv.gov_n) : -1;
            if (gv.gov_skip) { gv.gov_skip--; }                             // the old kit's tails are still ringing
            else if (bt.shed && avg >= 0 && avg < budget - 150) {
                if (++gv.gov_quiet >= 8 && gv.gov_back < 2) { bt.shed--; gv.gov_back++; gv.gov_quiet = 0; gv.gov_skip = 1; }
            }
            else if (avg > budget) {
                gv.gov_quiet = 0;
                // the next tier that has hits in this pattern (a tier with none would thin nothing)
                for (int tier = bt.shed + 1; tier <= 3; tier++) {
                    bool hits = false;
                    for (int t = 0; t < BT_TRACKS; t++) if (bt_tier[kit][t] == tier && bt.on[kit][t]) hits = true;
                    if (hits) { bt.shed = (uint8_t)tier; gv.gov_budget = (int16_t)budget; break; }
                }
            }
            gv.gov_sum = 0; gv.gov_n = 0;
        }
    }
}

static cJSON *groove_preset_save(void)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddItemToObject(o, "drums", machine_beats.preset_save());
    cJSON *an = machine_acid.preset_save();
    {   // a pad the arranger's peak has borrowed as a second 303 is saved as the pad it is
        // (12-11: a power-off in a peak left the line a 303 for good)
        cJSON *ls = an ? cJSON_GetObjectItemCaseSensitive(an, "lines") : NULL;
        for (int v = 0; v < 2 && ls; v++) {
            cJSON *l = cJSON_GetArrayItem(ls, v), *e = l ? cJSON_GetObjectItemCaseSensitive(l, "eng") : NULL;
            if (e && gv_arr_borrowed(v)) cJSON_SetNumberValue(e, gv_arr_borrowed(v));
        }
    }
    cJSON_AddItemToObject(o, "acid", an);
    cJSON_AddNumberToObject(o, "dlvl", gv.level[GVM_DRUMS]);
    cJSON_AddNumberToObject(o, "alvl", gv.level[GVM_ACID]);
    cJSON_AddNumberToObject(o, "blvl", gv.level[GVM_ACIDB]);
    cJSON_AddNumberToObject(o, "ilvl", gv.level[GVM_IN]);
    cJSON_AddNumberToObject(o, "igate", gv.in_gate);
    cJSON_AddNumberToObject(o, "mlvl", gv.level[GVM_MASTER]);
    cJSON_AddNumberToObject(o, "pmp", gv.level[GVM_PUMP]);
    cJSON_AddNumberToObject(o, "bdens", gv.beat_dens);
    gv_beat_gen_save(o);
    cJSON_AddNumberToObject(o, "lpn", gv.sl_li);
    cJSON_AddNumberToObject(o, "lpt", gv.sl_tgt);
    cJSON_AddBoolToObject(o, "lps", gv.sl_stay);
    cJSON_AddNumberToObject(o, "lpon", gv.sl_on);          // read-only: is the loop on
    { int t[MST_NPARAMS]; for (int i = 0; i < MST_NPARAMS; i++) t[i] = gv.mst_want[i] >= 0 ? gv.mst_want[i] : gv.mst.pot[i]; cJSON_AddItemToObject(o, "mst", cJSON_CreateIntArray(t, MST_NPARAMS)); }
    gv_pat_save(o);
    { cJSON *la = cJSON_AddArrayToObject(o, "loops"); for (int i = 0; i < GV_LOOPS; i++) cJSON_AddItemToArray(la, cJSON_CreateString(gv_loop_name(i))); }
    cJSON_AddNumberToObject(o, "dsrc", gv.dsrc);
    cJSON_AddBoolToObject(o, "ltape", gv.loop_tape);
    cJSON_AddBoolToObject(o, "don", gv.part_on[0]);
    cJSON_AddBoolToObject(o, "aon", gv.part_on[1]);
    cvmtx_save(&gv.cmtx, o);
    cJSON_AddBoolToObject(o, "liten", ac.lite);                // what it is running now (read-only)
    cJSON_AddNumberToObject(o, "stk", gv.stack_free);
    cJSON_AddNumberToObject(o, "shed", bt.shed);
    cJSON_AddNumberToObject(o, "blk", (double)gv.blocks);
#ifdef ESP_PLATFORM
    { extern volatile uint32_t g_audio_ovh[5]; int t[5]; for (int i = 0; i < 5; i++) t[i] = (int)(g_audio_ovh[i] / 256u); cJSON_AddItemToObject(o, "ovh", cJSON_CreateIntArray(t, 5)); }
#endif
#ifdef ESP_PLATFORM
    cJSON_AddNumberToObject(o, "tms", (double)(esp_timer_get_time() / 1000));
#endif
    { int t[8]; for (int i = 0; i < 8; i++) t[i] = (int)gv.w_off[i >> 2][i & 3]; cJSON_AddItemToObject(o, "wdr", cJSON_CreateIntArray(t, 8)); cJSON_AddNumberToObject(o, "recst", gv.rec); cJSON_AddNumberToObject(o, "recbars", gv.rec_bars); cJSON_AddNumberToObject(o, "win", (int)(gv.w_i1 * 100.0f)); }   // the knob wander right now, pot units: line A cut/res/env/dec, line B (diagnostic)
    { int t[4]; for (int i = 0; i < 4; i++) t[i] = (int)(gv.t_us[i] / 256u); cJSON_AddItemToObject(o, "tus", cJSON_CreateIntArray(t, 4)); }
    { int t[10]; for (int i = 0; i < 9; i++) { t[i] = gv.t_wst[i]; } t[9] = gv.t_over; cJSON_AddItemToObject(o, "wst", cJSON_CreateIntArray(t, 10)); cJSON_AddNumberToObject(o, "rush", gv.t_rush); }
    { int t[5] = { gv.lfo_n, gv.lfo[0].bars, (int)(gv.lfo[0].beats * gv.lfo[0].amt), gv.lfo[1].bars, (int)(gv.lfo[1].beats * gv.lfo[1].amt) }; cJSON_AddItemToObject(o, "wlfo", cJSON_CreateIntArray(t, 5)); }      // (cleared by posting "wst": the web card reads this state every 2 s)
    return o;
}

static void groove_preset_load(const cJSON *node)
{
    if (!node) return;
    const cJSON *j;
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "drums"))) machine_beats.preset_load(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "acid")))  machine_acid.preset_load(j);
    static const char *const k[GVM_N] = { "dlvl", "alvl", "mlvl", "pmp", "blvl", "ilvl" };
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "igate")) && cJSON_IsNumber(j)) gv.in_gate = (uint8_t)(j->valueint < 0 ? 0 : j->valueint >= GV_IG_N ? GV_IG_N - 1 : j->valueint);
    // a preset from before the lines had a fader each: B takes A's level
    // (a whole preset only: a post of "alvl" alone is the A fader moving, and it used to take B with it)
    if (!cJSON_GetObjectItemCaseSensitive(node, "blvl") && cJSON_GetObjectItemCaseSensitive(node, "drums") && (j = cJSON_GetObjectItemCaseSensitive(node, "alvl")) && cJSON_IsNumber(j))
        gv.level[GVM_ACIDB] = (uint8_t)(j->valueint < 0 ? 0 : j->valueint > 127 ? 127 : j->valueint);
    for (int d = 0; d < GVM_N; d++)
        if ((j = cJSON_GetObjectItemCaseSensitive(node, k[d])) && cJSON_IsNumber(j))
            gv.level[d] = (uint8_t)(j->valueint < 0 ? 0 : j->valueint > 127 ? 127 : j->valueint);
    // "litepin": true/false pins the mode (bench), anything else returns it to automatic
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "litepin"))) { gv.lite_auto = !cJSON_IsBool(j); if (cJSON_IsBool(j)) ac.lite = cJSON_IsTrue(j); }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "don")) && cJSON_IsBool(j)) gv.part_on[0] = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "aon")) && cJSON_IsBool(j)) gv.part_on[1] = cJSON_IsTrue(j);
    cvmtx_load(&gv.cmtx, node);
    {   // a map saved before Density was a destination: it starts on CV3, as a new one does
        const cJSON *ms = cJSON_GetObjectItemCaseSensitive(node, "mxs");
        if (cJSON_IsArray(ms)) gv_cv_defaults(cJSON_GetArraySize(ms));
    }
    gv_beat_gen_load(node);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lpt")) && cJSON_IsNumber(j)) gv.sl_tgt = (uint8_t)(j->valueint & 3);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lps")) && cJSON_IsBool(j)) gv.sl_stay = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "lpn")) && cJSON_IsNumber(j)) gv.sl_li = (uint8_t)(j->valueint < 0 ? 0 : j->valueint >= GV_SL_N ? GV_SL_N - 1 : j->valueint);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "bdens")) && cJSON_IsNumber(j)) { const uint8_t was = gv.beat_dens; gv.beat_dens = (uint8_t)(j->valueint < 0 ? 0 : j->valueint > 100 ? 100 : j->valueint); if (gv.beat_dens != was) gv.dens_ask = true; }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "mst")) && cJSON_IsArray(j))
        for (int i = 0; i < MST_NPARAMS; i++) {
            const cJSON *e = cJSON_GetArrayItem(j, i);
            // the macro pots last would overwrite the detail pots they stand for: they are not applied, only put back
            // for the Master page to show (it shows a macro's number while the detail pots still are what it set)
            if (cJSON_IsNumber(e) && (i == MST_COMP1 || i == MST_DJF)) gv.mst.pot[i] = (uint8_t)(e->valueint < 0 ? 0 : e->valueint > 127 ? 127 : e->valueint);
            if (cJSON_IsNumber(e) && i != MST_COMP1 && i != MST_DJF && i != MST_PUMP) gv.mst_want[i] = (int16_t)(e->valueint < 0 ? 0 : e->valueint > 127 ? 127 : e->valueint);
        }
    if (cJSON_GetObjectItemCaseSensitive(node, "wst")) { for (int i = 0; i < 9; i++) gv.t_wst[i] = 0; gv.t_over = 0; gv.t_rush = 0; }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "newbeat")) && cJSON_IsTrue(j)) gv_bank_ask(gv_bank_n());
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "bank")) && cJSON_IsNumber(j) && j->valueint >= 0 && j->valueint < gv_bank_n()) gv_bank_ask(j->valueint);        // remote: a bank beat by number
    // remote: the hub's pattern Copy / Paste / Clear (they act on the playing pattern)
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "song")) && cJSON_IsTrue(j)) gv_arr_song();
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "rec")) && cJSON_IsBool(j) && (cJSON_IsTrue(j) != (gv.rec == GV_REC_ARMED || gv.rec == GV_REC_ON))) gv_rec_toggle();   // remote: as the hub row
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "sfxtest")) && cJSON_IsNumber(j)) {      // bench: hear one on its own
        if (j->valueint == 1) gv_sfx_riser(88200);
        else if (j->valueint == 2) { gv_sfx_boom(1); gv_sfx_fall(1, 88200); }
        else if (j->valueint == 3) gv_sfx_ping(1, 93, 0);
        else if (j->valueint == 4) gv_sfx_ping(1, 93, 1);
    }
    // remote: one drum cell of the pattern playing, [row, step, accent]: a click toggles the step, an accent click
    // toggles its accent (on a rest: a step with an accent). One whole word a row, as the grid page writes it.
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "cell")) && cJSON_IsArray(j) && cJSON_GetArraySize(j) == 3) {
        const cJSON *a = cJSON_GetArrayItem(j, 0), *b = cJSON_GetArrayItem(j, 1), *c = cJSON_GetArrayItem(j, 2);
        if (cJSON_IsNumber(a) && cJSON_IsNumber(b) && cJSON_IsNumber(c) && a->valueint >= 0 && a->valueint < BT_TRACKS && b->valueint >= 0 && b->valueint < 16) {
            const int kit = bt.kit == BT_909, t = a->valueint; const uint16_t m = (uint16_t)(1u << b->valueint);
            uint16_t on = bt.on[kit][t], ac = bt.acc[kit][t];
            if (c->valueint) { if (on & m) ac ^= m; else { on |= m; ac |= m; } }
            else { on ^= m; if (!(on & m)) ac &= (uint16_t)~m; }
            bt.acc[kit][t] = (uint16_t)(ac & on); bt.on[kit][t] = on;
            bt.redraw_seq++;
        }
    }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "patcopy")) && cJSON_IsTrue(j)) gv_pat_copy();
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "patpaste")) && cJSON_IsTrue(j)) gv_pat_paste();
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "patclear")) && cJSON_IsTrue(j)) gv_pat_clear();
    gv_pat_load(node);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "loops")) && cJSON_IsArray(j))
        for (int i = 0; i < GV_LOOPS; i++) {
            const cJSON *e = cJSON_GetArrayItem(j, i);
            if (cJSON_IsString(e) && strcmp(e->valuestring, gv_loop_name(i))) gv_loop_load(i, e->valuestring);
        }
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "ltape")) && cJSON_IsBool(j)) gv.loop_tape = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(node, "dsrc")) && cJSON_IsNumber(j)) gv.dsrc = (uint8_t)(j->valueint < 0 ? 0 : j->valueint > GV_LOOPS ? GV_LOOPS : j->valueint);
    gv.mod_kit = -1;
    cvmtx_rearm(&gv.mtx);
}

extern const machine_ui_t groove_menu_ui;

static int gv_inputs(machine_input_t *o, int max)
{
    int n = 0;
    MI_ADD(mi("start / restart, hold = stop", 8));
    MI_ADD(mi("loop (hold: what it loops)", 9));
    return n;
}

const machine_t machine_groove = {
    .name = "Groove",
    .start = groove_start,
    .stop = groove_stop,
    .process = groove_process,
    .preset_save = groove_preset_save,
    .preset_load = groove_preset_load,
    .inputs = gv_inputs,
    .ui = &groove_menu_ui,
};
