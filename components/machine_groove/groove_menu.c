// Groove hub — the page between the acid line and the drum grid on the
// long-press walk: jumps to the four pages underneath, and the settings that
// belong to the pair rather than to either engine.
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "menusys.h"
#include "menu_types.h"
#include "menutft.h"
#include "ui_events.h"
#include "tft.h"
#include "tftspi.h"
#include "machine.h"
#include "clock.h"
#include "menu_config.h"
#include "setup_menu.h"
#include "clock_ui.h"
#include "machine_beats.h"
#include "machine_acid.h"
#include "beats_priv.h"
#include "acid_priv.h"
#include "knobstrip.h"
#include "groove_priv.h"
#include "sample_browser.h"
#include "sample_ram.h"

enum { H_DRUMS = 0, H_LINE, H_MIX, H_PAT, H_ARR, H_EVO, H_ALOOP, H_SFX, H_WANDER, H_DFX, H_REC, H_SONG, H_CHAIN, H_COPY, H_PASTE, H_CLEAR, H_NEWBEAT, H_DENS, H_DSRC, H_LOOP1, H_LOOP2, H_LOOP3, H_LOOP4, H_LPLAY, H_INGATE, H_MASTER, H_MATRIX, H_DSETUP, H_ASETUP, H_DON, H_AON, H_KIT, H_SWING, H_RUN, H_CLK, H_N };
static const setup_item_t gv_items[H_N] = {
    {"Drum Grid", ST_ACTION}, {"Acid Line", ST_ACTION}, {"Mixer", ST_ACTION},
    {"Pattern", ST_RANGE}, {"Arrange", ST_RANGE}, {"Next Tracks", ST_TOGGLE}, {"Arrange Loops", ST_TOGGLE}, {"Arrange SFX", ST_TOGGLE}, {"Knob Wander", ST_TOGGLE}, {"Drum FX", ST_TOGGLE}, {"Record", ST_ACTION}, {"Song From This", ST_ACTION}, {"Chain", ST_RANGE}, {"Copy Pattern", ST_ACTION}, {"Paste Pattern", ST_ACTION}, {"Clear Pattern", ST_ACTION},
    {"New Beat", ST_ACTION}, {"Beat Density", ST_RANGE},
    {"Drums From", ST_TOGGLE}, {"Loop 1", ST_ACTION}, {"Loop 2", ST_ACTION}, {"Loop 3", ST_ACTION}, {"Loop 4", ST_ACTION}, {"Loop Play", ST_TOGGLE}, {"Input Gate", ST_TOGGLE}, {"Master", ST_ACTION},
    {"CV Matrix", ST_ACTION}, {"Drum Setup", ST_ACTION}, {"Acid Setup", ST_ACTION},
    {"Drums", ST_TOGGLE}, {"303", ST_TOGGLE}, {"Kit", ST_TOGGLE}, {"Swing", ST_RANGE}, {"Run", ST_TOGGLE}, {"Clock Src", ST_TOGGLE},
};

static int s_loop_pick;                  // the loop slot the browser is filling
static void gv_val(int i, char *v, size_t n)
{
    switch (i) {
        case H_DRUMS: case H_LINE: case H_MIX: case H_MATRIX: case H_DSETUP: case H_ASETUP: case H_MASTER: snprintf(v, n, ">"); break;
        case H_PAT:
            if (gv.pat_next >= 0 && gv.pat_next != gv.pat_cur) snprintf(v, n, "%d > %d", gv.pat_cur + 1, gv.pat_next + 1);
            else snprintf(v, n, "%d", gv.pat_cur + 1);
            break;
        case H_ARR:   if (gv.arr_bars) snprintf(v, n, "%d bars", gv.arr_bars); else snprintf(v, n, "OFF"); break;
        case H_CHAIN: if (gv.chain_len > 1) snprintf(v, n, "1-%d", gv.chain_len); else snprintf(v, n, "OFF"); break;
        case H_NEWBEAT: snprintf(v, n, "press"); break;
        case H_COPY:  snprintf(v, n, "P%d", gv.pat_cur + 1); break;
        case H_PASTE: if (gv_pat_clip() >= 0) snprintf(v, n, "from P%d", gv_pat_clip() + 1); else snprintf(v, n, "-"); break;
        case H_CLEAR: snprintf(v, n, "press"); break;
        case H_SONG:  snprintf(v, n, "press"); break;
        case H_SFX:   snprintf(v, n, "%s", gv.sfx_off ? "OFF" : "ON"); break;
        case H_WANDER: { static const char *const k_w[4] = { "OFF", "Low", "Mid", "High" }; snprintf(v, n, "%s", k_w[gv.wander & 3]); } break;
        case H_DFX: { static const char *const k_w[4] = { "OFF", "Low", "Mid", "High" }; snprintf(v, n, "%s", k_w[gv.dfx & 3]); } break;
        case H_REC:   if (gv.rec == GV_REC_ARMED) snprintf(v, n, "armed"); else if (gv.rec == GV_REC_ON) snprintf(v, n, "REC %d", gv.rec_bars); else if (gv.rec == GV_REC_ENDING) snprintf(v, n, "ending"); else snprintf(v, n, "press"); break;
        case H_EVO:   snprintf(v, n, "%s", gv.arr_fixed ? "OFF" : "ON"); break;
        case H_ALOOP: snprintf(v, n, "%s", gv.arr_noloop ? "OFF" : "ON"); break;
        case H_DENS:  snprintf(v, n, "%d", gv.beat_dens); break;
        case H_LPLAY: snprintf(v, n, "%s", gv.loop_tape ? "Tape" : "Slice"); break;
        case H_INGATE: { static const char *const k_ig[GV_IG_N] = { "Open", "Pump", "Hat C", "Hat O", "303 A", "303 B" };
                         if (gv.level[GVM_IN]) snprintf(v, n, "%s", k_ig[gv.in_gate % GV_IG_N]); else snprintf(v, n, "%s (in 0)", k_ig[gv.in_gate % GV_IG_N]); }
            break;
        case H_DSRC:  if (gv.dsrc) snprintf(v, n, "Loop %d%s", gv.dsrc, gv_loop_ok(gv.dsrc - 1) ? "" : " (empty)"); else snprintf(v, n, "Kit"); break;
        case H_LOOP1: case H_LOOP2: case H_LOOP3: case H_LOOP4:
            if (gv_loop_ok(i - H_LOOP1)) snprintf(v, n, "%.8s %d", gv_loop_name(i - H_LOOP1), gv_loop_bpm(i - H_LOOP1)); else snprintf(v, n, "-"); break;
        case H_DON:   snprintf(v, n, "%s", gv.part_on[0] ? "ON" : "OFF"); break;
        case H_AON:   snprintf(v, n, "%s", gv.part_on[1] ? "ON" : "OFF"); break;
        case H_KIT:   snprintf(v, n, "%s", bt_kit_name(bt.kit)); break;
        case H_SWING: snprintf(v, n, "%d%%", 50 + bt.swing / 4); break;
        case H_RUN:   snprintf(v, n, "%s", bt.run ? "ON" : "OFF"); break;
        case H_CLK:   snprintf(v, n, "%s", clock_source_name(clock_core_src())); break;
    }
}

static void gv_adj(int i, int dir)
{
    int v;
    switch (i) {
        case H_PAT:   gv_pat_adj(dir); break;
        case H_ARR: {                                   // OFF, 8, 16, 32, 64 bars a pattern
            static const uint8_t k[5] = { 0, 8, 16, 32, 64 };
            int c = 0; for (int q = 0; q < 5; q++) if (k[q] == gv.arr_bars) c = q;
            c += dir; c = c < 0 ? 0 : c > 4 ? 4 : c;      // (a turn, both ways: as a press-to-step row 8 and 16 could not be reached)
            if (!gv.arr_bars && c) c = 3;               // switching on starts at 32
            gv.arr_bars = k[c]; gv.arr_count = 0; gv_pat_tag(); machine_state_dirty(); break; }
        case H_WANDER: gv.wander = (uint8_t)((gv.wander + dir + 4) & 3); machine_state_dirty(); break;
        case H_DFX: gv.dfx = (uint8_t)((gv.dfx + dir + 4) & 3); machine_state_dirty(); break;
        case H_EVO:   gv.arr_fixed = !gv.arr_fixed; machine_state_dirty(); break;
        case H_ALOOP: gv.arr_noloop = !gv.arr_noloop; if (gv.arr_noloop) gv.arr_dsrc = 0; gv_bank_tag(); machine_state_dirty(); break;
        case H_SFX:   gv.sfx_off = !gv.sfx_off; if (gv.sfx_off) gv_sfx_stop(); machine_state_dirty(); break;
        case H_CHAIN: v = gv.chain_len + dir; gv.chain_len = (uint8_t)(v < 1 ? 1 : v > GV_PATS ? GV_PATS : v); gv_pat_tag(); break;
        case H_LPLAY: gv.loop_tape = !gv.loop_tape; machine_state_dirty(); break;
        case H_INGATE: gv.in_gate = (uint8_t)((gv.in_gate + dir + GV_IG_N) % GV_IG_N); machine_state_dirty(); break;
        case H_DSRC:  gv.dsrc = (uint8_t)((gv.dsrc + dir + GV_LOOPS + 1) % (GV_LOOPS + 1)); gv_bank_tag(); machine_state_dirty(); break;
        case H_DENS:  v = gv.beat_dens + dir * 5; gv.beat_dens = (uint8_t)(v < 0 ? 0 : v > 100 ? 100 : v); break;
        case H_DON:   gv.part_on[0] = !gv.part_on[0]; break;
        case H_AON:   gv.part_on[1] = !gv.part_on[1]; break;
        case H_KIT:   bt.kit = bt.kit ? BT_808 : BT_909; break;
        case H_SWING: v = bt.swing + dir * 4; bt.swing = (uint8_t)(v < 0 ? 0 : v > 100 ? 100 : v); break;
        case H_RUN:   bt.run = !bt.run; break;
        case H_CLK:   clock_ui_cycle_src(dir); break;
    }
}

static int gv_action(int i)
{
    switch (i) {
        case H_DRUMS:  return M_BEATS_LIVE;
        case H_LINE:   return M_ACID_LIVE;
        case H_MIX:    return M_GROOVE_MIX;
        case H_MATRIX: return M_GROOVE_MATRIX;
        case H_MASTER: return M_GROOVE_MASTER;
        case H_NEWBEAT: gv_bank_ask(gv_bank_n()); return 0;
        case H_REC:   gv_rec_toggle(); return 0;
        case H_COPY:  gv_pat_copy(); return 0;
        case H_PASTE: gv_pat_paste(); return 0;
        case H_CLEAR: gv_pat_clear(); return 0;
        case H_SONG:  gv_arr_song(); return 0;
        case H_LOOP1: case H_LOOP2: case H_LOOP3: case H_LOOP4: s_loop_pick = i - H_LOOP1; return M_GROOVE_LOOP;
        case H_DSETUP: return M_BEATS_SETUP;
        case H_ASETUP: return M_ACID_SETUP;
    }
    return 0;
}

static setup_menu_t gv_setup = {
    .items = gv_items, .n = H_N,
    .title = "Groove",
    .aff_label = "Machine", .aff_target = M_MORE,
    .live_target = M_BEATS_LIVE,
    .render = gv_val, .adjust = gv_adj, .action = gv_action,
};

// the sample browser, filling a loop slot (a pick loads it and makes it this pattern's drums)
static int groove_loop_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    static char title[24];
    if (event == EV_ENTERED_MENU) {
        snprintf(title, sizeof(title), "Loop %d", s_loop_pick + 1);
        sample_browser_enter_dir(false, title, gv_loop_name(s_loop_pick), SAMPLE_DIR_LOOPS);
        return 0;
    }
    const int r = sample_browser_event(event);
    if (r == 1) {
        if (gv_loop_load(s_loop_pick, sample_browser_selected()) == 0) { gv.dsrc = (uint8_t)(s_loop_pick + 1); gv_bank_tag(); }
        machine_state_dirty();
        return M_GROOVE_HUB;
    }
    if (r == 2) return M_GROOVE_HUB;
    return 0;
}

static int groove_hub_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    return setup_menu_event(&gv_setup, event);
}

// ---- Mix: three faders, a peak meter, the knobs on K5..K7 --------------------
static const char *const k_ch[GVM_N] = { "Drums", "303 A", "Master", "Pump", "303 B", "Input" };
static const color_t k_ch_col[GVM_N] = { {255, 0, 0}, {0, 255, 0}, {255, 255, 255}, {255, 0, 220}, {50, 185, 255}, {255, 200, 0} };   // saturated RGB: drums red, 303 A green, 303 B blue
// left to right on the screen; the faders are indexed as the knob map has them
static const uint8_t k_ch_ord[GVM_N] = { GVM_DRUMS, GVM_ACID, GVM_ACIDB, GVM_IN, GVM_MASTER, GVM_PUMP };
static int ch_slot(int d) { for (int i = 0; i < GVM_N; i++) if (k_ch_ord[i] == d) return i; return 0; }
static kstrip_t s_strip;
static unsigned s_ch_sig[GVM_N];
static int s_meter_w = -1; static int s_meter_hold = 0, s_hold_n = 0;
// vertical faders, left to right as the knobs K5..K8, and the output meter on the right
#define MX_TOP 36
#define MX_H   124                  // fader travel, px
#define MX_COL 43                   // column pitch (six faders; it was 51 for five)
#define MX_X0  6
#define MX_FW  28                   // fader width (20 until 12-11: Arlo "widen the bars")
#define MT_X   272                  // meter
#define MT_W   14

static void mix_fader(int d, bool force)
{
    unsigned sig = gv.level[d] * 4u + (d == gv.sel ? 1u : 0u);
    if (!force && sig == s_ch_sig[d]) return;
    s_ch_sig[d] = sig;
    const int x = MX_X0 + ch_slot(d) * MX_COL, fx = x + (MX_COL - 8 - MX_FW) / 2;
    const bool sel = d == gv.sel;
    TFT_fillRect(x, 18, MX_COL - 4, 200 - 18 - 2, TFT_BLACK);
    color_t c = k_ch_col[d];
    if (!sel) c = (color_t){ (uint8_t)(c.r * 5 / 9), (uint8_t)(c.g * 5 / 9), (uint8_t)(c.b * 5 / 9) };
    // value above, name below
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _bg = TFT_BLACK; _fg = sel ? TFT_WHITE : (color_t){150, 154, 165};
    char b[8]; snprintf(b, sizeof(b), "%d", gv.level[d]);
    TFT_print(b, fx + MX_FW / 2 - TFT_getStringWidth(b) / 2, 20);
    TFT_print((char *)k_ch[d], fx + MX_FW / 2 - TFT_getStringWidth((char *)k_ch[d]) / 2, MX_TOP + MX_H + 8);
    TFT_setFont(DEFAULT_FONT, NULL);
    // the slot, the fill from the bottom, and a cap where the fader sits
    TFT_fillRect(fx, MX_TOP, MX_FW, MX_H, (color_t){34, 35, 40});
    int h = gv.level[d] * MX_H / 127;
    if (h > 0) TFT_fillRect(fx, MX_TOP + MX_H - h, MX_FW, h, c);
    TFT_fillRect(fx - 3, MX_TOP + MX_H - h - 2, MX_FW + 6, 4, sel ? TFT_WHITE : (color_t){170, 172, 180});
    if (d != GVM_PUMP)                                           // unity
        TFT_fillRect(fx - 6, MX_TOP + MX_H - 100 * MX_H / 127, 4, 1, (color_t){120, 122, 130});
    if (sel) TFT_fillRect(x + 2, MX_TOP + MX_H + 24, MX_COL - 12, 2, k_ch_col[d]);
}

// peak since the last tick, before the limiter: the bar turns amber where the
// limiter starts to bend (~-3 dBFS) and red at full scale; a tick holds the max
// Painted INCREMENTALLY: repainting the whole bar on every tick cost the audio
// task about one block a second on this page (measured 2026-12-10: 19 lost in
// 20 s here, none on the drum page). Only the rows between the old level and the
// new one are drawn, plus the hold tick's old and new rows.
#define MT_FS (MX_H * 4 / 5)
#define MT_KN (MT_FS * 7 / 10)
// rows lo..hi-1 (counted up from the bottom) as they look with the level at w
static void meter_rows(int lo, int hi, int w)
{
    const int yb = MX_TOP + MX_H;
    if (lo < 0) lo = 0;
    if (hi > MX_H) hi = MX_H;
    const int edge[5] = { 0, MT_KN, MT_FS, MX_H, MX_H };
    const color_t col[3] = { {0, 255, 0}, {255, 200, 0}, {255, 0, 0} };
    for (int z = 0; z < 3; z++) {
        int a = lo > edge[z] ? lo : edge[z], b = hi < edge[z + 1] ? hi : edge[z + 1];
        if (b <= a) continue;
        int lit = (w < b ? w : b) - a;                        // lit rows of this zone
        if (lit > 0) TFT_fillRect(MT_X, yb - a - lit, MT_W, lit, col[z]);
        else lit = 0;
        if (b - a - lit > 0) TFT_fillRect(MT_X, yb - b, MT_W, b - a - lit, (color_t){34, 35, 40});
    }
    if (lo <= MT_FS && hi > MT_FS) TFT_fillRect(MT_X - 4, yb - MT_FS, MT_W + 8, 1, (color_t){200, 200, 205});
}
static void mix_meter(bool force)
{
    static int s_hold_drawn = -1;
    float p = gv.peak; gv.peak = 0.0f;
    int w = (int)(p * (float)MT_FS);                   // full scale at 80 % of the height
    if (w > MX_H) w = MX_H;
    // the hold tick: up at once, held six ticks, then it falls to the level and the count starts again (it used
    // to fall once and then sit at that height for good)
    if (w >= s_meter_hold) { s_meter_hold = w; s_hold_n = 6; } else if (--s_hold_n <= 0) { s_meter_hold = w; s_hold_n = 6; }
    const int yb = MX_TOP + MX_H;
    if (force) { s_meter_w = 0; s_hold_drawn = -1; meter_rows(0, MX_H, 0); TFT_fillRect(MT_X - 4, yb - MT_FS, MT_W + 8, 1, (color_t){200, 200, 205}); }
    if (w != s_meter_w) {
        int lo = w < s_meter_w ? w : s_meter_w, hi = w < s_meter_w ? s_meter_w : w;
        meter_rows(lo, hi, w);
        s_meter_w = w;
        if (s_hold_drawn >= lo - 2 && s_hold_drawn <= hi) s_hold_drawn = -1;      // painted over
    }
    int hold = s_meter_hold > 2 ? s_meter_hold : -1;
    if (hold != s_hold_drawn) {
        if (s_hold_drawn >= 0) meter_rows(s_hold_drawn, s_hold_drawn + 2, w);     // the old tick goes back to bar
        if (hold >= 0) TFT_fillRect(MT_X, yb - hold - 2 < MX_TOP ? MX_TOP : yb - hold - 2, MT_W, 2, TFT_WHITE);
        s_hold_drawn = hold;
    }
}

static void mix_strip(void)
{
    kstrip_cell_t c[KSTRIP_N];
    memset(c, 0, sizeof(c));
    for (int d = 0; d < KSTRIP_N; d++) {
        snprintf(c[d].label, sizeof(c[d].label), "%s", k_ch[d]);
        snprintf(c[d].val, sizeof(c[d].val), "%d", gv.level[d]);
        c[d].v01 = (float)gv.level[d] / 127.0f;
        c[d].knob01 = gv.mtx.pos01[d];
        c[d].live = gv.mtx.live[d];
    }
    kstrip_draw(&s_strip, 240 - KSTRIP_H, c, (color_t){225, 228, 235});
}

static int groove_mix_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    int v;
    switch (event) {
        case EV_ENTERED_MENU:
            gv.mix_seq++;
            TFT_resetclipwin(); TFT_fillScreen(TFT_BLACK);
            TFT_setFont(DEF_SMALL_FONT, NULL); _bg = TFT_BLACK; _fg = TFT_WHITE;
            TFT_print("Groove mix", 4, 2);
            _fg = (color_t){150, 154, 165}; TFT_print("out", MT_X + MT_W / 2 - TFT_getStringWidth("out") / 2, MX_TOP + MX_H + 8);
            TFT_setFont(DEFAULT_FONT, NULL);
            s_meter_hold = 0;
            for (int d = 0; d < GVM_N; d++) mix_fader(d, true);
            mix_meter(true);
            kstrip_reset(&s_strip); mix_strip();
            break;
        case EV_FWD: case EV_BWD:
            v = gv.level[gv.sel] + (event == EV_FWD ? 2 : -2);
            gv.level[gv.sel] = (uint8_t)(v < 0 ? 0 : v > 127 ? 127 : v);
            cvmtx_rearm_dest(&gv.mtx, gv.sel);          // the encoder took it: the knob picks up again
            mix_fader(gv.sel, false); mix_strip();
            break;
        case EV_SHORT_PRESS: {
            int o = gv.sel; gv.sel = k_ch_ord[(ch_slot(gv.sel) + 1) % GVM_N];
            mix_fader(o, false); mix_fader(gv.sel, false);
            break;
        }
        case EV_TIMER_REPEATING_FAST:
        case EV_TIMER_REPEATING_SLOW:
            for (int d = 0; d < GVM_N; d++) mix_fader(d, false);
            mix_meter(false); mix_strip();
            break;
        case EV_LONG_PRESS: return M_GROOVE_HUB;
        default: break;
    }
    return 0;
}

// ---- Master: the X0X bus compressor / pump / filter -------------------------
static const uint8_t k_mst_row[] = { MST_COMP1, MST_PUMP, MST_PUMPSRC, MST_DJF, MST_LIMIT,
    MST_THRESH, MST_RATIO, MST_ATTACK, MST_RELEASE, MST_MAKEUP, MST_MIX, MST_MODE, MST_CUTOFF, MST_RESO };
#define MST_ROWS ((int)sizeof(k_mst_row))
static const setup_item_t gv_mst_items[MST_ROWS] = {
    {"Comp", ST_RANGE}, {"Pump", ST_RANGE}, {"Pump By", ST_TOGGLE}, {"DJ Filter", ST_RANGE}, {"Limiter", ST_TOGGLE},
    {"Threshold", ST_RANGE}, {"Ratio", ST_RANGE}, {"Attack", ST_RANGE}, {"Release", ST_RANGE}, {"Makeup", ST_RANGE},
    {"Comp Mix", ST_RANGE}, {"Filter", ST_TOGGLE}, {"Cutoff", ST_RANGE}, {"Reso", ST_RANGE},
};
static int mst_cur(int p) { return p == MST_PUMP ? gv.level[GVM_PUMP] : gv.mst_want[p] >= 0 ? gv.mst_want[p] : gv.mst.pot[p]; }

static void mst_val(int i, char *v, size_t n)
{
    int p = k_mst_row[i];
    char b[24] = "";
    if (p == MST_COMP1 || p == MST_DJF) {
        int c = mst_cur(p);
        if (p == MST_COMP1) { if (c) snprintf(v, n, "%d  -%d dB", c, (int)(gv.gr_db + 0.5f)); else snprintf(v, n, "OFF"); }
        else if (c == 64) snprintf(v, n, "OFF"); else snprintf(v, n, "%s %d", c < 64 ? "LP" : "HP", c < 64 ? 64 - c : c - 64);
        return;
    }
    master_format(&gv.mst, p, b);
    snprintf(v, n, "%s", b);
}

static void mst_adj(int i, int dir)
{
    int p = k_mst_row[i];
    const x0x_param_t *pp = master_param(p);
    if (!pp) return;
    const int c = mst_cur(p);
    int v = c + dir * (pp->max == 127 ? 3 : 1);
    v = v < 0 ? 0 : v > pp->max ? pp->max : v;
    if (p == MST_DJF && c != 64 && (c < 64) != (v < 64)) v = 64;     // the DJ filter always stops at its centre (= off) on the way across
    if (p == MST_PUMP) gv.level[GVM_PUMP] = (uint8_t)v;         // the fader is the pot
    else gv.mst_want[p] = (int16_t)v;
}

static setup_menu_t gv_mst_setup = {
    .items = gv_mst_items, .n = MST_ROWS,
    .title = "Groove Master",
    .aff_label = "Groove", .aff_target = M_GROOVE_HUB,
    .live_target = M_BEATS_LIVE,
    .render = mst_val, .adjust = mst_adj,
};

static int groove_master_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    return setup_menu_event(&gv_mst_setup, event);
}

static int groove_matrix_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    return cvmtx_menu_event(&gv.cmtx, event, "Groove CV Matrix", M_GROOVE_HUB, M_BEATS_LIVE);
}

static void groove_register_pages(void *menusys)
{
    menusys_t *_ms = (menusys_t *)menusys;
    machine_beats.ui->register_pages(menusys);      // the grid, its Setup and FX pages
    machine_acid.ui->register_pages(menusys);       // the line, its Setup and matrix
    menusys_new_item(_ms, M_GROOVE_HUB); menusys_item_set_default_cb(_ms, M_GROOVE_HUB, groove_hub_handler);
    menusys_new_item(_ms, M_GROOVE_LOOP); menusys_item_set_default_cb(_ms, M_GROOVE_LOOP, groove_loop_handler);
    menusys_new_item(_ms, M_GROOVE_MATRIX); menusys_item_set_default_cb(_ms, M_GROOVE_MATRIX, groove_matrix_handler);
    menusys_new_item(_ms, M_GROOVE_MASTER); menusys_item_set_default_cb(_ms, M_GROOVE_MASTER, groove_master_handler);
    menusys_new_item(_ms, M_GROOVE_MIX); menusys_item_set_default_cb(_ms, M_GROOVE_MIX, groove_mix_handler);
}

static int groove_main_event(int event, void *ev_data)
{
    (void)ev_data;
    static int s_sig = -1;
    const int sig = (bt.run ? 2 : 0) | (bt.kit ? 1 : 0);
    if (event == EV_ENTERED_MENU || (event == EV_TIMER_REPEATING_SLOW && sig != s_sig)) {   // (only when it changed: it repainted every tick)
        s_sig = sig;
        const color_t fg0 = _fg, bg0 = _bg;
        int fh = TFT_getfontheight();
        _bg = TFT_BLACK; TFT_fillRect(0, fh + 12, _width, 24, _bg);
        _fg = bt.run ? (color_t){0, 255, 0} : (color_t){140, 145, 160};
        char s[40];
        snprintf(s, sizeof(s), "Groove %s: %s", bt_kit_name(bt.kit), bt.run ? "running" : "stopped");
        TFT_print(s, 6, fh + 16);
        _fg = fg0; _bg = bg0;
    }
    return 0;
}

static const char *const groove_main_items[] = {"Drums", "Acid", "Mix", "Groove"};
static const int groove_main_targets[] = {M_BEATS_LIVE, M_ACID_LIVE, M_GROOVE_MIX, M_GROOVE_HUB};

const machine_ui_t groove_menu_ui = {
    .main_items = groove_main_items,
    .main_targets = groove_main_targets,
    .n_main = 4,
    .register_pages = groove_register_pages,
    .main_event = groove_main_event,
    .boot_target = M_ACID_LIVE,          // the 303 page first (Arlo 12-12)
    .setup = &gv_setup,
    .caps = MC_CLOCK | MC_FX | MC_MATRIX,
};
