// Acid UI — Live = the two lines as note bars over 16 steps (height = pitch,
// white cap = accent, tail = slide) with the playhead; Setup = the selected
// line's generator settings and 303 pots.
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
#include "acid_priv.h"

#define GX 28
#define CW 18
#define LANE_Y0 22
#define LANE_H  76                  // (82 until 12-19: room for a host's status line under the lanes)
// (centred in the gap between the lanes and the strip's labels at 240 - KSTRIP_H + 5, now the strip has no rule: 12-20)
#define LINE_BOT (LANE_Y0 + 2 * LANE_H + LANE_GAP)
#define LINE_Y (LINE_BOT + (240 - KSTRIP_H + 5 - LINE_BOT - 20) / 2)
#define LANE_GAP 6
#define STRIP_Y (240 - KSTRIP_H)

static const color_t k_col[AC_VOICES] = { {0, 255, 0}, {50, 185, 255} };     // (12-13, Arlo: the blue as bright as the green; it was {0,120,255})
//   // saturated RGB: drums are red, line A green, line B blue
static const char *const k_notes[12] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
static int s_head = -2;
static kstrip_t s_strip;

// the four knobs, left to right (K5..K8), on the selected line
static void draw_strip(void)
{
    static const uint8_t dest[KSTRIP_N] = { ACM_CUT, ACM_RES, ACM_ENV, ACM_DEC };
    kstrip_cell_t c[KSTRIP_N];
    int l = ac.sel;
    for (int i = 0; i < KSTRIP_N; i++) {
        int d = dest[i], md = d;               // the first four matrix entries are the selected line's
        const x0x_param_t *p = bass303_param(d);
        memset(&c[i], 0, sizeof(c[i]));
        if (!p) continue;
        snprintf(c[i].label, sizeof(c[i].label), "%s", AC_IS_PAD(ac.eng[l]) ? pad_pot_name(d) : p->name);
        snprintf(c[i].val, sizeof(c[i].val), "%d", ac.pot[l][d]);
        c[i].v01 = (float)ac.pot[l][d] / 127.0f;
        { int e = ac.pot[l][d] + ac.ext_off[l][d]; e = e < 0 ? 0 : e > 127 ? 127 : e;       // a host's hand on it (Groove: CV matrix, wander, arranger)
          c[i].has_mod = e != ac.pot[l][d]; c[i].mod01 = (float)e / 127.0f; }
        bool knob = cvmtx_src(&ac.mtx, md) >= 0 && ac.mtx.mode[md] == CVM_ABS;
        c[i].knob01 = ac.mtx.pos01[md];
        c[i].live = !knob || ac.mtx.live[md];      // no knob on it: no tick to show
    }
    if (ac.host_strip) ac.host_strip(c);
    kstrip_draw(&s_strip, STRIP_Y, c, k_col[l]);
}
static unsigned s_hdr_sig = ~0u, s_line_sig[AC_VOICES];

// THE CURSOR. Like the drum grid, it sits either on a LABEL (turn = next label)
// or on a step of that label's row (turn = along the row; off either end comes
// back out). Labels, top to bottom: the pattern tag (when a host has patterns),
// then for each line its name (press = a new generated line), NT (the notes:
// press a step, then turn = pitch, down through TIE to REST), AC and SL (press
// a step = accent / slide on or off).
enum { ROW_NAME = 0, ROW_NT, ROW_AC, ROW_SL, ROWS };
static int s_stop = 1;          // 0 = pattern tag, then 1 + line * ROWS + row
static int s_step = -1;         // -1 = on the label
static bool s_nedit, s_pedit;   // turning changes the step's pitch / the pattern
static int stop_line(void) { return s_stop < 1 ? ac.sel : (s_stop - 1) / ROWS; }
static int stop_row(void)  { return s_stop < 1 ? -1 : (s_stop - 1) % ROWS; }

// the pitches a step can take: the line's scale across its octave range, as the
// generator would choose from
static int note_set(int v, uint8_t *out)
{
    static const int8_t deg[TB3PO_NSCALES][8] = {      // tb3po.c's SCALES, same order; -1 ends
        {0, 2, 3, 5, 7, 8, 10, -1}, {0, 1, 3, 5, 7, 8, 10, -1}, {0, 2, 3, 5, 7, 8, 11, -1},
        {0, 3, 5, 7, 10, -1},       {0, 2, 3, 5, 7, 9, 10, -1}, {0, 2, 4, 5, 7, 9, 11, -1},
        {0, -1}, {0, 3, -1}, {0, 7, 10, -1}, {0, 1, 7, 10, -1}, {0, 2, 3, 7, -1},       // the sparse sets, each note once
    };
    const tb3po_cfg_t *g = &ac.line[v].gen;
    const int8_t *d = deg[g->scale < TB3PO_NSCALES ? g->scale : 0];
    int range = g->oct_range < 1 ? 1 : g->oct_range > 3 ? 3 : g->oct_range, n = 0;
    int base = 12 * (g->base_oct + 1) + g->root;
    for (int o = 0; o < range; o++)
        for (int i = 0; d[i] >= 0; i++) { int x = base + d[i] + 12 * o; if (x >= 0 && x <= 127) out[n++] = (uint8_t)x; }
    if (base + 12 * range <= 127) out[n++] = (uint8_t)(base + 12 * range);       // the top root
    return n;
}

// turn on a step in pitch edit: REST < TIE < the scale's notes, low to high
static void note_turn(int v, int step, int dir)
{
    uint8_t set[24];
    int n = note_set(v, set);
    bstep_t *st = &ac.line[v].step[step];
    int g = bstep_gate(st), idx;
    if (g == G_REST) idx = 0;
    else if (g == G_TIE) idx = 1;
    else {
        int best = 0, bd = 999;
        for (int i = 0; i < n; i++) { int e = (int)set[i] - (int)st->note; if (e < 0) e = -e; if (e < bd) { bd = e; best = i; } }
        idx = best + 2;
    }
    idx += dir;
    if (idx < 0) idx = 0;
    if (idx > n + 1) idx = n + 1;
    if (idx == 0)      st->flags = (uint8_t)((st->flags & ~BS_GATE_MASK) | G_REST);
    else if (idx == 1) st->flags = (uint8_t)((st->flags & ~BS_GATE_MASK) | G_TIE);
    else { st->note = set[idx - 2]; st->flags = (uint8_t)((st->flags & ~BS_GATE_MASK) | G_NOTE); }
    machine_state_dirty();
}

static bool pad_view(int v) { return AC_IS_PAD(ac.eng[v]) && ac.pseq[v] != AC_PS_LINE; }

static unsigned line_sig(int v)
{
    if (pad_view(v)) {                       // the pad's own sequence: its chords, and which one is playing
        unsigned h = 0x9AD0u + ((ac.host_mute >> v) & 1u) * 0x51u + (ac.mute[v] ? 7u : 0u) + (v == ac.sel ? 3u : 0u) + ac.pseq[v] * 5u + ac.pbars[v] * 17u;
        const int cnt = ac.pseq[v] == AC_PS_PROG ? 4 : 1;
        for (int k = 0; k < cnt; k++) { int n[3]; ac_pad_chord(v, k, n); h = h * 33u + (unsigned)(n[0] + n[1] * 128 + n[2] * 16384); }
        return h * 5u + (unsigned)ac_pad_pos(v, NULL, NULL) + (ac.run ? 100u : 0u);
    }
    unsigned h = ac.line[v].gen.seed * 31u + ((ac.host_mute >> v) & 1u) * 0x51u + (ac.mute[v] ? 7u : 0u) + (v == ac.sel ? 3u : 0u) + (unsigned)ac.eng[v] * 11u;
    for (int s = 0; s < AC_STEPS; s++) h = h * 33u + ac.line[v].step[s].note * 4u + ac.line[v].step[s].flags;
    if (ac.host_dens[v]) for (int s = 0; s < AC_STEPS; s++) h = h * 3u + (unsigned)ac_dens_gate(v, s, bstep_gate(&ac.line[v].step[s]));   // a host's density: redraw when a step comes or goes
    return h;
}

// A PAD LINE'S LANE: its own sequence, not the step line it no longer plays. Four
// boxes for Prog's four chords (one wide box for Root), each showing its three
// notes by pitch; the chord playing is lit, and a bar under it fills as it runs.
enum { PADV_X = GX, PADV_W = AC_STEPS * CW };
static int s_pad_seg[AC_VOICES] = { -1, -1 };
static void pad_box(int v, int k, int cnt, int *x, int *w) { (void)v; *w = PADV_W / cnt; *x = PADV_X + k * *w; }
static void draw_pad_prog(int v, bool force)
{
    if (!pad_view(v)) return;
    const int cnt = ac.pseq[v] == AC_PS_PROG ? 4 : 1;
    int at, of, x, w;
    const int pos = ac_pad_pos(v, &at, &of);
    pad_box(v, pos, cnt, &x, &w);
    const int y = LANE_Y0 + v * (LANE_H + LANE_GAP) + LANE_H - 8, tw = w - 6;
    const int seg = ac.run ? pos * 1024 + (at + 1) * tw / of : -1;
    if (!force && seg == s_pad_seg[v]) return;
    s_pad_seg[v] = seg;
    const color_t full = ac.mute[v] ? (color_t){70, 72, 78} : (ac.host_mute & (1u << v)) ? (color_t){ (uint8_t)(k_col[v].r / 3), (uint8_t)(k_col[v].g / 3), (uint8_t)(k_col[v].b / 3) } : k_col[v];
    const int fill = seg < 0 ? 0 : (at + 1) * tw / of;
    TFT_fillRect(x + 3, y, fill, 4, full);
    TFT_fillRect(x + 3 + fill, y, tw - fill, 4, (color_t){36, 37, 42});
}
static void draw_pad_lane(int v, int y0, color_t c, color_t bgc)
{
    const int cnt = ac.pseq[v] == AC_PS_PROG ? 4 : 1;
    const int pos = ac_pad_pos(v, NULL, NULL);
    int n[4][3], lo = 127, hi = 0;
    for (int k = 0; k < cnt; k++) { ac_pad_chord(v, k, n[k]); for (int i = 0; i < 3; i++) { if (n[k][i] < lo) lo = n[k][i]; if (n[k][i] > hi) hi = n[k][i]; } }
    if (hi - lo < 12) hi = lo + 12;
    const int top = y0 + 5, h = LANE_H - 22;                     // where the notes go
    static const char *const k_nn[12] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
    TFT_setFont(DEF_SMALL_FONT, NULL);
    for (int k = 0; k < cnt; k++) {
        int x, w; pad_box(v, k, cnt, &x, &w);
        const bool on = k == pos && ac.run;
        const color_t cc = on ? c : (color_t){ (uint8_t)(c.r / 3), (uint8_t)(c.g / 3), (uint8_t)(c.b / 3) };
        TFT_drawRoundRect(x + 1, y0 + 2, w - 3, LANE_H - 4, 4, on ? c : (color_t){50, 52, 58});
        for (int i = 0; i < 3; i++) {
            const int y = top + h - 5 - (n[k][i] - lo) * (h - 6) / (hi - lo);
            TFT_fillRoundRect(x + 22, y, w - 30, 5, 2, cc);
        }
        _bg = bgc; _fg = on ? TFT_WHITE : (color_t){110, 112, 118};
        TFT_print((char *)k_nn[((n[k][0] % 12) + 12) % 12], x + 6, y0 + 6);     // the chord's root
    }
    TFT_setFont(DEFAULT_FONT, NULL);
    _bg = bgc;
    draw_pad_prog(v, true);
    s_line_sig[v] = line_sig(v);
}

static void draw_lane(int v)
{
    int y0 = LANE_Y0 + v * (LANE_H + LANE_GAP);
    const bpart_t *bp = &ac.line[v];
    static bpart_t s_eff;                                       // the line as it PLAYS under a host's density push (UI task only)
    if (ac.host_dens[v] && !AC_IS_PAD(ac.eng[v])) {
        s_eff = *bp;
        for (int s = 0; s < AC_STEPS; s++) {
            const int g0 = bstep_gate(&s_eff.step[s]), g1 = ac_dens_gate(v, s, g0);
            if (g1 != g0) s_eff.step[s].flags = (uint8_t)(g1 == G_REST ? G_REST : G_NOTE);
        }
        bp = &s_eff;
    }
    int lo = 127, hi = 0;
    for (int s = 0; s < AC_STEPS; s++)
        if (bstep_gate(&bp->step[s]) != G_REST) { int n = bp->step[s].note; if (n < lo) lo = n; if (n > hi) hi = n; }
    if (hi < lo) { lo = 36; hi = 48; }
    if (hi - lo < 12) hi = lo + 12;
    // THE SELECTED LINE (the one the knobs and a press act on) sits on a tinted
    // panel with a frame and a filled name tag; the other is drawn at half
    // brightness on black
    const bool sel = v == ac.sel;
    const bool rest = !ac.mute[v] && (ac.host_mute & (1u << v));       // a host is resting it (an arranger's intro, a break): dimmed, and it says so
    const color_t full = ac.mute[v] ? (color_t){70, 72, 78} : rest ? (color_t){ (uint8_t)(k_col[v].r / 3), (uint8_t)(k_col[v].g / 3), (uint8_t)(k_col[v].b / 3) } : k_col[v];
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
    else if (rest) { _fg = (color_t){150, 152, 160}; TFT_print("rst", 6, y0 + 36); }
    else if (AC_IS_PAD(ac.eng[v])) { _fg = c; TFT_print(ac.eng[v] == AC_ENG_GLASS ? "gls" : "pad", 6, y0 + 22); }
    else if (ac.eng[v] == AC_ENG_MOD) { _fg = c; TFT_print("mod", 6, y0 + 22); }
    TFT_setFont(DEFAULT_FONT, NULL);
    if (pad_view(v)) { draw_pad_lane(v, y0, c, bgc); return; }
    // X0X look: the notes in the upper part, and under them the two rows a 303
    // pattern sheet has — ACCENT (a lit LED on the step) and SLIDE (a bar running
    // from the step into the next). In the roll an accented note is a taller,
    // white-capped block and a slide is a ramp to the pitch it glides to.
    enum { ROW_H = 7, FLAGS_H = 2 * ROW_H + 4, ROLL_H = LANE_H - FLAGS_H - 3 };
    const int ya = y0 + ROLL_H + 2, ys = ya + ROW_H + 1;        // accent row, slide row
    const color_t dim = {36, 37, 42}, beat = {70, 72, 78};
    const color_t acc_c = ac.mute[v] ? (color_t){90, 60, 55} : sel ? (color_t){255, 0, 0} : (color_t){130, 0, 0};
    // the slide marks: yellow-green on line A, pale blue on line B so each lane keeps to its own colour (Arlo 12-13)
    const color_t sld_c = ac.mute[v] ? (color_t){85, 78, 50} : v ? (sel ? (color_t){170, 225, 255} : (color_t){85, 112, 128})
                                                                 : (sel ? (color_t){255, 220, 0} : (color_t){130, 112, 0});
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
        // rounded bars; an accent's white cap follows the top corners
        if (g == G_TIE) TFT_fillRoundRect(x + 1, y + 2, w - 1, 4, 2, c);
        else if (acc) {
            TFT_fillRoundRect(x + 1, y - 3, w - 1, 11, 3, sel ? TFT_WHITE : (color_t){140, 140, 140});
            TFT_fillRoundRect(x + 1, y, w - 1, 8, 3, c);
            TFT_fillRect(x + 1, y, w - 1, 3, c);                 // square the join under the cap
        }
        else TFT_fillRoundRect(x + 1, y, w - 1, 8, 3, c);
        if (sld) {                                              // the glide: a ramp to the next note's pitch
            int n = (s + 1) % AC_STEPS;
            if (ny[n] >= 0 && ny[n] != y && s + 1 < AC_STEPS)
                for (int k = 0; k < 3; k++) TFT_drawLine(x + CW - 6, y + 3 + k, x + CW + 1, ny[n] + 3 + k, sld_c);
        }
    }
    TFT_setFont(DEF_SMALL_FONT, NULL);
    // row labels; the one under the cursor is inverted, and a step under the
    // cursor gets a frame (green while its pitch is being turned)
    const bool mine = s_stop >= 1 && stop_line() == v;
    const int row = mine ? stop_row() : -1;
    const color_t nt_c = sel ? (color_t){200, 205, 215} : (color_t){100, 103, 110};
    struct { const char *t; int y; color_t c; int r; } lab[3] = {
        { "NT", y0 + ROLL_H / 2 - 2, nt_c, ROW_NT }, { "AC", ya - 3, acc_c, ROW_AC }, { "SL", ys - 2, sld_c, ROW_SL } };
    for (int i = 0; i < 3; i++) {
        bool on = row == lab[i].r && s_step < 0;
        if (on) { TFT_fillRect(6, lab[i].y - 1, 18, 11, lab[i].c); _bg = lab[i].c; _fg = TFT_BLACK; }
        else    { _bg = bgc; _fg = lab[i].c; }
        TFT_print((char *)lab[i].t, 8, lab[i].y);
    }
    _bg = bgc;
    if (mine && s_step >= 0) {
        int x = GX + s_step * CW;
        color_t cc = s_nedit ? (color_t){40, 220, 100} : TFT_WHITE;
        if (row == ROW_NT)      { TFT_drawRect(x - 1, y0 + 1, CW, ROLL_H, cc); if (s_nedit) TFT_drawRect(x, y0 + 2, CW - 2, ROLL_H - 2, cc); }
        else if (row == ROW_AC) TFT_drawRect(x + 2, ya - 2, 12, ROW_H + 2, cc);
        else if (row == ROW_SL) TFT_drawRect(x + 2, ys - 1, 12, ROW_H, cc);
    }
    TFT_setFont(DEFAULT_FONT, NULL);
    s_line_sig[v] = line_sig(v);
}

static void draw_head(void)
{
    int st = ac.step;
    // A HOST'S LOOP IS SHOWN: the steps of its window are amber along the cursor strip (when it holds a line)
    const int ln = (ac.host_loop_n && ac.host_loop_mask) ? ac.host_loop_n : 0, l0 = ac.host_loop_s0;
    #define AC_HEAD_BASE(s) (ln && (((s) - l0) & 15) < ln)   /* in the window: a thin amber line, not a block */
    static unsigned s_lsig;
    const unsigned ls = ln ? (unsigned)ln * 32u + (unsigned)l0 + 1u : 0u;
    if (ls != s_lsig || (s_head < 0 && ls)) {
        s_lsig = ls;
        for (int s = 0; s < 16; s++) { if (AC_HEAD_BASE(s)) { TFT_fillRect(GX + s * CW + 1, LANE_Y0 - 6, CW - 2, 2, TFT_BLACK); TFT_fillRect(GX + s * CW + 1, LANE_Y0 - 6 + 2, CW - 2, 1, (color_t){255, 170, 0}); } else TFT_fillRect(GX + s * CW + 1, LANE_Y0 - 6, CW - 2, 3, (color_t){30, 31, 35}); }
        s_head = -1;
    }
    if (st == s_head) return;
    if (s_head >= 0) { if (AC_HEAD_BASE(s_head)) { TFT_fillRect(GX + s_head * CW + 1, LANE_Y0 - 6, CW - 2, 2, TFT_BLACK); TFT_fillRect(GX + s_head * CW + 1, LANE_Y0 - 6 + 2, CW - 2, 1, (color_t){255, 170, 0}); } else TFT_fillRect(GX + s_head * CW + 1, LANE_Y0 - 6, CW - 2, 3, (color_t){30, 31, 35}); }
    if (st >= 0)     TFT_fillRect(GX + st * CW + 1, LANE_Y0 - 6, CW - 2, 3, (ln && ((st - l0) & 15) < ln) ? (color_t){255, 255, 255} : (color_t){0, 255, 0});
    #undef AC_HEAD_BASE
    s_head = st;
}

static void draw_header(bool force)
{
    const clockin_t *c = clock_core();
    bool lk = c->clk.locked && clock_core_src() != CLK_SRC_OFF;
    int bpm = lk ? (int)(clock_core_beat_bpm() + 0.5f) : 0;
    const tb3po_cfg_t *g = &ac.line[ac.sel].gen;
    unsigned sig = (ac.run ? 1u : 0u) | (lk ? 2u : 0u) | ((unsigned)bpm << 2) | ((unsigned)g->root << 12) | ((unsigned)g->scale << 16) | ((unsigned)ac.sel << 20) | (s_stop == 0 ? 0x40000000u : 0u) | (s_pedit ? 0x80000000u : 0u);
    for (const char *q = ac.host_tag; *q; q++) sig = sig * 131u + (unsigned char)*q;
    if (!force && sig == s_hdr_sig) return;
    s_hdr_sig = sig;
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _bg = TFT_BLACK;
    TFT_fillRect(0, 0, _width, LANE_Y0 - 8, _bg);
    char b[56];
    _fg = TFT_WHITE;
    snprintf(b, sizeof(b), "Acid  %s: %s %s", ac.sel ? "B" : "A", k_notes[g->root % 12], TB3PO_SCALE_NAMES[g->scale % TB3PO_NSCALES]);
    TFT_print(b, 4, 2);
    if (ac.host_tag[0]) {                      // the pattern tag: white under the cursor, green while turning
        int x = 4 + TFT_getStringWidth(b) + 10, w = TFT_getStringWidth(ac.host_tag) + 8;
        color_t bg = s_stop != 0 ? TFT_BLACK : s_pedit ? (color_t){0, 255, 0} : TFT_WHITE;
        TFT_fillRect(x - 4, 0, w, LANE_Y0 - 9, bg);
        _bg = bg; _fg = s_stop == 0 ? TFT_BLACK : (color_t){170, 175, 190};
        TFT_print(ac.host_tag, x, 2);
        _bg = TFT_BLACK;
    }
    if (!ac.run)      { _fg = (color_t){140, 145, 160}; snprintf(b, sizeof(b), "STOP"); }
    else if (!lk)     { _fg = (color_t){255, 170, 0};  snprintf(b, sizeof(b), "no clock"); }
    else              { _fg = (color_t){0, 255, 0};   snprintf(b, sizeof(b), "RUN  %d", bpm); }
    TFT_print(b, _width - 6 - TFT_getStringWidth(b), 2);
    TFT_setFont(DEFAULT_FONT, NULL);
}

// on its own (no host): the machine's own button line, where a host would draw its (12-22)
static void own_line(int y, bool force)
{
    const bool lk = clock_core()->clk.locked && clock_core_src() != CLK_SRC_OFF;
    const btnline_t l = { .a = ac.run ? "STOP" : "START", .b = (ac.sel & 1) ? "NEW B" : "NEW A", .r = lk ? "LOCK" : "NO CLOCK",
                          .ca = ac.run ? BTNLINE_PLAY : BTNLINE_PLAIN, .cb = BTNLINE_PLAIN, .cr = lk ? BTNLINE_PLAY : BTNLINE_WAIT };
    (void)y;
    btnline_over_strip(STRIP_Y, &l, force);
    _bg = TFT_BLACK;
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
    if (ac.host_line) ac.host_line(LINE_Y, true); else own_line(LINE_Y, true);
}

static int acid_live_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    switch (event) {
        case EV_ENTERED_MENU:
            ac.focus_seq++;
            if (s_stop == 0 && !ac.host_pat_adj) s_stop = 1;
            while (s_stop >= 1 && stop_row() != ROW_NAME && pad_view(stop_line())) { s_stop--; s_step = -1; }   // (its step rows are not shown)
            if (s_stop >= 1) ac.sel = stop_line();
            s_nedit = s_pedit = false;
            live_full_redraw(); break;
        case EV_FWD: case EV_BWD: {
            int dir = event == EV_FWD ? 1 : -1;
            if (s_stop == 0 && s_pedit) { if (ac.host_pat_adj) ac.host_pat_adj(dir); draw_header(true); break; }
            if (s_step >= 0 && s_nedit) { note_turn(stop_line(), s_step, dir); draw_lane(stop_line()); break; }
            if (s_step >= 0) {                              // along the row; off either end = back to the label
                int ns = s_step + dir;
                s_step = (ns < 0 || ns >= AC_STEPS) ? -1 : ns;
                draw_lane(stop_line());
                break;
            }
            int lo = ac.host_pat_adj ? 0 : 1, n = 1 + AC_VOICES * ROWS;
            // (a lane showing its pad has no step rows on screen: the cursor goes by them. It used to stop three
            //  times on nothing, and a press there edited the hidden step line)
            for (int g = 0; g < n; g++) {
                s_stop += dir;
                if (s_stop < lo) s_stop = n - 1; else if (s_stop >= n) s_stop = lo;
                if (s_stop == 0 || stop_row() == ROW_NAME || !pad_view(stop_line())) break;
            }
            s_pedit = false;
            if (s_stop >= 1) ac.sel = stop_line();
            draw_lane(0); draw_lane(1); draw_header(true); draw_strip();
            break;
        }
        case EV_SHORT_PRESS: {
            int v = stop_line(), row = stop_row();
            if (s_stop == 0) { s_pedit = !s_pedit; draw_header(true); break; }
            if (s_step < 0) {
                if (row == ROW_NAME) { ac_new_line(v); break; }     // the lane repaints when the line changes
                s_step = 0; s_nedit = false; draw_lane(v); break;
            }
            bstep_t *st = &ac.line[v].step[s_step];
            if (row == ROW_NT) s_nedit = !s_nedit;
            else if (bstep_gate(st) != G_REST) {            // flags mean nothing on a rest
                st->flags ^= (row == ROW_AC) ? BS_ACCENT : BS_SLIDE;
                machine_state_dirty();
            }
            draw_lane(v);
            break;
        }
        case EV_TIMER_REPEATING_FAST:
        case EV_TIMER_REPEATING_SLOW:
            if (event == EV_TIMER_REPEATING_FAST) ui_fast_tick_request(40);   // the playhead (beats_menu.c)
            for (int v = 0; v < AC_VOICES; v++) if (line_sig(v) != s_line_sig[v]) draw_lane(v);
            for (int v = 0; v < AC_VOICES; v++) draw_pad_prog(v, false);
            draw_head();
            draw_strip();
            if (ac.host_line) ac.host_line(LINE_Y, false); else own_line(LINE_Y, false);
            if (event == EV_TIMER_REPEATING_SLOW) draw_header(false);
            break;
        case EV_LONG_PRESS: return ac.long_target ? ac.long_target : M_ACID_SETUP;
        default: break;
    }
    return 0;
}

// ---- Setup ------------------------------------------------------------------
enum { R_LINE = 0, R_ENG, R_PSEQ, R_PBARS, R_PATK, R_PREL, R_ON, R_NEW, R_DENS, R_ACC, R_SLD, R_DROP, R_ROOT, R_SCALE, R_BASE, R_OCT, R_POT0,
       R_SWING = R_POT0 + AC_POTS, R_RUN, R_CLK, R_MATRIX, R_N };
static const setup_item_t ac_setup_items[R_N] = {
    {"Line", ST_TOGGLE}, {"Voice", ST_TOGGLE}, {"Pad Plays", ST_TOGGLE}, {"Chord Length", ST_TOGGLE}, {"Pad Attack", ST_RANGE}, {"Pad Release", ST_RANGE}, {"Playing", ST_TOGGLE}, {"New Line", ST_TOGGLE},   // (New Line: a press writes one)
    {"Density", ST_RANGE}, {"Accents", ST_RANGE}, {"Slides", ST_RANGE}, {"Offbeat Chance", ST_RANGE},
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
        case R_ENG:   snprintf(v, n, "%s", ac_eng_names[ac.eng[l] % AC_ENG_N]); return;
        case R_PSEQ:  snprintf(v, n, "%s", AC_IS_PAD(ac.eng[l]) ? ac_ps_names[ac.pseq[l] % AC_PS_N] : "-"); return;
        case R_DROP:  snprintf(v, n, "%d%%", 100 - ac.drop[l]); return;
        case R_PATK:  if (AC_IS_PAD(ac.eng[l])) snprintf(v, n, "%d", ac.penv[l][0]); else snprintf(v, n, "-"); return;
        case R_PREL:  if (AC_IS_PAD(ac.eng[l])) snprintf(v, n, "%d", ac.penv[l][1]); else snprintf(v, n, "-"); return;
        case R_PBARS: { const int b = ac.pbars[l] ? ac.pbars[l] : 4; snprintf(v, n, "%d bar%s", b, b > 1 ? "s" : ""); } return;   // of the main loop: the four chords take 4..32 bars
        case R_ON:    snprintf(v, n, "%s", ac.mute[l] ? "OFF" : "ON"); return;
        case R_NEW:   snprintf(v, n, "press"); return;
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
    if (!p) snprintf(v, n, "-");                          // (the row's label is the pot's name: see ac_rows_build)
    else if (p->names) snprintf(v, n, "%s", p->names[ac.pot[l][i - R_POT0]]);
    else snprintf(v, n, "%d", ac.pot[l][i - R_POT0]);
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static void ac_adj(int i, int dir)
{
    int l = ac.sel;
    tb3po_cfg_t *g = &ac.line[l].gen;
    bool regen = true;
    switch (i) {
        case R_LINE:  ac.sel ^= 1; return;
        case R_ENG:   ac.eng[l] = (uint8_t)((ac.eng[l] + dir + AC_ENG_N) % AC_ENG_N); return;
        case R_PSEQ:  ac.pseq[l] = (uint8_t)((ac.pseq[l] + dir + AC_PS_N) % AC_PS_N); return;
        case R_DROP:  ac.drop[l] = (uint8_t)clampi((int)ac.drop[l] - dir * 5, 0, 100); return;
        case R_PATK:  ac.penv[l][0] = (uint8_t)clampi((int)ac.penv[l][0] + dir * 4, 0, 127); return;
        case R_PREL:  ac.penv[l][1] = (uint8_t)clampi((int)ac.penv[l][1] + dir * 4, 0, 127); return;
        case R_PBARS: { int b = ac.pbars[l] ? ac.pbars[l] : 4; b = dir > 0 ? b * 2 : b / 2; ac.pbars[l] = (uint8_t)clampi(b, 1, 8); return; }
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
    for (int d = 0; d < ACM_PER; d++) if (i - R_POT0 == d) cvmtx_rearm_dest(&ac.mtx, d);
}

static int ac_setup_action(int i) { return i == R_MATRIX ? M_ACID_MATRIX : 0; }

// THE ROWS SHOWN (12-19). The page lists what the selected line's voice uses, by name: a 303 line has no pad
// rows and a pad line has its four pots and no 303 ones; a pot's row carries the pot's name. Under a host that
// owns the transport, the swing and the mix (Groove), Swing / Run / Clock and the 303's Volume are left out:
// the first two were overwritten every block and did nothing.
static setup_item_t s_rows[R_N];
static uint8_t s_map[R_N];
static setup_menu_t ac_setup;
static void ac_rows_build(void)
{
    const int l = ac.sel; const bool pad = AC_IS_PAD(ac.eng[l]), hosted = ac.host_pat_adj != NULL;
    const bool gen = !pad || ac.pseq[l] == AC_PS_LINE;          // the step line is heard: its generator rows
    int n = 0;
    for (int i = 0; i < R_N; i++) {
        bool show = true; const char *lab = ac_setup_items[i].label;
        if (i == R_PSEQ || i == R_PBARS || i == R_PATK || i == R_PREL) show = pad;
        else if (i == R_NEW || i == R_DENS || i == R_ACC || i == R_SLD || i == R_DROP || i == R_BASE || i == R_OCT) show = gen;
        else if (i >= R_POT0 && i < R_POT0 + AC_POTS) {
            const int k = i - R_POT0; const x0x_param_t *p = bass303_param(k);
            show = p && (pad ? k < ACM_PER : !(hosted && !strcmp(p->name, "Volume")));
            if (p) lab = (pad && k < ACM_PER) ? pad_pot_name(k) : p->name;
        }
        else if (i == R_SWING || i == R_RUN || i == R_CLK || i == R_MATRIX) show = !hosted;      // (the host has ONE CV matrix, with these lines' pots in it)
        if (!show) continue;
        s_rows[n] = (setup_item_t){ lab, ac_setup_items[i].kind };
        s_map[n++] = (uint8_t)i;
    }
    ac_setup.n = n;
    if (ac_setup.pos >= n) ac_setup.pos = n - 1;
}
static void ac_row_val(int i, char *v, size_t n) { ac_setup_val(s_map[i], v, n); }
static void ac_row_adj(int i, int dir)
{
    const int r = s_map[i];
    ac_adj(r, dir);
    if (r == R_LINE || r == R_ENG || r == R_PSEQ) ac_rows_build();     // another voice: other rows (these three sit above every row that comes or goes)
}
static int ac_row_act(int i) { return ac_setup_action(s_map[i]); }

static setup_menu_t ac_setup = {
    .items = s_rows, .n = R_N,
    .title = "Acid Setup",
    .aff_label = "Machine", .aff_target = M_MORE,
    .live_target = M_ACID_LIVE,
    .render = ac_row_val, .adjust = ac_row_adj, .action = ac_row_act,
};

static int acid_setup_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    if (event == EV_ENTERED_MENU) {
        ac.focus_seq++;
        if (ac.host_pat_adj) { ac_setup.title = "Line Setup"; ac_setup.aff_label = "Groove"; ac_setup.aff_target = M_GROOVE_HUB; }   // hosted: named as the hub names it, and back to the hub
        ac_rows_build();
    }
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
        _fg = ac.run ? (color_t){0, 255, 0} : (color_t){140, 145, 160};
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
