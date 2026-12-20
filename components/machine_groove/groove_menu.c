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

// THE HUB (12-19: it was 35 rows in one list). Three short pages now, all drawn from one set of rows by id:
//   Groove         clock, tempo, transport, pattern, the parts, and the ways down to everything else
//   Groove Arrange the arranger's options (they do nothing while Arrange is off, and used to sit beside it looking live)
//   Pattern Tools  copy / paste / clear / new beat
// The sampled-loop player is stashed (Arlo 12-11, until there are better loops): GV_LOOP_UI brings its rows back.
#define GV_LOOP_UI 0
enum { H_CLK = 0, H_BPM, H_RUN, H_PAT, H_CHAIN, H_ARRPG, H_KIT, H_SWING, H_DON, H_AON, H_TOOLS, H_REC, H_INLVL, H_INGATE, H_MASTER, H_MATRIX, H_DSETUP, H_ASETUP,
       H_ARR, H_EVO, H_SFX, H_DFX, H_WANDER, H_ALOOP,
       H_COPY, H_PASTE, H_CLEAR, H_NEWBEAT, H_DENS, H_SLTGT, H_SLREL,
       H_DSRC, H_LOOP1, H_LOOP2, H_LOOP3, H_LOOP4, H_LPLAY, H_N };
static const struct { const char *label; uint8_t kind; } k_row[H_N] = {
    [H_CLK] = {"Clock", ST_TOGGLE}, [H_BPM] = {"Tempo", ST_RANGE}, [H_RUN] = {"Run", ST_TOGGLE},
    [H_PAT] = {"Pattern", ST_RANGE}, [H_CHAIN] = {"Chain", ST_RANGE}, [H_ARRPG] = {"Arrange", ST_ACTION},
    [H_KIT] = {"Kit", ST_TOGGLE}, [H_SWING] = {"Swing", ST_RANGE}, [H_DON] = {"Drums", ST_TOGGLE}, [H_AON] = {"Lines", ST_TOGGLE},
    [H_TOOLS] = {"Pattern Tools", ST_ACTION}, [H_REC] = {"Record", ST_ACTION},
    [H_INLVL] = {"Input Level", ST_RANGE}, [H_INGATE] = {"Input Gate", ST_TOGGLE},
    [H_MASTER] = {"Master", ST_ACTION}, [H_MATRIX] = {"CV Matrix", ST_ACTION}, [H_DSETUP] = {"Drum Setup", ST_ACTION}, [H_ASETUP] = {"Line Setup", ST_ACTION},
    [H_ARR] = {"Section Length", ST_RANGE}, [H_EVO] = {"New Track Each Round", ST_TOGGLE}, [H_SFX] = {"Sound Effects", ST_TOGGLE},
    [H_DFX] = {"Drum Moves", ST_TOGGLE}, [H_WANDER] = {"Filter Sweep", ST_TOGGLE}, [H_ALOOP] = {"Arrange Loops", ST_TOGGLE},
    [H_COPY] = {"Copy Pattern", ST_ACTION}, [H_PASTE] = {"Paste Pattern", ST_ACTION}, [H_CLEAR] = {"Clear Pattern", ST_ACTION},
    [H_SLTGT] = {"Loop Holds", ST_TOGGLE}, [H_SLREL] = {"Loop Release", ST_TOGGLE},
    [H_NEWBEAT] = {"New Beat", ST_ACTION}, [H_DENS] = {"Beat Density", ST_RANGE},
    [H_DSRC] = {"Drums From", ST_TOGGLE}, [H_LOOP1] = {"Loop 1", ST_ACTION}, [H_LOOP2] = {"Loop 2", ST_ACTION}, [H_LOOP3] = {"Loop 3", ST_ACTION},
    [H_LOOP4] = {"Loop 4", ST_ACTION}, [H_LPLAY] = {"Loop Play", ST_TOGGLE},
};
static const uint8_t k_hub[] = { H_CLK, H_BPM, H_RUN, H_PAT, H_CHAIN, H_ARRPG, H_KIT, H_SWING, H_DON, H_AON, H_SLTGT, H_SLREL, H_TOOLS, H_REC, H_INLVL, H_INGATE,
#if GV_LOOP_UI
    H_DSRC, H_LOOP1, H_LOOP2, H_LOOP3, H_LOOP4, H_LPLAY,
#endif
    H_MASTER, H_MATRIX, H_DSETUP, H_ASETUP };
static const uint8_t k_arr[] = { H_ARR, H_EVO, H_SFX, H_DFX, H_WANDER,
#if GV_LOOP_UI
    H_ALOOP,
#endif
};
static const uint8_t k_tools[] = { H_COPY, H_PASTE, H_CLEAR, H_NEWBEAT, H_DENS };
#define NHUB ((int)sizeof(k_hub))
#define NARR ((int)sizeof(k_arr))
#define NTOOLS ((int)sizeof(k_tools))
static setup_item_t s_hub_items[NHUB], s_arr_items[NARR], s_tools_items[NTOOLS];

static int s_loop_pick;                  // the loop slot the browser is filling
static int8_t s_ask = -1;                // a row that wipes something, pressed once: the next press on it does it
static void gv_val(int i, char *v, size_t n)
{
    switch (i) {
        case H_MATRIX: case H_DSETUP: case H_ASETUP: case H_MASTER: case H_TOOLS: snprintf(v, n, ">"); break;
        case H_ARRPG: if (gv.arr_bars) snprintf(v, n, "%d bars >", gv.arr_bars); else snprintf(v, n, "OFF >"); break;
        case H_CLK:   snprintf(v, n, "%s", clock_source_name(clock_core_src())); break;
        case H_BPM: {                                   // the module's own tempo; under an outside clock, what that clock is doing
            const int cs = clock_core_src(); const bool lk = clock_core()->clk.locked && cs != CLK_SRC_OFF;
            if (cs == CLK_SRC_INT) snprintf(v, n, "%d", (int)(clock_core_int_bpm() + 0.5f));
            else if (lk) snprintf(v, n, "%d ext", (int)(clock_core_beat_bpm() + 0.5f));
            else snprintf(v, n, "no clock");
            break; }
        case H_PAT:
            if (gv.pat_next >= 0 && gv.pat_next != gv.pat_cur) snprintf(v, n, "%d > %d", gv.pat_cur + 1, gv.pat_next + 1);
            else snprintf(v, n, "%d", gv.pat_cur + 1);
            break;
        case H_ARR:   if (gv.arr_bars) snprintf(v, n, "%d bars", gv.arr_bars); else snprintf(v, n, "OFF"); break;
        case H_CHAIN: if (gv.arr_bars) snprintf(v, n, "- (arrange)"); else if (gv.chain_len > 1) snprintf(v, n, "1-%d", gv.chain_len); else snprintf(v, n, "OFF"); break;
        case H_NEWBEAT: snprintf(v, n, "press"); break;
        case H_COPY:  snprintf(v, n, "P%d", gv.pat_cur + 1); break;
        case H_PASTE: if (gv_pat_clip() >= 0) snprintf(v, n, "from P%d", gv_pat_clip() + 1); else snprintf(v, n, "-"); break;
        case H_CLEAR: snprintf(v, n, "%s", s_ask == H_CLEAR ? "clears it: again" : "press"); break;
        case H_SFX:   snprintf(v, n, "%s", gv.sfx_off ? "OFF" : "ON"); break;
        case H_WANDER: snprintf(v, n, "%s", gv.sweep ? "ON" : "OFF"); break;     // the arranger's 16-bar cutoff sweep
        case H_DFX: { static const char *const k_w[4] = { "OFF", "Low", "Mid", "High" }; snprintf(v, n, "%s", k_w[gv.dfx & 3]); } break;
        case H_REC:   if (gv.rec == GV_REC_ARMED) snprintf(v, n, "armed"); else if (gv.rec == GV_REC_ON) snprintf(v, n, "REC %d", gv.rec_bars); else if (gv.rec == GV_REC_ENDING) snprintf(v, n, "ending"); else snprintf(v, n, "press"); break;
        case H_EVO:   snprintf(v, n, "%s", gv.arr_fixed ? "OFF" : "ON"); break;
        case H_ALOOP: snprintf(v, n, "%s", gv.arr_noloop ? "OFF" : "ON"); break;
        case H_DENS:  snprintf(v, n, "%d", gv.beat_dens); break;
        case H_SLTGT: { static const char *const k_t[4] = { "all", "drums", "line A", "line B" }; snprintf(v, n, "%s", k_t[gv.sl_tgt & 3]); } break;
        case H_SLREL: snprintf(v, n, "%s", gv.sl_stay ? "stays" : "catches up"); break;
        case H_LPLAY: snprintf(v, n, "%s", gv.loop_tape ? "Tape" : "Slice"); break;
        case H_INLVL: if (gv.level[GVM_IN]) snprintf(v, n, "%d", gv.level[GVM_IN]); else snprintf(v, n, "OFF"); break;
        case H_INGATE: { static const char *const k_ig[GV_IG_N] = { "Open", "Kick Duck", "Closed Hat", "Open Hat", "Line A", "Line B" };
                         snprintf(v, n, "%s", k_ig[gv.in_gate % GV_IG_N]); }
            break;
        case H_DSRC:  if (gv.dsrc) snprintf(v, n, "Loop %d%s", gv.dsrc, gv_loop_ok(gv.dsrc - 1) ? "" : " (empty)"); else snprintf(v, n, "Kit"); break;
        case H_LOOP1: case H_LOOP2: case H_LOOP3: case H_LOOP4:
            if (gv_loop_ok(i - H_LOOP1)) snprintf(v, n, "%.8s %d", gv_loop_name(i - H_LOOP1), gv_loop_bpm(i - H_LOOP1)); else snprintf(v, n, "-"); break;
        case H_DON:   snprintf(v, n, "%s", gv.part_on[0] ? "ON" : "OFF"); break;
        case H_AON:   snprintf(v, n, "%s", gv.part_on[1] ? "ON" : "OFF"); break;
        case H_KIT:   snprintf(v, n, "%s", bt_kit_name(bt.kit)); break;
        case H_SWING: snprintf(v, n, "%d%%", 50 + bt.swing / 4); break;
        case H_RUN:   snprintf(v, n, "%s", bt.run ? "ON" : "OFF"); break;
    }
}

static void gv_adj(int i, int dir)
{
    int v;
    s_ask = -1;                                         // another row was touched: a wipe asked for is withdrawn
    switch (i) {
        case H_PAT:   gv_pat_adj(dir); break;
        case H_ARR: {                                   // OFF, 8, 16, 32, 64 bars a pattern
            static const uint8_t k[5] = { 0, 8, 16, 32, 64 };
            int c = 0; for (int q = 0; q < 5; q++) if (k[q] == gv.arr_bars) c = q;
            c += dir; c = c < 0 ? 0 : c > 4 ? 4 : c;      // (a turn, both ways: as a press-to-step row 8 and 16 could not be reached)
            if (!gv.arr_bars && c) c = 3;               // switching on starts at 32
            gv.arr_bars = k[c]; gv.arr_count = 0; gv_pat_tag(); machine_state_dirty(); break; }
        case H_WANDER: gv.sweep = !gv.sweep; machine_state_dirty(); break;
        case H_SLTGT: if (!gv.sl_on) { gv.sl_tgt = (uint8_t)((gv.sl_tgt + dir + 4) & 3); machine_state_dirty(); } break;   // (while it is on: the long TR2 press)
        case H_SLREL: gv.sl_stay = !gv.sl_stay; machine_state_dirty(); break;
        case H_DFX: gv.dfx = (uint8_t)((gv.dfx + dir + 4) & 3); machine_state_dirty(); break;
        case H_EVO:   gv.arr_fixed = !gv.arr_fixed; machine_state_dirty(); break;
        case H_ALOOP: gv.arr_noloop = !gv.arr_noloop; if (gv.arr_noloop) gv.arr_dsrc = 0; gv_bank_tag(); machine_state_dirty(); break;
        case H_SFX:   gv.sfx_off = !gv.sfx_off; if (gv.sfx_off) gv_sfx_stop(); machine_state_dirty(); break;
        case H_CHAIN: if (gv.arr_bars) break;           // the arranger has the patterns
                      v = gv.chain_len + dir; gv.chain_len = (uint8_t)(v < 1 ? 1 : v > GV_PATS ? GV_PATS : v); gv_pat_tag(); break;
        case H_LPLAY: gv.loop_tape = !gv.loop_tape; machine_state_dirty(); break;
        case H_INLVL: v = gv.level[GVM_IN] + dir * 4; gv.level[GVM_IN] = (uint8_t)(v < 0 ? 0 : v > 127 ? 127 : v); break;
        case H_INGATE: gv.in_gate = (uint8_t)((gv.in_gate + dir + GV_IG_N) % GV_IG_N); machine_state_dirty(); break;
        case H_DSRC:  gv.dsrc = (uint8_t)((gv.dsrc + dir + GV_LOOPS + 1) % (GV_LOOPS + 1)); gv_bank_tag(); machine_state_dirty(); break;
        case H_DENS:  v = gv.beat_dens + dir * 5; gv.beat_dens = (uint8_t)(v < 0 ? 0 : v > 100 ? 100 : v); gv.dens_ask = true; break;
        case H_DON:   gv.part_on[0] = !gv.part_on[0]; break;
        case H_AON:   gv.part_on[1] = !gv.part_on[1]; break;
        case H_KIT:   bt.kit = bt.kit ? BT_808 : BT_909; break;
        case H_SWING: v = bt.swing + dir * 4; bt.swing = (uint8_t)(v < 0 ? 0 : v > 100 ? 100 : v); break;
        case H_RUN:   bt.run = !bt.run; break;
        case H_CLK:   clock_ui_cycle_src(dir); break;
        case H_BPM:   clock_ui_adj_bpm((float)dir); break;     // the module's own tempo (also what stands in when an outside clock goes quiet)
    }
}

static int gv_action(int i)
{
    const int8_t asked = s_ask; s_ask = -1;
    switch (i) {
        case H_ARRPG:  return M_GROOVE_ARR;
        case H_TOOLS:  return M_GROOVE_TOOLS;
        case H_MATRIX: return M_GROOVE_MATRIX;
        case H_MASTER: return M_GROOVE_MASTER;
        case H_NEWBEAT: gv_bank_ask(gv_bank_n()); return 0;
        case H_REC:   gv_rec_toggle(); return 0;
        case H_COPY:  gv_pat_copy(); return 0;
        case H_PASTE: gv_pat_paste(); return 0;
        case H_CLEAR: if (asked == H_CLEAR) gv_pat_clear(); else s_ask = H_CLEAR; return 0;     // twice: it wipes both grids and both lines
        case H_LOOP1: case H_LOOP2: case H_LOOP3: case H_LOOP4: s_loop_pick = i - H_LOOP1; return M_GROOVE_LOOP;
        case H_DSETUP: return M_BEATS_SETUP;
        case H_ASETUP: return M_ACID_SETUP;
    }
    return 0;
}

#define GV_PAGE(nm, ids)                                                                 \
    static void nm##_val(int i, char *v, size_t n) { gv_val(ids[i], v, n); }             \
    static void nm##_adj(int i, int dir) { gv_adj(ids[i], dir); }                        \
    static int  nm##_act(int i) { return gv_action(ids[i]); }
GV_PAGE(hub, k_hub) GV_PAGE(arr, k_arr) GV_PAGE(tools, k_tools)
static setup_menu_t gv_setup = {
    .items = s_hub_items, .n = NHUB,
    .title = "Groove",
    .aff_label = "Machine", .aff_target = M_MORE,
    .live_target = M_BEATS_LIVE,
    .render = hub_val, .adjust = hub_adj, .action = hub_act,
};
static setup_menu_t gv_arr_setup = {
    .items = s_arr_items, .n = NARR,
    .title = "Groove Arrange",
    .aff_label = "Groove", .aff_target = M_GROOVE_HUB,
    .live_target = M_BEATS_LIVE,
    .render = arr_val, .adjust = arr_adj, .action = arr_act,
};
static setup_menu_t gv_tools_setup = {
    .items = s_tools_items, .n = NTOOLS,
    .title = "Pattern Tools",
    .aff_label = "Groove", .aff_target = M_GROOVE_HUB,
    .live_target = M_BEATS_LIVE,
    .render = tools_val, .adjust = tools_adj, .action = tools_act,
};
static void gv_rows_build(void)
{
    for (int i = 0; i < NHUB; i++)   s_hub_items[i]   = (setup_item_t){ k_row[k_hub[i]].label,   (setup_kind_t)k_row[k_hub[i]].kind };
    for (int i = 0; i < NARR; i++)   s_arr_items[i]   = (setup_item_t){ k_row[k_arr[i]].label,   (setup_kind_t)k_row[k_arr[i]].kind };
    for (int i = 0; i < NTOOLS; i++) s_tools_items[i] = (setup_item_t){ k_row[k_tools[i]].label, (setup_kind_t)k_row[k_tools[i]].kind };
}
static int groove_arr_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    if (event == EV_ENTERED_MENU) s_ask = -1;
    return setup_menu_event(&gv_arr_setup, event);
}
static int groove_tools_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    if (event == EV_ENTERED_MENU) s_ask = -1;
    return setup_menu_event(&gv_tools_setup, event);
}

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
// THE FADERS AND THE KNOBS AGREE (12-19): the first four faders are K5..K8, left to right, and the strip under
// them names the same four in the same order. The input (no knob: the encoder) is the fifth. Pump is not a
// level and has no fader: it is a row of the Master page.
#define MX_N 5
static const uint8_t k_ch_ord[MX_N] = { GVM_DRUMS, GVM_ACID, GVM_ACIDB, GVM_MASTER, GVM_IN };
static int ch_slot(int d) { for (int i = 0; i < MX_N; i++) if (k_ch_ord[i] == d) return i; return 0; }
static kstrip_t s_strip;
static unsigned s_ch_sig[GVM_N];
static int s_meter_w = -1; static int s_meter_hold = 0, s_hold_n = 0;
// vertical faders, left to right as the knobs K5..K8, and the output meter on the right
#define MX_TOP 36
#define MX_H   124                  // fader travel, px
#define MX_COL 51                   // column pitch (five faders)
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

// While the loop is on K6 and K7 are its window and length, on every page: the strip says so.
void gv_strip_cells(void *cells)
{
    if (!gv.sl_on) return;
    kstrip_cell_t *c = (kstrip_cell_t *)cells;
    const int li = gv.sl_li < GV_SL_N ? gv.sl_li : 10;
    const int s0 = (gv.sl_tgt == 2 || gv.sl_tgt == 3) ? ac.host_loop_s0 : bt.host_loop_s0;
    memset(&c[1], 0, sizeof(c[1])); memset(&c[2], 0, sizeof(c[2]));
    snprintf(c[1].label, sizeof(c[1].label), "Pos");
    snprintf(c[1].val, sizeof(c[1].val), "%d", (s0 & 15) + 1);
    c[1].v01 = c[1].knob01 = (float)(s0 & 15) / 15.0f; c[1].live = true;
    snprintf(c[2].label, sizeof(c[2].label), "Length");
    snprintf(c[2].val, sizeof(c[2].val), "%s", gv_sl_name[li]);
    c[2].v01 = c[2].knob01 = (float)li / (float)(GV_SL_N - 1); c[2].live = true;
}
static void mix_strip(void)
{
    kstrip_cell_t c[KSTRIP_N];
    memset(c, 0, sizeof(c));
    for (int k = 0; k < KSTRIP_N; k++) {
        const int d = k_ch_ord[k];
        snprintf(c[k].label, sizeof(c[k].label), "%s", k_ch[d]);
        snprintf(c[k].val, sizeof(c[k].val), "%d", gv.level[d]);
        c[k].v01 = (float)gv.level[d] / 127.0f;
        c[k].knob01 = gv.mtx.pos01[d];
        c[k].live = gv.mtx.live[d];
    }
    gv_strip_cells(c);
    kstrip_draw(&s_strip, 240 - KSTRIP_H, c, (color_t){225, 228, 235});
}

// THE BUTTON LINE (Arlo 12-19, after Tape's panel): one line on the drum grid, the 303 page and the mixer
// saying what a press of TR1 and TR2 does RIGHT NOW, coloured by state, and what the recorder is doing. TR2's
// job follows the page, which is the thing nothing on screen said. Repainted only when the text changes.
#define MX_LINE_Y 189
void gv_btn_line(int y, bool force)
{
    static const color_t COL[] = { {150, 155, 172}, {40, 210, 95}, {240, 70, 55}, {235, 180, 50} };   // plain, play, record, waiting
    static unsigned s_sig; static int s_y = -1;
    char a[16], b[24], r[14] = ""; uint8_t ca = 0, cb = 0, cr = 2;
    const int cs = clock_core_src();
    const bool lk = clock_core()->clk.locked && cs != CLK_SRC_OFF;
    if (!bt.run)   { snprintf(a, sizeof(a), "START"); }
    else if (!lk)  { snprintf(a, sizeof(a), "NO CLOCK"); ca = 3; }          // running, and nothing is moving it
    else           { snprintf(a, sizeof(a), "RESTART"); ca = 1; }
    const int li = gv.sl_li < GV_SL_N ? gv.sl_li : 10;
    // TR2: what a tap does (the loop, at this length; a filled amber badge while it is on, with what it holds
    // when that is not everything). What a HOLD does is shown only while the button is down, in place of the
    // tap's text (Arlo 12-20: the hold hints went, and the line took the next font up).
    static const char *const k_tg[4] = { "ALL", "DRUMS", "LINE A", "LINE B" };
    static const char *const k_ts[4] = { "", " drm", " A", " B" };
    const uint8_t held = gv.tr_held;
    snprintf(b, sizeof(b), "LOOP %s%s", gv_sl_name[li], k_ts[gv.sl_tgt & 3]);
    if (gv.sl_on) cb = 3;
    if ((held & 1) && bt.run) { snprintf(a, sizeof(a), "hold: STOP"); ca = 3; }
    if (held & 2)             { snprintf(b, sizeof(b), "hold: %s", k_tg[gv.sl_tgt & 3]); cb = 3; }
    if (gv.rec == GV_REC_ARMED)       { snprintf(r, sizeof(r), "REC ARMED"); cr = 3; }
    else if (gv.rec == GV_REC_ON)     snprintf(r, sizeof(r), "REC %d", (int)gv.rec_bars);
    else if (gv.rec == GV_REC_ENDING) { snprintf(r, sizeof(r), "REC ENDS"); cr = 3; }
    unsigned sig = 2166136261u + ca + (unsigned)cr * 7u + (unsigned)cb * 31u + (gv.sl_on ? 977u : 0u) + held * 131u;
    for (const char *q = a; *q; q++) sig = (sig ^ (unsigned char)*q) * 16777619u;
    for (const char *q = b; *q; q++) sig = (sig ^ (unsigned char)*q) * 16777619u;
    for (const char *q = r; *q; q++) sig = (sig ^ (unsigned char)*q) * 16777619u;
    if (!force && sig == s_sig && y == s_y) return;
    s_sig = sig; s_y = y;
    const color_t fg0 = _fg, bg0 = _bg;
    // Like Tape's cells (Arlo 12-20): a small "TR1" / "TR2" label and the hint big beside it, the pair centred
    // in its half of the screen. No divider. The hint takes the largest of two fonts that fits its half.
    TFT_setFont(DEJAVU18_FONT, NULL);
    const int fh = TFT_getfontheight(), top = 240 - KSTRIP_H;
    if (y + fh > top) y = top - fh;                               // never into the knob strip under it
    _bg = TFT_BLACK; TFT_fillRect(0, y - 1, _width, top - (y - 1), TFT_BLACK);
    int rw = 0;
    if (r[0]) {                                                   // the recorder: small, at the right end
        TFT_setFont(DEF_SMALL_FONT, NULL);
        rw = TFT_getStringWidth(r) + 8;
        _fg = COL[cr]; TFT_print(r, _width - 4 - (rw - 8), y + (fh - TFT_getfontheight()) / 2);
    }
    for (int c = 0; c < 2; c++) {
        const char *txt = c ? b : a;
        const int x0 = c * (_width / 2), wmax = _width / 2 - (c ? rw : 0);
        TFT_setFont(DEF_SMALL_FONT, NULL);
        const int lw = TFT_getStringWidth("TR1") + 5, lh = TFT_getfontheight();
        int font = DEJAVU18_FONT;
        TFT_setFont(font, NULL);
        if (lw + TFT_getStringWidth((char *)txt) > wmax - 6) { font = UBUNTU16_FONT; TFT_setFont(font, NULL); }
        const int tw = TFT_getStringWidth((char *)txt), th = TFT_getfontheight();
        int x = x0 + (wmax - (lw + tw)) / 2; if (x < x0 + 2) x = x0 + 2;
        const int ty = y + (fh - th) / 2;
        const bool badge = c && gv.sl_on && !(held & 2);          // the loop is on: black on amber
        if (badge) TFT_fillRect(x + lw - 4, ty - 1, tw + 8, th + 1, COL[3]);
        _bg = badge ? COL[3] : TFT_BLACK; _fg = badge ? TFT_BLACK : COL[c ? cb : ca];
        TFT_print((char *)txt, x + lw, ty);
        _bg = TFT_BLACK;
        TFT_setFont(DEF_SMALL_FONT, NULL);
        _fg = (color_t){110, 114, 130}; TFT_print(c ? "TR2" : "TR1", x, y + fh - lh - 2);
    }
    TFT_setFont(DEFAULT_FONT, NULL);
    _fg = fg0; _bg = bg0;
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
            if (ch_slot(gv.sel) == 0 && gv.sel != GVM_DRUMS) gv.sel = GVM_DRUMS;      // (Pump had a fader once)
            for (int i = 0; i < MX_N; i++) mix_fader(k_ch_ord[i], true);
            mix_meter(true);
            kstrip_reset(&s_strip); mix_strip();
            gv_btn_line(MX_LINE_Y, true);
            break;
        case EV_FWD: case EV_BWD:
            v = gv.level[gv.sel] + (event == EV_FWD ? 2 : -2);
            gv.level[gv.sel] = (uint8_t)(v < 0 ? 0 : v > 127 ? 127 : v);
            cvmtx_rearm_dest(&gv.mtx, gv.sel);          // the encoder took it: the knob picks up again
            mix_fader(gv.sel, false); mix_strip();
            break;
        case EV_SHORT_PRESS: {
            int o = gv.sel; gv.sel = k_ch_ord[(ch_slot(gv.sel) + 1) % MX_N];
            mix_fader(o, false); mix_fader(gv.sel, false);
            break;
        }
        case EV_TIMER_REPEATING_FAST:
        case EV_TIMER_REPEATING_SLOW:
            for (int i = 0; i < MX_N; i++) mix_fader(k_ch_ord[i], false);
            mix_meter(false); mix_strip();
            gv_btn_line(MX_LINE_Y, false);
            break;
        case EV_LONG_PRESS: return M_GROOVE_HUB;
        default: break;
    }
    return 0;
}

// ---- Master: the X0X bus compressor / pump / filter -------------------------
// Two pages (12-19; it was fourteen rows in one list): the three controls that are played, and the bus in detail.
#define MST_GO 255                       // the row that opens the detail page
static const uint8_t k_mst_main[] = { MST_COMP1, MST_PUMP, MST_DJF, MST_GO };
static const uint8_t k_mst_det[]  = { MST_PUMPSRC, MST_LIMIT, MST_THRESH, MST_RATIO, MST_ATTACK, MST_RELEASE, MST_MAKEUP, MST_MIX, MST_MODE, MST_CUTOFF, MST_RESO };
#define MSTM_ROWS ((int)sizeof(k_mst_main))
#define MSTD_ROWS ((int)sizeof(k_mst_det))
static const setup_item_t gv_mst_items[MSTM_ROWS] = { {"Comp", ST_RANGE}, {"Pump", ST_RANGE}, {"DJ Filter", ST_RANGE}, {"Detail", ST_ACTION} };
static const setup_item_t gv_mstd_items[MSTD_ROWS] = {
    {"Pump By", ST_TOGGLE}, {"Limiter", ST_TOGGLE},
    {"Threshold", ST_RANGE}, {"Ratio", ST_RANGE}, {"Attack", ST_RANGE}, {"Release", ST_RANGE}, {"Makeup", ST_RANGE},
    {"Comp Mix", ST_RANGE}, {"Filter", ST_TOGGLE}, {"Cutoff", ST_RANGE}, {"Reso", ST_RANGE},
};
static int mst_cur(int p) { return p == MST_PUMP ? gv.level[GVM_PUMP] : gv.mst_want[p] >= 0 ? gv.mst_want[p] : gv.mst.pot[p]; }

// a macro shows its number while the pots it sets are still what it set; once the detail page has moved one
// of them it says so (it used to read OFF after every restart, with the compressor working)
static bool mst_macro_holds(int p)
{
    if (gv.mst_want[p] >= 0) return true;                // being applied
    uint8_t a, b, c;
    if (p == MST_COMP1) { master_comp1_pots(gv.mst.pot[p], &a, &b, &c); return a == mst_cur(MST_THRESH) && b == mst_cur(MST_RATIO) && c == mst_cur(MST_MAKEUP); }
    master_djf_pots(gv.mst.pot[p], &a, &b);
    return a == mst_cur(MST_MODE) && b == mst_cur(MST_CUTOFF);
}

static void mst_show(int p, char *v, size_t n)
{
    char b[24] = "";
    if (p == MST_GO) { snprintf(v, n, ">"); return; }
    if (p == MST_COMP1 || p == MST_DJF) {
        int c = mst_cur(p);
        if (!mst_macro_holds(p)) snprintf(v, n, "see Detail");
        else if (p == MST_COMP1) { if (c) snprintf(v, n, "%d  -%d dB", c, (int)(gv.gr_db + 0.5f)); else snprintf(v, n, "OFF"); }
        else if (c == 64) snprintf(v, n, "OFF"); else snprintf(v, n, "%s %d", c < 64 ? "LP" : "HP", c < 64 ? 64 - c : c - 64);
        return;
    }
    master_format(&gv.mst, p, b);
    snprintf(v, n, "%s", b);
}

static void mst_turn(int p, int dir)
{
    const x0x_param_t *pp = p == MST_GO ? NULL : master_param(p);
    if (!pp) return;
    const int c = mst_cur(p);
    int v = c + dir * (pp->max == 127 ? 3 : 1);
    v = v < 0 ? 0 : v > pp->max ? pp->max : v;
    if (p == MST_DJF && c != 64 && (c < 64) != (v < 64)) v = 64;     // the DJ filter always stops at its centre (= off) on the way across
    if (p == MST_PUMP) gv.level[GVM_PUMP] = (uint8_t)v;         // the Pump level is the pot
    else gv.mst_want[p] = (int16_t)v;
}
static void mst_val(int i, char *v, size_t n)  { mst_show(k_mst_main[i], v, n); }
static void mst_adj(int i, int dir)            { mst_turn(k_mst_main[i], dir); }
static int  mst_act(int i)                     { return k_mst_main[i] == MST_GO ? M_GROOVE_MDETAIL : 0; }
static void mstd_val(int i, char *v, size_t n) { mst_show(k_mst_det[i], v, n); }
static void mstd_adj(int i, int dir)           { mst_turn(k_mst_det[i], dir); }

static setup_menu_t gv_mst_setup = {
    .items = gv_mst_items, .n = MSTM_ROWS,
    .title = "Groove Master",
    .aff_label = "Groove", .aff_target = M_GROOVE_HUB,
    .live_target = M_BEATS_LIVE,
    .render = mst_val, .adjust = mst_adj, .action = mst_act,
};
static setup_menu_t gv_mstd_setup = {
    .items = gv_mstd_items, .n = MSTD_ROWS,
    .title = "Master Detail",
    .aff_label = "Master", .aff_target = M_GROOVE_MASTER,
    .live_target = M_BEATS_LIVE,
    .render = mstd_val, .adjust = mstd_adj,
};

static int groove_master_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    return setup_menu_event(&gv_mst_setup, event);
}
static int groove_mdetail_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    return setup_menu_event(&gv_mstd_setup, event);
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
    gv_rows_build();
    menusys_new_item(_ms, M_GROOVE_ARR); menusys_item_set_default_cb(_ms, M_GROOVE_ARR, groove_arr_handler);
    menusys_new_item(_ms, M_GROOVE_TOOLS); menusys_item_set_default_cb(_ms, M_GROOVE_TOOLS, groove_tools_handler);
    menusys_new_item(_ms, M_GROOVE_HUB); menusys_item_set_default_cb(_ms, M_GROOVE_HUB, groove_hub_handler);
    menusys_new_item(_ms, M_GROOVE_LOOP); menusys_item_set_default_cb(_ms, M_GROOVE_LOOP, groove_loop_handler);
    menusys_new_item(_ms, M_GROOVE_MATRIX); menusys_item_set_default_cb(_ms, M_GROOVE_MATRIX, groove_matrix_handler);
    menusys_new_item(_ms, M_GROOVE_MASTER); menusys_item_set_default_cb(_ms, M_GROOVE_MASTER, groove_master_handler);
    menusys_new_item(_ms, M_GROOVE_MDETAIL); menusys_item_set_default_cb(_ms, M_GROOVE_MDETAIL, groove_mdetail_handler);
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
