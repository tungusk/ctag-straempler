// Acid UI — Live = the two lines as note bars over 16 steps (height = pitch,
// white cap = accent, tail = slide) with the playhead; Setup = the selected
// line's generator settings and 303 pots.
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
#include "acid_priv.h"

#define GX 28
#define CW 18
#define LANE_Y0 22
#define LANE_H  82
#define LANE_GAP 6
#define STRIP_Y (240 - KSTRIP_H)

static const color_t k_col[AC_VOICES] = { {120, 220, 60}, {240, 150, 50} };
static const char *const k_notes[12] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
static int s_head = -2;
static kstrip_t s_strip;

// the four knobs, left to right (K5..K8), on the selected line
static void draw_strip(void)
{
    static const uint8_t dest[KSTRIP_N] = { ACM_DEC, ACM_CUT, ACM_RES, ACM_ENV };
    kstrip_cell_t c[KSTRIP_N];
    int l = ac.sel;
    for (int i = 0; i < KSTRIP_N; i++) {
        int d = dest[i], md = l * ACM_PER + d;
        const x0x_param_t *p = bass303_param(d);
        memset(&c[i], 0, sizeof(c[i]));
        if (!p) continue;
        snprintf(c[i].label, sizeof(c[i].label), "%s", p->name);
        snprintf(c[i].val, sizeof(c[i].val), "%d", ac.pot[l][d]);
        c[i].v01 = (float)ac.pot[l][d] / 127.0f;
        bool knob = cvmtx_src(&ac.mtx, md) >= 0 && ac.mtx.mode[md] == CVM_ABS;
        c[i].knob01 = ac.mtx.pos01[md];
        c[i].live = !knob || ac.mtx.live[md];      // no knob on it: no tick to show
    }
    kstrip_draw(&s_strip, STRIP_Y, c, k_col[l]);
}
static unsigned s_hdr_sig = ~0u, s_line_sig[AC_VOICES];

static unsigned line_sig(int v)
{
    unsigned h = ac.line[v].gen.seed * 31u + (ac.mute[v] ? 7u : 0u) + (v == ac.sel ? 3u : 0u);
    for (int s = 0; s < AC_STEPS; s++) h = h * 33u + ac.line[v].step[s].note * 4u + ac.line[v].step[s].flags;
    return h;
}

static void draw_lane(int v)
{
    int y0 = LANE_Y0 + v * (LANE_H + LANE_GAP);
    const bpart_t *bp = &ac.line[v];
    int lo = 127, hi = 0;
    for (int s = 0; s < AC_STEPS; s++)
        if (bstep_gate(&bp->step[s]) != G_REST) { int n = bp->step[s].note; if (n < lo) lo = n; if (n > hi) hi = n; }
    if (hi < lo) { lo = 36; hi = 48; }
    if (hi - lo < 12) hi = lo + 12;
    // THE SELECTED LINE (the one the knobs and a press act on) sits on a tinted
    // panel with a frame and a filled name tag; the other is drawn at half
    // brightness on black
    const bool sel = v == ac.sel;
    const color_t full = ac.mute[v] ? (color_t){70, 72, 78} : k_col[v];
    const color_t c = sel ? full : (color_t){ (uint8_t)(full.r / 2), (uint8_t)(full.g / 2), (uint8_t)(full.b / 2) };
    const color_t bgc = sel ? (color_t){ (uint8_t)(k_col[v].r / 22), (uint8_t)(k_col[v].g / 22), (uint8_t)(k_col[v].b / 22) } : TFT_BLACK;
    TFT_fillRect(0, y0, _width, LANE_H, bgc);
    if (sel) {
        TFT_drawRect(0, y0, _width, LANE_H, k_col[v]);
        TFT_fillRect(0, y0, 5, LANE_H, k_col[v]);
        TFT_fillRect(5, y0, 19, 17, k_col[v]);                  // the name tag
    }
    TFT_setFont(DEF_SMALL_FONT, NULL);
    if (sel) { _bg = k_col[v]; _fg = TFT_BLACK; } else { _bg = TFT_BLACK; _fg = c; }
    TFT_print(v ? "B" : "A", 10, y0 + 4);
    _bg = bgc;
    if (ac.mute[v]) { _fg = (color_t){110, 112, 118}; TFT_print("off", 7, y0 + 22); }
    TFT_setFont(DEFAULT_FONT, NULL);
    // X0X look: the notes in the upper part, and under them the two rows a 303
    // pattern sheet has — ACCENT (a lit LED on the step) and SLIDE (a bar running
    // from the step into the next). In the roll an accented note is a taller,
    // white-capped block and a slide is a ramp to the pitch it glides to.
    enum { ROW_H = 7, FLAGS_H = 2 * ROW_H + 4, ROLL_H = LANE_H - FLAGS_H - 3 };
    const int ya = y0 + ROLL_H + 2, ys = ya + ROW_H + 1;        // accent row, slide row
    const color_t dim = {36, 37, 42}, beat = {70, 72, 78};
    const color_t acc_c = ac.mute[v] ? (color_t){90, 60, 55} : sel ? (color_t){240, 70, 50} : (color_t){130, 45, 35};
    const color_t sld_c = ac.mute[v] ? (color_t){85, 78, 50} : sel ? (color_t){240, 200, 60} : (color_t){130, 108, 35};
    int ny[AC_STEPS];                                           // each step's block top, -1 = rest
    for (int s = 0; s < AC_STEPS; s++) {
        const bstep_t *st = &bp->step[s];
        ny[s] = bstep_gate(st) == G_REST ? -1
              : y0 + ROLL_H - 4 - 8 - (st->note - lo) * (ROLL_H - 20) / (hi - lo);
    }
    for (int s = 0; s < AC_STEPS; s++) {
        int x = GX + s * CW;
        const bstep_t *st = &bp->step[s];
        int g = bstep_gate(st);
        bool acc = g != G_REST && (st->flags & BS_ACCENT), sld = g != G_REST && (st->flags & BS_SLIDE);
        // the two flag rows: sockets on every step, lit where set
        TFT_fillRect(x + 5, ya, 6, ROW_H - 2, acc ? acc_c : ((s & 3) == 0 ? beat : dim));
        if (sld) TFT_fillRect(x + 8, ys + 1, CW, ROW_H - 4, sld_c);            // runs into the next step
        else     TFT_fillRect(x + 7, ys + 1, 2, ROW_H - 4, (s & 3) == 0 ? beat : dim);
        if (g == G_REST) continue;
        int y = ny[s];
        int w = (sld || g == G_TIE) ? CW : CW - 5;
        if (g == G_TIE) TFT_fillRect(x + 1, y + 2, w - 1, 4, c);
        else if (acc) { TFT_fillRect(x + 1, y - 3, w - 1, 11, c); TFT_fillRect(x + 1, y - 3, CW - 5, 3, sel ? TFT_WHITE : (color_t){140, 140, 140}); }
        else TFT_fillRect(x + 1, y, w - 1, 8, c);
        if (sld) {                                              // the glide: a ramp to the next note's pitch
            int n = (s + 1) % AC_STEPS;
            if (ny[n] >= 0 && ny[n] != y && s + 1 < AC_STEPS)
                for (int k = 0; k < 3; k++) TFT_drawLine(x + CW - 6, y + 3 + k, x + CW + 1, ny[n] + 3 + k, sld_c);
        }
    }
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _bg = bgc; _fg = acc_c; TFT_print("AC", 8, ya - 3);
    _fg = sld_c; TFT_print("SL", 8, ys - 2);
    TFT_setFont(DEFAULT_FONT, NULL);
    s_line_sig[v] = line_sig(v);
}

static void draw_head(void)
{
    int st = ac.step;
    if (st == s_head) return;
    if (s_head >= 0) TFT_fillRect(GX + s_head * CW + 1, LANE_Y0 - 6, CW - 2, 3, (color_t){30, 31, 35});
    if (st >= 0)     TFT_fillRect(GX + st * CW + 1, LANE_Y0 - 6, CW - 2, 3, (color_t){40, 200, 90});
    s_head = st;
}

static void draw_header(bool force)
{
    const clockin_t *c = clock_core();
    bool lk = c->clk.locked && clock_core_src() != CLK_SRC_OFF;
    int bpm = lk ? (int)(clock_core_beat_bpm() + 0.5f) : 0;
    const tb3po_cfg_t *g = &ac.line[ac.sel].gen;
    unsigned sig = (ac.run ? 1u : 0u) | (lk ? 2u : 0u) | ((unsigned)bpm << 2) | ((unsigned)g->root << 12) | ((unsigned)g->scale << 16) | ((unsigned)ac.sel << 20) | ((unsigned)(uint8_t)ac.host_tag[1] << 21) | ((unsigned)(uint8_t)ac.host_tag[3] << 25);
    if (!force && sig == s_hdr_sig) return;
    s_hdr_sig = sig;
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _bg = TFT_BLACK;
    TFT_fillRect(0, 0, _width, LANE_Y0 - 8, _bg);
    char b[56];
    _fg = TFT_WHITE;
    snprintf(b, sizeof(b), "Acid  %s: %s %s  %s", ac.sel ? "B" : "A", k_notes[g->root % 12], TB3PO_SCALE_NAMES[g->scale % TB3PO_NSCALES], ac.host_tag);
    TFT_print(b, 4, 2);
    if (!ac.run)      { _fg = (color_t){140, 145, 160}; snprintf(b, sizeof(b), "STOP"); }
    else if (!lk)     { _fg = (color_t){230, 170, 40};  snprintf(b, sizeof(b), "no clock"); }
    else              { _fg = (color_t){40, 200, 90};   snprintf(b, sizeof(b), "RUN  %d", bpm); }
    TFT_print(b, _width - 6 - TFT_getStringWidth(b), 2);
    TFT_setFont(DEFAULT_FONT, NULL);
}

static void live_full_redraw(void)
{
    TFT_resetclipwin();
    TFT_fillScreen(TFT_BLACK);
    for (int s = 0; s < AC_STEPS; s++) TFT_fillRect(GX + s * CW + 1, LANE_Y0 - 6, CW - 2, 3, (color_t){30, 31, 35});
    for (int v = 0; v < AC_VOICES; v++) draw_lane(v);
    kstrip_reset(&s_strip);
    draw_strip();
    s_head = -2;
    draw_head();
    draw_header(true);
}

static int acid_live_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    switch (event) {
        case EV_ENTERED_MENU: ac.focus_seq++; live_full_redraw(); break;
        case EV_FWD: case EV_BWD:
            ac.sel ^= 1;
            draw_lane(0); draw_lane(1); draw_header(true); draw_strip();
            break;
        case EV_SHORT_PRESS: ac_new_line(ac.sel); break;      // the lane repaints when the line changes
        case EV_TIMER_REPEATING_FAST:
        case EV_TIMER_REPEATING_SLOW:
            for (int v = 0; v < AC_VOICES; v++) if (line_sig(v) != s_line_sig[v]) draw_lane(v);
            draw_head();
            draw_strip();
            if (event == EV_TIMER_REPEATING_SLOW) draw_header(false);
            break;
        case EV_LONG_PRESS: return ac.long_target ? ac.long_target : M_ACID_SETUP;
        default: break;
    }
    return 0;
}

// ---- Setup ------------------------------------------------------------------
enum { R_LINE = 0, R_ON, R_NEW, R_DENS, R_ACC, R_SLD, R_ROOT, R_SCALE, R_BASE, R_OCT, R_POT0,
       R_SWING = R_POT0 + AC_POTS, R_RUN, R_CLK, R_MATRIX, R_N };
static const setup_item_t ac_setup_items[R_N] = {
    {"Line", ST_TOGGLE}, {"Playing", ST_TOGGLE}, {"New Line", ST_TOGGLE},
    {"Density", ST_RANGE}, {"Accents", ST_RANGE}, {"Slides", ST_RANGE},
    {"Root", ST_RANGE}, {"Scale", ST_TOGGLE}, {"Octave", ST_RANGE}, {"Range", ST_RANGE},
    {"Pot 1", ST_RANGE}, {"Pot 2", ST_RANGE}, {"Pot 3", ST_RANGE}, {"Pot 4", ST_RANGE},
    {"Pot 5", ST_RANGE}, {"Pot 6", ST_RANGE}, {"Pot 7", ST_RANGE}, {"Pot 8", ST_RANGE},
    {"Pot 9", ST_RANGE}, {"Pot 10", ST_RANGE}, {"Pot 11", ST_RANGE}, {"Pot 12", ST_RANGE},
    {"Swing", ST_RANGE}, {"Run", ST_TOGGLE}, {"Clock Src", ST_TOGGLE}, {"CV Matrix", ST_ACTION},
};

static void ac_setup_val(int i, char *v, size_t n)
{
    int l = ac.sel;
    const tb3po_cfg_t *g = &ac.line[l].gen;
    switch (i) {
        case R_LINE:  snprintf(v, n, "%s", l ? "B" : "A"); return;
        case R_ON:    snprintf(v, n, "%s", ac.mute[l] ? "OFF" : "ON"); return;
        case R_NEW:   snprintf(v, n, "%04X", (unsigned)(g->seed & 0xFFFF)); return;
        case R_DENS:  snprintf(v, n, "%d%%", g->density); return;
        case R_ACC:   snprintf(v, n, "%d%%", g->accent); return;
        case R_SLD:   snprintf(v, n, "%d%%", g->slide); return;
        case R_ROOT:  snprintf(v, n, "%s", k_notes[g->root % 12]); return;
        case R_SCALE: snprintf(v, n, "%s", TB3PO_SCALE_NAMES[g->scale % TB3PO_NSCALES]); return;
        case R_BASE:  snprintf(v, n, "%d", g->base_oct); return;
        case R_OCT:   snprintf(v, n, "%d oct", g->oct_range); return;
        case R_SWING: snprintf(v, n, "%d%%", 50 + ac.swing / 4); return;
        case R_RUN:   snprintf(v, n, "%s", ac.run ? "ON" : "OFF"); return;
        case R_CLK:   snprintf(v, n, "%s", clock_source_name(clock_core_src())); return;
        case R_MATRIX: snprintf(v, n, "..."); return;
        default: break;
    }
    const x0x_param_t *p = bass303_param(i - R_POT0);
    if (!p) snprintf(v, n, "-");
    else if (p->names) snprintf(v, n, "%s %s", p->name, p->names[ac.pot[l][i - R_POT0]]);
    else snprintf(v, n, "%s %d", p->name, ac.pot[l][i - R_POT0]);
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void ac_adj(int i, int dir)
{
    int l = ac.sel;
    tb3po_cfg_t *g = &ac.line[l].gen;
    bool regen = true;
    switch (i) {
        case R_LINE:  ac.sel ^= 1; return;
        case R_ON:    ac.mute[l] = !ac.mute[l]; return;
        case R_NEW:   ac_new_line(l); return;
        case R_DENS:  g->density = (uint8_t)clampi(g->density + dir * 5, 5, 100); break;
        case R_ACC:   g->accent = (uint8_t)clampi(g->accent + dir * 5, 0, 100); break;
        case R_SLD:   g->slide = (uint8_t)clampi(g->slide + dir * 5, 0, 100); break;
        case R_ROOT:  g->root = (uint8_t)((g->root + dir + 12) % 12); break;
        case R_SCALE: g->scale = (uint8_t)((g->scale + dir + TB3PO_NSCALES) % TB3PO_NSCALES); break;
        case R_BASE:  g->base_oct = (uint8_t)clampi(g->base_oct + dir, 0, 4); break;
        case R_OCT:   g->oct_range = (uint8_t)clampi(g->oct_range + dir, 1, 3); break;
        case R_SWING: ac.swing = (uint8_t)clampi(ac.swing + dir * 4, 0, 100); return;
        case R_RUN:   ac.run = !ac.run; return;
        case R_CLK:   clock_ui_cycle_src(dir); return;
        default: regen = false; break;
    }
    if (regen) { tb3po_generate(&ac.line[l]); return; }   // same seed, new settings
    const x0x_param_t *p = bass303_param(i - R_POT0);
    if (!p) return;
    int v = ac.pot[l][i - R_POT0];
    if (p->max != 127) v = (v + dir + p->max + 1) % (p->max + 1);
    else v = clampi(v + dir * 3, 0, 127);
    ac.pot[l][i - R_POT0] = (uint8_t)v;
    // a knob that owns this pot lets go until it moves again
    for (int d = 0; d < ACM_PER; d++) if (i - R_POT0 == d) cvmtx_rearm_dest(&ac.mtx, l * ACM_PER + d);
}

static int ac_setup_action(int i) { return i == R_MATRIX ? M_ACID_MATRIX : 0; }

static setup_menu_t ac_setup = {
    .items = ac_setup_items, .n = R_N,
    .title = "Acid Setup",
    .aff_label = "Machine", .aff_target = M_MORE,
    .live_target = M_ACID_LIVE,
    .render = ac_setup_val, .adjust = ac_adj, .action = ac_setup_action,
};

static int acid_setup_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    if (event == EV_ENTERED_MENU) ac.focus_seq++;
    return setup_menu_event(&ac_setup, event);
}
static int acid_matrix_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    return cvmtx_menu_event(&ac.mtx, event, "Acid CV Matrix", M_ACID_SETUP, M_ACID_LIVE);
}

static void acid_register_pages(void *menusys)
{
    menusys_t *_ms = (menusys_t *)menusys;
    menusys_new_item(_ms, M_ACID_LIVE);   menusys_item_set_default_cb(_ms, M_ACID_LIVE, acid_live_handler);
    menusys_new_item(_ms, M_ACID_SETUP);  menusys_item_set_default_cb(_ms, M_ACID_SETUP, acid_setup_handler);
    menusys_new_item(_ms, M_ACID_MATRIX); menusys_item_set_default_cb(_ms, M_ACID_MATRIX, acid_matrix_handler);
}

static int acid_main_event(int event, void *ev_data)
{
    (void)ev_data;
    if (event == EV_ENTERED_MENU || event == EV_TIMER_REPEATING_SLOW) {
        int fh = TFT_getfontheight();
        _bg = TFT_BLACK; TFT_fillRect(0, fh + 12, _width, 24, _bg);
        _fg = ac.run ? (color_t){40, 200, 90} : (color_t){140, 145, 160};
        char s[40];
        snprintf(s, sizeof(s), "Acid: %s", ac.run ? "running" : "stopped");
        TFT_print(s, 6, fh + 16);
    }
    return 0;
}

static const char *const acid_main_items[] = {"Live", "Setup"};
static const int acid_main_targets[] = {M_ACID_LIVE, M_ACID_SETUP};

const machine_ui_t acid_menu_ui = {
    .main_items = acid_main_items,
    .main_targets = acid_main_targets,
    .n_main = 2,
    .register_pages = acid_register_pages,
    .main_event = acid_main_event,
    .boot_target = M_ACID_LIVE,
    .setup = &ac_setup,
    .caps = MC_CLOCK | MC_MATRIX,
};
