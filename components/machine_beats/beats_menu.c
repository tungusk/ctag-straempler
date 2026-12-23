// Beats UI — Live = the step grid (11 tracks x 16 steps, the playhead above it);
// Setup = the pots of one track at a time. First cut: the encoder walks the
// grid a step at a time and wraps on to the next track; press cycles a step
// off > on > accent.
#include "ui_call.h"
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
#include "knobstrip.h"
#include "btnline.h"
#include "clock.h"
#include "beats_priv.h"

#define GX 28
#define GY 20
#define CW 18
#define RH 14                        // eleven rows of 14: the button line (a host's, or the machine's own since 12-22) sits under them. At 15 the line cut the last row, 12-21
#define LINE_BOT (GY + BT_TRACKS * RH)
#define LINE_Y (LINE_BOT + (240 - KSTRIP_H + 5 - LINE_BOT - 20) / 2)      // centred between the grid and the strip's labels (acid_menu.c)
#define STRIP_Y (240 - KSTRIP_H)

// SATURATED RGB (Arlo 12-11): every colour on these pages has one channel full and
// one at zero. The eleven tracks walk the hue wheel from red round to magenta.
static const color_t k_track_col[BT_TRACKS] = {
    {255, 0, 0}, {255, 110, 0}, {255, 220, 0}, {150, 255, 0}, {0, 255, 0},
    {0, 255, 140}, {0, 255, 255}, {0, 150, 255}, {40, 60, 255}, {150, 0, 255}, {255, 0, 220},
};
static int s_head = -2;
static int s_kit = -1;
static kstrip_t s_strip;
static unsigned s_hdr_sig = ~0u;
static uint16_t s_skip;              // the rows a host is resting, as drawn (dimmed)

static void draw_cell(int t, int s)
{
    int x = GX + s * CW, y = GY + t * RH;
    uint16_t m = (uint16_t)(1u << s);
    color_t c = k_track_col[t], f;
    const int kit = bt.kit;
    if (s_skip & (1u << t)) c = (color_t){ (uint8_t)(c.r / 4), (uint8_t)(c.g / 4), (uint8_t)(c.b / 4) };     // resting: the pattern is there, it is not heard
    const color_t acc = (s_skip & (1u << t)) ? (color_t){70, 70, 74} : (color_t){255, 255, 255};
    if (bt.acc[kit][t] & m)      f = acc;
    else if (bt.on[kit][t] & m)  f = c;
    else if ((s & 3) == 0)  f = (color_t){9, 9, 11};
    else                    f = (color_t){0, 0, 0};
    // SQUARE cells with rounded corners; the cell goes back to black first,
    // since it is repainted in place when it changes
    TFT_fillRect(x + 1, y + 1, CW - 2, RH - 2, TFT_BLACK);
    TFT_fillRoundRect(x + 3, y + 2, 12, 12, 3, f);
    if (bt.acc[kit][t] & m) TFT_fillRoundRect(x + 6, y + 5, 6, 6, 2, c);   // accent: white ring, track core
    bool cur = (t == bt.cur_track && s == bt.cur_step) && !bt.cur_hdr;
    TFT_drawRect(x, y, CW, RH, cur ? TFT_WHITE : TFT_BLACK);
}

static void draw_label(int t)
{
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _bg = TFT_BLACK;
    bool here = (t == bt.cur_track) && !bt.cur_hdr, pick = here && bt.cur_step < 0;
    _bg = pick ? k_track_col[t] : TFT_BLACK;
    const color_t tc = k_track_col[t];
    _fg = pick ? TFT_BLACK : here ? TFT_WHITE : (s_skip & (1u << t)) ? (color_t){ (uint8_t)(tc.r / 3), (uint8_t)(tc.g / 3), (uint8_t)(tc.b / 3) } : tc;
    TFT_fillRect(0, GY + t * RH, GX - 2, RH, _bg);
    TFT_print((char *)bt_track_name(bt.kit, t), 4, GY + t * RH + (RH - TFT_getfontheight()) / 2);
    TFT_setFont(DEFAULT_FONT, NULL);
}

static void draw_head(void)
{
    int st = bt.host_loop_n ? bt.play_step : bt.step;    // (a host's loop: the cursor shows what is playing)
    // A HOST'S LOOP IS SHOWN: the steps of its window are amber along the cursor strip
    const int ln = bt.host_loop_n, l0 = bt.host_loop_s0;
    #define BT_HEAD_BASE(s) (ln && (((s) - l0) & 15) < ln)   /* in the window: a thin amber line, not a block */
    static unsigned s_lsig;
    const unsigned ls = ln ? (unsigned)ln * 32u + (unsigned)l0 + 1u : 0u;
    if (ls != s_lsig || (s_head < 0 && ls)) {
        s_lsig = ls;
        for (int s = 0; s < 16; s++) { if (BT_HEAD_BASE(s)) { TFT_fillRect(GX + s * CW + 2, GY - 5, CW - 4, 2, TFT_BLACK); TFT_fillRect(GX + s * CW + 2, GY - 5 + 2, CW - 4, 1, (color_t){255, 170, 0}); } else TFT_fillRect(GX + s * CW + 2, GY - 5, CW - 4, 3, (color_t){30, 31, 35}); }
        s_head = -1;
    }
    if (st == s_head) return;
    if (s_head >= 0) { if (BT_HEAD_BASE(s_head)) { TFT_fillRect(GX + s_head * CW + 2, GY - 5, CW - 4, 2, TFT_BLACK); TFT_fillRect(GX + s_head * CW + 2, GY - 5 + 2, CW - 4, 1, (color_t){255, 170, 0}); } else TFT_fillRect(GX + s_head * CW + 2, GY - 5, CW - 4, 3, (color_t){30, 31, 35}); }
    if (st >= 0)     TFT_fillRect(GX + st * CW + 2, GY - 5, CW - 4, 3, (ln && ((st - l0) & 15) < ln) ? (color_t){255, 255, 255} : (color_t){0, 255, 0});
    #undef BT_HEAD_BASE
    s_head = st;
}

static void draw_title(void);
static void draw_header(bool force)
{
    const clockin_t *c = clock_core();
    bool lk = c->clk.locked && clock_core_src() != CLK_SRC_OFF;
    int bpm = lk ? (int)(clock_core_beat_bpm() + 0.5f) : 0;
    unsigned sig = (bt.run ? 1u : 0u) | (lk ? 2u : 0u) | ((unsigned)bpm << 4) | ((unsigned)bt.shed << 2);
    // a host's tags live in the title: one that changes (an arranger's bar count) repaints the title only
    {   static unsigned s_tsig; unsigned ts = 5381u;
        for (const char *q = bt.host_tag; *q; q++) ts = ts * 131u + (unsigned char)*q;
        for (const char *q = bt.host_beat; *q; q++) ts = ts * 137u + (unsigned char)*q;
        if (ts != s_tsig) { s_tsig = ts; if (!force) draw_title(); } }
    if (!force && sig == s_hdr_sig) return;
    s_hdr_sig = sig;
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _bg = TFT_BLACK;
    TFT_fillRect(236, 0, _width - 236, GY - 6, _bg);      // right of the name and a host's tags
    char b[32];
    if (!bt.run)      { _fg = (color_t){140, 145, 160}; snprintf(b, sizeof(b), "STOP"); }
    else if (!lk)     { _fg = (color_t){255, 170, 0};  snprintf(b, sizeof(b), "no clock"); }
    else if (bt.shed) { _fg = (color_t){255, 170, 0};  snprintf(b, sizeof(b), "THIN %d", bpm); }   // rows left out to keep the audio on time
    else              { _fg = (color_t){0, 255, 0};   snprintf(b, sizeof(b), "RUN  %d", bpm); }
    TFT_print(b, _width - 6 - TFT_getStringWidth(b), 2);
    TFT_setFont(DEFAULT_FONT, NULL);
}

static void draw_strip(void)
{
    kstrip_cell_t c[KSTRIP_N];
    int kit = bt.kit, t = bt.cur_track;
    for (int d = 0; d < KSTRIP_N; d++) {
        const x0x_param_t *p = bt_param(kit, t, d);
        memset(&c[d], 0, sizeof(c[d]));
        if (!p) continue;
        int v = bt_get(kit, t, d);
        snprintf(c[d].label, sizeof(c[d].label), "%s", p->name);
        if (p->names) snprintf(c[d].val, sizeof(c[d].val), "%s", p->names[v]);
        else snprintf(c[d].val, sizeof(c[d].val), "%d", v);
        c[d].v01 = (float)v / (float)p->max;
        c[d].knob01 = bt.mtx.pos01[d];
        c[d].live = bt.mtx.live[d];
    }
    if (bt.host_strip) bt.host_strip(c);
    kstrip_draw(&s_strip, STRIP_Y, c, k_track_col[t]);
}

// "Beats 909  P1": the pattern tag is a cursor stop when a host has patterns —
// white when the cursor is on it, green while a turn changes the pattern
static void draw_title(void)
{
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _bg = TFT_BLACK; _fg = TFT_WHITE;
    TFT_fillRect(0, 0, 236, GY - 6, TFT_BLACK);
    char h[24]; snprintf(h, sizeof(h), "%s", bt_kit_name(bt.kit));
    TFT_print(h, 4, 2);
    if (bt.host_tag[0]) {
        int x = 4 + TFT_getStringWidth(h) + 10, w = TFT_getStringWidth(bt.host_tag) + 8;
        const bool on0 = bt.cur_hdr && bt.hdr_stop == 0;
        color_t bg = !on0 ? TFT_BLACK : bt.pat_edit ? (color_t){0, 255, 0} : TFT_WHITE;
        TFT_fillRect(x - 4, 0, w, GY - 7, bg);
        _bg = bg; _fg = on0 ? TFT_BLACK : (color_t){170, 175, 190};
        TFT_print(bt.host_tag, x, 2);
        _bg = TFT_BLACK;
        if (bt.host_beat_adj) {                       // the beat tag: a bank beat's name, or Random
            const bool on1 = bt.cur_hdr && bt.hdr_stop == 1;
            x += w + 6; w = TFT_getStringWidth(bt.host_beat) + 8;
            bg = !on1 ? TFT_BLACK : bt.pat_edit ? (color_t){0, 255, 0} : TFT_WHITE;
            TFT_fillRect(x - 4, 0, w, GY - 7, bg);
            _bg = bg; _fg = on1 ? TFT_BLACK : (color_t){235, 150, 60};
            TFT_print(bt.host_beat, x, 2);
            _bg = TFT_BLACK;
        }
    }
    TFT_setFont(DEFAULT_FONT, NULL);
}

// on its own (no host): the machine's own button line, where a host would draw its (12-22)
static void own_line(int y, bool force)
{
    const bool lk = clock_core()->clk.locked && clock_core_src() != CLK_SRC_OFF;
    const btnline_t l = { .a = bt.run ? "STOP" : "START", .b = "-", .r = lk ? "LOCK" : "NO CLOCK",
                          .ca = bt.run ? BTNLINE_PLAY : BTNLINE_PLAIN, .cb = BTNLINE_PLAIN, .cr = lk ? BTNLINE_PLAY : BTNLINE_WAIT };
    (void)y;
    btnline_over_strip(STRIP_Y, &l, force);
    _bg = TFT_BLACK;
}

static void live_full_redraw(void)
{
    TFT_resetclipwin();
    TFT_fillScreen(TFT_BLACK);
    draw_title();
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _bg = TFT_BLACK; _fg = TFT_WHITE;
    for (int s = 0; s < BT_STEPS; s++) TFT_fillRect(GX + s * CW + 2, GY - 5, CW - 4, 3, (color_t){30, 31, 35});
    s_skip = bt.host_skip;
    for (int t = 0; t < BT_TRACKS; t++) {
        draw_label(t);
        for (int s = 0; s < BT_STEPS; s++) draw_cell(t, s);
    }
    _bg = TFT_BLACK;
    kstrip_reset(&s_strip);
    draw_strip();
    s_head = -2;
    s_kit = bt.kit;
    draw_head();
    draw_header(true);
    if (bt.host_line) bt.host_line(LINE_Y, true); else own_line(LINE_Y, true);
}

// a host rests rows (an arranger's intro and breaks): those rows dim, repainted only when the set changes
static void draw_rests(void)
{
    const uint16_t now = bt.host_skip, ch = (uint16_t)(now ^ s_skip);
    if (!ch) return;
    s_skip = now;
    for (int t = 0; t < BT_TRACKS; t++) {
        if (!(ch & (1u << t))) continue;
        draw_label(t);
        for (int s = 0; s < BT_STEPS; s++) draw_cell(t, s);
    }
    _bg = TFT_BLACK;
}

// The cursor is either on a track's NAME (turn = change track, press = go into
// its steps) or on a step (turn = along the row, press = off > on > accent;
// stepping off either end of the row comes back out to the name).
static void move_cursor(int dir)
{
    int ot = bt.cur_track, os = bt.cur_step;
    if (bt.cur_hdr) {                              // on the pattern tag
        if (bt.pat_edit) {
            if (bt.hdr_stop == 1) { if (bt.host_beat_adj) bt.host_beat_adj(dir); }
            else if (bt.host_pat_adj) bt.host_pat_adj(dir);
            draw_title(); return;
        }
        // two tags in a row: [pattern] [beat], then the tracks
        if (bt.host_beat_adj && ((bt.hdr_stop == 0 && dir > 0) || (bt.hdr_stop == 1 && dir < 0))) {
            bt.hdr_stop ^= 1; draw_title(); return;
        }
        bt.cur_hdr = false;
        bt.cur_track = bt.edit_track = dir > 0 ? 0 : BT_TRACKS - 1;
        bt.cur_step = -1;
        draw_title(); draw_label(bt.cur_track); draw_strip();
        return;
    }
    if (os < 0 && bt.host_pat_adj && ((dir < 0 && ot == 0) || (dir > 0 && ot == BT_TRACKS - 1))) {
        bt.cur_hdr = true; bt.pat_edit = false;    // off either end of the track list: the header tags
        bt.hdr_stop = (dir < 0 && bt.host_beat_adj) ? 1 : 0;
        draw_label(ot); draw_title();
        return;
    }
    if (os < 0) {
        bt.cur_track = (ot + dir + BT_TRACKS) % BT_TRACKS;
        bt.edit_track = bt.cur_track;
        draw_label(ot); draw_label(bt.cur_track);
        draw_strip();
        return;
    }
    int ns = os + dir;
    bt.cur_step = (ns < 0 || ns >= BT_STEPS) ? -1 : ns;
    draw_cell(ot, os);
    if (bt.cur_step >= 0) draw_cell(ot, bt.cur_step); else draw_label(ot);
}

static int beats_live_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    switch (event) {
        case EV_ENTERED_MENU: bt.focus_seq++; live_full_redraw(); break;
        case EV_FWD: move_cursor(+1); break;
        case EV_BWD: move_cursor(-1); break;
        case EV_SHORT_PRESS: {
            int t = bt.cur_track;
            if (bt.cur_hdr) { bt.pat_edit = !bt.pat_edit; draw_title(); break; }
            if (bt.cur_step < 0) { bt.cur_step = 0; draw_label(t); draw_cell(t, 0); break; }
            uint16_t m = (uint16_t)(1u << bt.cur_step);
            uint16_t *on = &bt.on[bt.kit][t], *acc = &bt.acc[bt.kit][t];
            if (*acc & m)     { *acc &= (uint16_t)~m; *on &= (uint16_t)~m; }
            else if (*on & m) { *acc |= m; }
            else              { *on |= m; }
            draw_cell(t, bt.cur_step);
            break;
        }
        case EV_TIMER_REPEATING_FAST:
            ui_fast_tick_request(40);     // the playhead: a 16th is 125 ms at 120, the normal 300 ms tick skipped steps (12-20)
            { static uint32_t seen; if (bt.redraw_seq != seen) { seen = bt.redraw_seq; live_full_redraw(); } }
            draw_rests(); draw_head(); draw_strip(); if (bt.host_line) bt.host_line(LINE_Y, false); else own_line(LINE_Y, false); break;
        case EV_TIMER_REPEATING_SLOW:
            if (bt.kit != s_kit) live_full_redraw();      // the kit changed under the page (web, preset)
            draw_rests(); draw_head(); draw_header(false); draw_strip(); if (bt.host_line) bt.host_line(LINE_Y, false); else own_line(LINE_Y, false);
            break;
        case EV_LONG_PRESS: return bt.long_target ? bt.long_target : M_BEATS_SETUP;
        default: break;
    }
    return 0;
}

// ---- Setup: one track's pots at a time --------------------------------------
#define BT_ROW_KIT  0
#define BT_ROW_LVL  1
#define BT_ROW_SWG  2
#define BT_ROW_TRK  3
#define BT_ROW_POT0 4
#define BT_NPOT     11
static const setup_item_t bt_setup_items[] = {
    {"Kit", ST_TOGGLE}, {"Level", ST_RANGE}, {"Swing", ST_RANGE}, {"Track", ST_TOGGLE},
    {"Pot 1", ST_RANGE}, {"Pot 2", ST_RANGE}, {"Pot 3", ST_RANGE}, {"Pot 4", ST_RANGE}, {"Pot 5", ST_RANGE},
    {"Pot 6", ST_RANGE}, {"Pot 7", ST_RANGE}, {"Pot 8", ST_RANGE}, {"Pot 9", ST_RANGE}, {"Pot 10", ST_RANGE}, {"Pot 11", ST_RANGE},
    {"FX1", ST_ACTION}, {"FX2", ST_ACTION},
    {"Run", ST_TOGGLE}, {"Clock Src", ST_TOGGLE}, {"Clear Track", ST_TOGGLE},
};
#define BT_ROW_FX    (BT_ROW_POT0 + BT_NPOT)
#define BT_ROW_RUN   (BT_ROW_FX + 2)
#define BT_ROW_CLK   (BT_ROW_RUN + 1)
#define BT_ROW_CLEAR (BT_ROW_RUN + 2)

static bool s_clear_ask;                 // Clear Track pressed once: the next press on it clears (any other row withdraws it)
static void bt_setup_val(int i, char *v, size_t n)
{
    int t = bt.edit_track;
    const int kit = bt.kit;
    if (i == BT_ROW_KIT) { snprintf(v, n, "%s", bt_kit_name(kit)); return; }
    if (i == BT_ROW_LVL) { snprintf(v, n, "%d", bt.level[kit]); return; }
    if (i == BT_ROW_SWG) { snprintf(v, n, "%d%%", 50 + bt.swing / 4); return; }
    if (i == BT_ROW_TRK) { snprintf(v, n, "%s", bt_track_name(kit, t)); return; }
    if (i >= BT_ROW_POT0 && i < BT_ROW_POT0 + BT_NPOT) {
        const x0x_param_t *p = bt_param(kit, t, i - BT_ROW_POT0);
        if (!p) snprintf(v, n, "-");                      // (the row's label is the pot's name: see bt_rows_build)
        else if (p->names) snprintf(v, n, "%s", p->names[bt_get(kit, t, i - BT_ROW_POT0)]);
        else snprintf(v, n, "%d", bt_get(kit, t, i - BT_ROW_POT0));
        return;
    }
    if (i >= BT_ROW_FX && i < BT_ROW_FX + 2) { snprintf(v, n, "%s >", fxrack_slot_name(&bt_rk, i - BT_ROW_FX)); return; }
    if (i == BT_ROW_RUN)   snprintf(v, n, "%s", bt.run ? "ON" : "OFF");
    if (i == BT_ROW_CLK)   snprintf(v, n, "%s", clock_source_name(clock_core_src()));
    if (i == BT_ROW_CLEAR) { if (s_clear_ask) snprintf(v, n, "clears %s: again", t == BT_TRACKS ? "all" : bt_track_name(kit, t)); else snprintf(v, n, "%s", t == BT_TRACKS ? "all" : bt_track_name(kit, t)); }
}

static void bt_adj(int i, int dir)
{
    int t = bt.edit_track;
    const int kit = bt.kit;
    if (i == BT_ROW_CLEAR && !s_clear_ask) { s_clear_ask = true; return; }     // twice: there is no way back from it
    const bool go = s_clear_ask; s_clear_ask = false;
    if (i == BT_ROW_CLEAR && !go) return;
    if (i == BT_ROW_KIT) { bt.kit = kit ? BT_808 : BT_909; return; }
    if (i == BT_ROW_LVL) { int l = bt.level[kit] + dir * 2; bt.level[kit] = (uint8_t)(l < 0 ? 0 : l > 127 ? 127 : l); return; }
    if (i == BT_ROW_SWG) { int w = bt.swing + dir * 4; bt.swing = (uint8_t)(w < 0 ? 0 : w > 100 ? 100 : w); return; }
    if (i == BT_ROW_TRK) { bt.edit_track = (t + dir + BT_TRACKS + 1) % (BT_TRACKS + 1); return; }
    if (i >= BT_ROW_POT0 && i < BT_ROW_POT0 + BT_NPOT) {
        const x0x_param_t *p = bt_param(kit, t, i - BT_ROW_POT0);
        if (!p) return;
        int v = bt_get(kit, t, i - BT_ROW_POT0);
        if (p->max != 127) v = (v + dir + p->max + 1) % (p->max + 1);
        else v += dir * 3;
        bt_set(kit, t, i - BT_ROW_POT0, v);
        return;
    }
    if (i == BT_ROW_RUN) bt.run = !bt.run;
    if (i == BT_ROW_CLK) clock_ui_cycle_src(dir);
    if (i == BT_ROW_CLEAR) {
        if (t == BT_TRACKS) for (int k = 0; k < BT_TRACKS; k++) { bt.on[kit][k] = 0; bt.acc[kit][k] = 0; }
        else { bt.on[kit][t] = 0; bt.acc[kit][t] = 0; }
    }
}

// ---- FX slot editor: one slot at a time, rows driven by the shared fxrack ----
static int s_cur_slot = 0;
static setup_menu_t bt_fx;
static setup_item_t s_fx_items[FXRACK_MAXROWS];
static int8_t s_fx_param[FXRACK_MAXROWS];
static int s_fx_n;

static void btfx_rebuild(void)
{
    s_fx_n = fxrack_menu_rows(&bt_rk, s_cur_slot, s_fx_items, s_fx_param);
    bt_fx.n = s_fx_n;
    bt_fx.title = bt.host_pat_adj ? (s_cur_slot == 0 ? "Drum FX1" : "Drum FX2") : (s_cur_slot == 0 ? "Beats FX1" : "Beats FX2");
    if (bt_fx.sel >= s_fx_n) bt_fx.sel = s_fx_n - 1;
    if (bt_fx.sel < 0) bt_fx.sel = 0;
}
static void bt_fx_val(int i, char *v, size_t n)
{
    if (i < 0 || i >= s_fx_n) { v[0] = 0; return; }
    fxrack_menu_val(&bt_rk, s_cur_slot, s_fx_param[i], v, n);
}
static void bt_fx_adj(int i, int dir)
{
    if (i < 0 || i >= s_fx_n) return;
    int p = s_fx_param[i];
    fxrack_menu_adj(&bt_rk, s_cur_slot, p, dir);
    if (p < 0) btfx_rebuild();   // effect changed -> param rows changed
}
static setup_menu_t bt_fx = {
    .items = s_fx_items, .n = 0, .title = "Beats FX",
    .aff_label = "Setup", .aff_target = M_BEATS_SETUP,
    .live_target = M_BEATS_SETUP,
    .render = bt_fx_val, .adjust = bt_fx_adj, .action = NULL,
};
static int beats_fx_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    if (event == EV_ENTERED_MENU) btfx_rebuild();
    return setup_menu_event(&bt_fx, event);
}
static int bt_setup_action(int i)
{
    if (i >= BT_ROW_FX && i < BT_ROW_FX + 2) { s_cur_slot = i - BT_ROW_FX; return M_BEATS_FX; }
    return 0;
}

// THE ROWS SHOWN (12-19): a pot's row carries the pot's name, and a track's page has only the pots it has.
// Under a host that has its own Kit / Swing / Run / Clock rows and a mixer (Groove), those and Level are left
// out: one place for each.
#define BT_NROWS ((int)(sizeof(bt_setup_items) / sizeof(bt_setup_items[0])))
static setup_item_t s_rows[BT_NROWS];
static uint8_t s_map[BT_NROWS];
static setup_menu_t bt_setup;
static void bt_rows_build(void)
{
    const bool hosted = bt.host_pat_adj != NULL;
    int n = 0;
    for (int i = 0; i < BT_NROWS; i++) {
        const char *lab = bt_setup_items[i].label;
        if (hosted && (i == BT_ROW_KIT || i == BT_ROW_LVL || i == BT_ROW_SWG || i == BT_ROW_RUN || i == BT_ROW_CLK)) continue;
        if (i >= BT_ROW_POT0 && i < BT_ROW_POT0 + BT_NPOT) {
            const x0x_param_t *p = bt_param(bt.kit, bt.edit_track, i - BT_ROW_POT0);
            if (!p) continue;
            lab = p->name;
        }
        s_rows[n] = (setup_item_t){ lab, bt_setup_items[i].kind };
        s_map[n++] = (uint8_t)i;
    }
    bt_setup.n = n;
    if (bt_setup.pos >= n) bt_setup.pos = n - 1;
}
static void bt_row_val(int i, char *v, size_t n) { bt_setup_val(s_map[i], v, n); }
static void bt_row_adj(int i, int dir)
{
    const int r = s_map[i];
    bt_adj(r, dir);
    if (r == BT_ROW_TRK || r == BT_ROW_KIT) bt_rows_build();     // another track: its pots (Kit and Track sit above the pot rows)
}
static int bt_row_act(int i) { return bt_setup_action(s_map[i]); }

static setup_menu_t bt_setup = {
    .items = s_rows,
    .n = BT_NROWS,
    .title = "Beats Setup",
    .aff_label = "Machine", .aff_target = M_MORE,
    .live_target = M_BEATS_LIVE,
    .render = bt_row_val, .adjust = bt_row_adj, .action = bt_row_act,
};

static int beats_setup_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    if (event == EV_ENTERED_MENU) {
        bt.focus_seq++;
        s_clear_ask = false;
        bt_rows_build();
        if (bt.host_pat_adj) { bt_setup.title = "Drum Setup"; bt_setup.aff_label = "Groove"; bt_setup.aff_target = M_GROOVE_HUB; }   // hosted: named as the hub names it, and back to the hub
    }
    return setup_menu_event(&bt_setup, event);
}

static void beats_register_pages(void *menusys)
{
    menusys_t *_ms = (menusys_t *)menusys;
    menusys_new_item(_ms, M_BEATS_LIVE);  menusys_item_set_default_cb(_ms, M_BEATS_LIVE, beats_live_handler);
    menusys_new_item(_ms, M_BEATS_SETUP); menusys_item_set_default_cb(_ms, M_BEATS_SETUP, beats_setup_handler);
    menusys_new_item(_ms, M_BEATS_FX);    menusys_item_set_default_cb(_ms, M_BEATS_FX, beats_fx_handler);
}

static int beats_main_event(int event, void *ev_data)
{
    (void)ev_data;
    if (event == EV_ENTERED_MENU || event == EV_TIMER_REPEATING_SLOW) {
        int fh = TFT_getfontheight();
        _bg = TFT_BLACK; TFT_fillRect(0, fh + 12, _width, 24, _bg);
        _fg = bt.run ? (color_t){0, 255, 0} : (color_t){140, 145, 160};
        char s[40];
        snprintf(s, sizeof(s), "Beats %s: %s", bt_kit_name(bt.kit), bt.run ? "running" : "stopped");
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
    .caps = MC_CLOCK | MC_FX,
};
