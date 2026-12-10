// Beats UI — Live = the step grid (11 tracks x 16 steps, the playhead above it);
// Setup = the pots of one track at a time. First cut: the encoder walks the
// grid a step at a time and wraps on to the next track; press cycles a step
// off > on > accent.
#include <stdio.h>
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
#include "beats_priv.h"

#define GX 28
#define GY 22
#define CW 18
#define RH 18

static const color_t k_track_col[D8_NUM] = {
    {235, 90, 60}, {240, 150, 50}, {230, 200, 60}, {200, 215, 70}, {150, 220, 90},
    {90, 210, 150}, {70, 200, 210}, {80, 160, 235}, {120, 130, 240}, {170, 120, 235}, {215, 110, 215},
};
static int s_head = -2;
static unsigned s_hdr_sig = ~0u;

static void draw_cell(int t, int s)
{
    int x = GX + s * CW, y = GY + t * RH;
    uint16_t m = (uint16_t)(1u << s);
    color_t c = k_track_col[t], f;
    if (bt.acc[t] & m)      f = (color_t){255, 255, 255};
    else if (bt.on[t] & m)  f = c;
    else if ((s & 3) == 0)  f = (color_t){52, 54, 60};
    else                    f = (color_t){30, 31, 35};
    TFT_fillRect(x + 2, y + 2, CW - 4, RH - 4, f);
    if (bt.acc[t] & m) TFT_fillRect(x + 5, y + 5, CW - 10, RH - 10, c);   // accent: white ring, track core
    bool cur = (t == bt.cur_track && s == bt.cur_step);
    TFT_drawRect(x, y, CW, RH, cur ? TFT_WHITE : TFT_BLACK);
}

static void draw_label(int t)
{
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _bg = TFT_BLACK;
    _fg = (t == bt.cur_track) ? TFT_WHITE : k_track_col[t];
    TFT_fillRect(0, GY + t * RH, GX - 2, RH, _bg);
    TFT_print((char *)bt_track_names[t], 4, GY + t * RH + (RH - TFT_getfontheight()) / 2);
    TFT_setFont(DEFAULT_FONT, NULL);
}

static void draw_head(void)
{
    int st = bt.step;
    if (st == s_head) return;
    if (s_head >= 0) TFT_fillRect(GX + s_head * CW + 2, GY - 5, CW - 4, 3, (color_t){30, 31, 35});
    if (st >= 0)     TFT_fillRect(GX + st * CW + 2, GY - 5, CW - 4, 3, (color_t){40, 200, 90});
    s_head = st;
}

static void draw_header(bool force)
{
    const clockin_t *c = clock_core();
    bool lk = c->clk.locked && clock_core_src() != CLK_SRC_OFF;
    int bpm = lk ? (int)(clock_core_beat_bpm() + 0.5f) : 0;
    unsigned sig = (bt.run ? 1u : 0u) | (lk ? 2u : 0u) | ((unsigned)bpm << 2);
    if (!force && sig == s_hdr_sig) return;
    s_hdr_sig = sig;
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _bg = TFT_BLACK;
    TFT_fillRect(60, 0, _width - 60, GY - 6, _bg);
    char b[32];
    if (!bt.run)      { _fg = (color_t){140, 145, 160}; snprintf(b, sizeof(b), "STOP"); }
    else if (!lk)     { _fg = (color_t){230, 170, 40};  snprintf(b, sizeof(b), "no clock"); }
    else              { _fg = (color_t){40, 200, 90};   snprintf(b, sizeof(b), "RUN  %d", bpm); }
    TFT_print(b, _width - 6 - TFT_getStringWidth(b), 2);
    TFT_setFont(DEFAULT_FONT, NULL);
}

static void live_full_redraw(void)
{
    TFT_resetclipwin();
    TFT_fillScreen(TFT_BLACK);
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _bg = TFT_BLACK; _fg = TFT_WHITE;
    TFT_print("Beats 808", 4, 2);
    for (int s = 0; s < BT_STEPS; s++) TFT_fillRect(GX + s * CW + 2, GY - 5, CW - 4, 3, (color_t){30, 31, 35});
    for (int t = 0; t < D8_NUM; t++) {
        draw_label(t);
        for (int s = 0; s < BT_STEPS; s++) draw_cell(t, s);
    }
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _fg = (color_t){90, 90, 90}; _bg = TFT_BLACK;
    TFT_print("turn:step  press:on/accent  hold:setup  TR1:run", 4, _height - TFT_getfontheight() - 1);
    TFT_setFont(DEFAULT_FONT, NULL);
    s_head = -2;
    draw_head();
    draw_header(true);
}

static void move_cursor(int dir)
{
    int ot = bt.cur_track, os = bt.cur_step;
    int p = ot * BT_STEPS + os + dir, n = D8_NUM * BT_STEPS;
    p = ((p % n) + n) % n;
    bt.cur_track = p / BT_STEPS; bt.cur_step = p % BT_STEPS;
    draw_cell(ot, os);
    draw_cell(bt.cur_track, bt.cur_step);
    if (ot != bt.cur_track) { draw_label(ot); draw_label(bt.cur_track); bt.edit_track = bt.cur_track; }
}

static int beats_live_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    switch (event) {
        case EV_ENTERED_MENU: live_full_redraw(); break;
        case EV_FWD: move_cursor(+1); break;
        case EV_BWD: move_cursor(-1); break;
        case EV_SHORT_PRESS: {
            uint16_t m = (uint16_t)(1u << bt.cur_step);
            int t = bt.cur_track;
            if (bt.acc[t] & m)     { bt.acc[t] &= (uint16_t)~m; bt.on[t] &= (uint16_t)~m; }
            else if (bt.on[t] & m) { bt.acc[t] |= m; }
            else                   { bt.on[t] |= m; }
            draw_cell(t, bt.cur_step);
            break;
        }
        case EV_TIMER_REPEATING_FAST: draw_head(); break;
        case EV_TIMER_REPEATING_SLOW: draw_head(); draw_header(false); break;
        case EV_LONG_PRESS: return M_BEATS_SETUP;
        default: break;
    }
    return 0;
}

// ---- Setup: one track's pots at a time --------------------------------------
#define BT_ROW_POT0 1
#define BT_POTS     10
static const setup_item_t bt_setup_items[] = {
    {"Track", ST_TOGGLE},
    {"Pot 1", ST_RANGE}, {"Pot 2", ST_RANGE}, {"Pot 3", ST_RANGE}, {"Pot 4", ST_RANGE}, {"Pot 5", ST_RANGE},
    {"Pot 6", ST_RANGE}, {"Pot 7", ST_RANGE}, {"Pot 8", ST_RANGE}, {"Pot 9", ST_RANGE}, {"Pot 10", ST_RANGE},
    {"Run", ST_TOGGLE}, {"Clock Src", ST_TOGGLE}, {"Clear Track", ST_TOGGLE},
};
#define BT_ROW_RUN   (BT_ROW_POT0 + BT_POTS)
#define BT_ROW_CLK   (BT_ROW_RUN + 1)
#define BT_ROW_CLEAR (BT_ROW_RUN + 2)

static void bt_setup_val(int i, char *v, size_t n)
{
    int t = bt.edit_track;
    if (i == 0) { snprintf(v, n, "%s", t == D8_KIT ? "Kit" : bt_track_names[t]); return; }
    if (i >= BT_ROW_POT0 && i < BT_ROW_POT0 + BT_POTS) {
        const x0x_param_t *p = drum808_param(t, i - BT_ROW_POT0);
        if (!p) snprintf(v, n, "-");
        else if (p->names) snprintf(v, n, "%s %s", p->name, p->names[bt_get(t, i - BT_ROW_POT0)]);
        else snprintf(v, n, "%s %d", p->name, bt_get(t, i - BT_ROW_POT0));
        return;
    }
    if (i == BT_ROW_RUN)   snprintf(v, n, "%s", bt.run ? "ON" : "OFF");
    if (i == BT_ROW_CLK)   snprintf(v, n, "%s", clock_source_name(clock_core_src()));
    if (i == BT_ROW_CLEAR) snprintf(v, n, "%s", t == D8_KIT ? "all" : bt_track_names[t]);
}

static void bt_adj(int i, int dir)
{
    int t = bt.edit_track;
    if (i == 0) { bt.edit_track = (t + dir + D8_NUM + 1) % (D8_NUM + 1); return; }
    if (i >= BT_ROW_POT0 && i < BT_ROW_POT0 + BT_POTS) {
        const x0x_param_t *p = drum808_param(t, i - BT_ROW_POT0);
        if (!p) return;
        int v = bt_get(t, i - BT_ROW_POT0);
        if (p->max != 127) v = (v + dir + p->max + 1) % (p->max + 1);
        else v += dir * 3;
        bt_set(t, i - BT_ROW_POT0, v);
        return;
    }
    if (i == BT_ROW_RUN) bt.run = !bt.run;
    if (i == BT_ROW_CLK) clock_ui_cycle_src(dir);
    if (i == BT_ROW_CLEAR) {
        if (t == D8_KIT) for (int k = 0; k < D8_NUM; k++) { bt.on[k] = 0; bt.acc[k] = 0; }
        else { bt.on[t] = 0; bt.acc[t] = 0; }
    }
}

static setup_menu_t bt_setup = {
    .items = bt_setup_items,
    .n = (int)(sizeof(bt_setup_items) / sizeof(bt_setup_items[0])),
    .title = "Beats Setup",
    .aff_label = "Machine", .aff_target = M_MORE,
    .live_target = M_BEATS_LIVE,
    .render = bt_setup_val, .adjust = bt_adj,
};

static int beats_setup_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    return setup_menu_event(&bt_setup, event);
}

static void beats_register_pages(void *menusys)
{
    menusys_t *_ms = (menusys_t *)menusys;
    menusys_new_item(_ms, M_BEATS_LIVE);  menusys_item_set_default_cb(_ms, M_BEATS_LIVE, beats_live_handler);
    menusys_new_item(_ms, M_BEATS_SETUP); menusys_item_set_default_cb(_ms, M_BEATS_SETUP, beats_setup_handler);
}

static int beats_main_event(int event, void *ev_data)
{
    (void)ev_data;
    if (event == EV_ENTERED_MENU || event == EV_TIMER_REPEATING_SLOW) {
        int fh = TFT_getfontheight();
        _bg = TFT_BLACK; TFT_fillRect(0, fh + 12, _width, 24, _bg);
        _fg = bt.run ? (color_t){40, 200, 90} : (color_t){140, 145, 160};
        char s[40];
        snprintf(s, sizeof(s), "Beats: %s", bt.run ? "running" : "stopped");
        TFT_print(s, 6, fh + 16);
    }
    return 0;
}

static const char *const beats_main_items[] = {"Live", "Setup"};
static const int beats_main_targets[] = {M_BEATS_LIVE, M_BEATS_SETUP};

const machine_ui_t beats_menu_ui = {
    .main_items = beats_main_items,
    .main_targets = beats_main_targets,
    .n_main = 2,
    .register_pages = beats_register_pages,
    .main_event = beats_main_event,
    .boot_target = M_BEATS_LIVE,
    .setup = &bt_setup,
    .caps = MC_CLOCK,
};
