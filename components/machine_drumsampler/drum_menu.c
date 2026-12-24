// Drum sampler UI — hub-less, like the deck and the sampler: Live pad grid and
// Setup toggle with a long press, the Machine affordance lives in Setup, and
// the per-pad editor (Pads) is a sub-page of Setup with the sample browser
// under it.
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "menusys.h"
#include "menu_types.h"
#include "menutft.h"
#include "ui_events.h"
#include "tft.h"
#include "tftspi.h"
#include "machine.h"
#include "cvmtx.h"
#include "sample_ram.h"
#include "sample_browser.h"
#include "setup_menu.h"
#include "ui_call.h"
#include "drum_priv.h"

// the sampler's colour scheme, exactly: BLACK screen, and the pads carry the
// dark panel blue (Arlo — the pads were the grey thing, not the background)
static const color_t SCREEN_BG = {0, 0, 0};
static const color_t PAD_IDLE  = {14, 14, 20};   // = sampler3 PANEL_BG
static const color_t PAD_EMPTY = {8, 8, 12};
static const color_t WF_WHITE  = {235, 235, 235}; // no playhead here to compete with
static const color_t ACCENT_F  = {40, 200, 230};  // the filter's sweep strip
static const color_t WF_B      = {120, 180, 235}; // the B layer: hue IS its identity
// hit flash cycles red -> green -> blue per trigger
static const color_t PAD_LIT[3] = {{40, 210, 95}, {40, 210, 95}, {40, 210, 95}};   // a hit is GREEN, always (12-23: red is for recording only; it cycled red / green / blue)
static uint8_t s_flash_col[DR_PADS];

// the selected pad lives in dr.sel_pad: the Live encoder picks it, CV6/CV7
// perform it (the engine reads it), and the Pads editor + browser act on it
static char s_kit_saved[12];            // the id Save Kit just wrote (its Setup row shows it)
static bool s_kit_from_live;            // the kit list was opened from the title: it returns to Live
static int s_load_ret = M_DRUM_PADS;   // page the sample browser returns to
static int s_layer = 0;                // Pads page + browser: which layer they edit


// ---- Live page: pad grid ----------------------------------------------------
static bool s_lit[DR_PADS][DR_LAYERS];
// a layer's trigger by name: -- / CV1..8 / TR1 / TR2
static void trig_name(int s, char *v, size_t n){
    if (s == DR_SRC_NONE) snprintf(v, n, "--");
    else if (s >= DR_SRC_TR1) snprintf(v, n, "TR%d", s - DR_SRC_TR1 + 1);
    else snprintf(v, n, "CV%d", (s & 7) + 1);
}
static bool s_sel_title;               // the encoder is on the KIT TITLE (press: the kit list), not on a pad or the box
#define DR_BAR_H 34                    // the top bar: machine name small over the kit name, the filter box in its middle

static void pad_cell_rect(int i, int *x, int *y, int *w, int *h){
    int cols = 2, rows = 2;               // 2x2, always
    int fh = TFT_getfontheight();
    int gx = 6, gy = DR_BAR_H; (void)fh;     // (fh + 14 until 12-23: the bar grew a second row for the kit name)
    int gw = _width - 12, gh = _height - gy - 2;       // (to the screen's end since 12-23: no hint line under the pads)
    *w = gw / cols - 4;
    *h = gh / rows - 4;
    *x = gx + (i % cols) * (gw / cols) + 2;
    *y = gy + (i / cols) * (gh / rows) + 2;
}

// Cell layout. The hit dots CLUSTER at the screen centre (Arlo) — each sits in
// the corner of its cell facing the middle of the grid, which is what makes the
// four of them read as one rhythmic group. The numeral takes the corner
// diagonally opposite, and the trigger source the free corner beside it. Text
// stays SMALL: the big font crowded the cell whichever way it was arranged, and
// the space it was eating is better spent on the waveform.
static void pad_corners(int i, int x, int y, int w, int h,
                        int *dot_cx, int *dot_cy, int *num_left, int *num_top)
{
    int cols = 2;
    int col = i % cols, row = i / cols;
    int r = 9;
    bool dot_right = (col < cols / 2);      // dot hugs the screen centre...
    bool dot_bottom = (row == 0);
    *dot_cx = dot_right ? x + w - r - 5 : x + r + 5;
    *dot_cy = dot_bottom ? y + h - r - 5 : y + r + 5;
    *num_left = dot_right;                  // ...so the numeral takes the far corner
    *num_top  = dot_bottom;
}

// A LAYERED pad is two self-contained half-cells stacked in one window: each half
// carries its own hit dot, sample name, trigger label and waveform (Arlo). A plain
// pad keeps the original anatomy — one dot, one caption, one big waveform.
// A is ALWAYS the upper half. (The bottom row was briefly mirrored — but then the
// encoder's circular path stops being circular: going down the right column you
// meet BR's lower half first, which would be its A, and the ring below reads
// 4B-before-4A. Arlo's ring is the constraint; the layout follows it.)
static bool layer_is_top(int i, int l){
    (void)i;
    return l == 0;
}

static bool half_lit(int i, int l){
    dr_pad_t *p = &dr.pad[i];
    return p->playing && p->cur == (uint8_t)l;
}

// the band a half owns (or the whole cell, for a plain pad)
static void half_rect(int i, int l, int *hx, int *hy, int *hw, int *hh){
    int x, y, w, h;
    pad_cell_rect(i, &x, &y, &w, &h);
    if (!dr.pad[i].layered){ *hx = x; *hy = y; *hw = w; *hh = h; return; }
    int mid = y + h / 2;
    bool top = layer_is_top(i, l);
    *hx = x; *hw = w;
    *hy = top ? y : mid;
    *hh = top ? mid - y : y + h - mid;
}

static void half_dot_pos(int i, int l, int *cx, int *cy, int *r, bool *num_left){
    int hx, hy, hw, hh;
    half_rect(i, l, &hx, &hy, &hw, &hh);
    int cols = 2;
    int col = i % cols, row = i / cols;
    bool dot_right = (col < cols / 2);        // dots still hug the screen centre
    *r = dr.pad[i].layered ? 5 : 9;
    *num_left = dot_right;
    *cx = dot_right ? hx + hw - *r - 5 : hx + *r + 5;
    if (dr.pad[i].layered){
        // the dot rides its half's detail row, which is the cell's OUTER edge
        *cy = layer_is_top(i, l) ? hy + *r + 4 : hy + hh - *r - 4;
    } else {
        *cy = (row == 0) ? hy + hh - *r - 5 : hy + *r + 5;
    }
}

static void pad_dot_layer(int i, int l, bool on){
    dr_pad_t *p = &dr.pad[i];
    int cx, cy, r;
    bool nl;
    half_dot_pos(i, l, &cx, &cy, &r, &nl);
    color_t idle = p->ly[l].len ? PAD_IDLE : PAD_EMPTY;
    TFT_fillCircle(cx, cy, r, on ? PAD_LIT[s_flash_col[i] % 3] : idle);
    s_lit[i][l] = on;
}

// PLAYED PART (12-23, Arlo: "more realtime-ish feedback ... now that we're drawing faster"): while a pad sounds,
// the part of its waveform the cursor has passed is green, and goes back to its own colour when the hit is over.
// Each drawn waveform leaves its geometry here so a tick can repaint just the columns that changed.
typedef struct { int16_t bx, a, b, bw, prog; uint8_t kind; } wgeo_t;     // kind 0 none, 1 centred (a = top, b = height), 2 up / 3 down (a = baseline, b = reach)
static wgeo_t s_wg[DR_PADS][DR_LAYERS];
static const color_t WF_PLAYED = {40, 210, 95};
static void wave_cols(int i, int l, int c0, int c1, bool played){
    const wgeo_t *g = &s_wg[i][l];
    dr_layer_t *L = &dr.pad[i].ly[l];
    if (!g->kind || !L->wf_valid) return;
    color_t c = played ? WF_PLAYED : (l == 0) ? WF_WHITE : WF_B;   // hue is the layer's identity
    for (int cc = c0 & ~1; cc < c1 && cc < g->bw - 1; cc += 2){
        float a = sqrtf((float)L->wf[(cc * DR_WF_W) / g->bw] / 255.0f);
        int ch = (int)(a * (float)g->b);
        if (ch < 2) ch = 2;
        TFT_fillRect(g->bx + cc, g->kind == 1 ? g->a + (g->b - ch) / 2 : g->kind == 2 ? g->a - ch : g->a, 2, ch, c);
    }
}
static void wave_progress_tick(void){
    for (int i = 0; i < DR_PADS; i++){
        dr_pad_t *p = &dr.pad[i];
        for (int l = 0; l < DR_LAYERS; l++){
            wgeo_t *g = &s_wg[i][l];
            if (!g->kind) continue;
            const uint32_t len = p->ly[l].len, pos = p->pos;
            int prog = (p->playing && p->cur == (uint8_t)l && len) ? (int)((uint64_t)(pos < len ? pos : len) * (uint32_t)g->bw / len) : 0;
            if (prog > g->prog) wave_cols(i, l, g->prog, prog, true);
            else if (prog < g->prog){ wave_cols(i, l, 0, g->prog, false); wave_cols(i, l, 0, prog, true); }
            g->prog = (int16_t)prog;
        }
    }
}

// the peak thumbnail (built in RAM at load), white.
static void half_waveform(int i, int l, int bx, int by, int bw, int bh){
    dr_layer_t *L = &dr.pad[i].ly[l];
    if (!L->wf_valid || !L->len || bh < 4) return;
    s_wg[i][l] = (wgeo_t){ .bx = (int16_t)bx, .a = (int16_t)by, .b = (int16_t)bh, .bw = (int16_t)bw, .kind = 1 };
    wave_cols(i, l, 0, bw, false);
}

// the HALF-WAVE: rectified, growing from a baseline. In a layered cell the two
// layers share the cell's midline as their baseline and grow away from each other
// (A up, B down), which is what gives the split window its definition — the detail
// rows sit outside them, above and below.
static void half_wave_from(int i, int l, int bx, int base, int bw, int reach, bool up){
    dr_layer_t *L = &dr.pad[i].ly[l];
    if (!L->wf_valid || !L->len || reach < 3) return;
    s_wg[i][l] = (wgeo_t){ .bx = (int16_t)bx, .a = (int16_t)base, .b = (int16_t)reach, .bw = (int16_t)bw, .kind = (uint8_t)(up ? 2 : 3) };
    wave_cols(i, l, 0, bw, false);
}

// one half of a layered cell: caption row (name centred, trigger label in the outer
// corner, dot in the inner corner) and the waveform under it
static void draw_half(int i, int l, bool sel_half){
    dr_pad_t *p = &dr.pad[i];
    dr_layer_t *L = &p->ly[l];
    int hx, hy, hw, hh;
    half_rect(i, l, &hx, &hy, &hw, &hh);
    int cx, cy, r;
    bool num_left;
    half_dot_pos(i, l, &cx, &cy, &r, &num_left);

    _bg = L->len ? PAD_IDLE : PAD_EMPTY;
    TFT_fillRect(hx + 1, hy + 1, hw - 2, hh - 2, _bg);

    char nm[10], tag[28];
    snprintf(nm, sizeof(nm), "%.8s", L->sample[0] ? L->sample : "-");
    // pad + layer + its trigger, in one compact tag: "1A CV1"
    if (dr.cv_select)
        snprintf(tag, sizeof(tag), "%d%c %s", i + 1, 'A' + l, l ? "TR2" : "TR1");
    else { char tn[8]; trig_name(L->trig_src, tn, sizeof(tn)); snprintf(tag, sizeof(tag), "%d%c %s", i + 1, 'A' + l, tn); }

    Font f = cfont;
    TFT_setFont(DEF_SMALL_FONT, NULL);
    int fh = TFT_getfontheight();
    int ty = layer_is_top(i, l) ? hy + 3 : hy + hh - fh - 3;   // details on the outer edge
    _fg = sel_half ? TFT_WHITE : ((l == 0) ? (color_t){110, 130, 170} : WF_B);
    TFT_print(tag, num_left ? hx + 5 : hx + hw - TFT_getStringWidth(tag) - 5, ty);
    _fg = L->len ? TFT_WHITE : (color_t){110, 110, 110};
    // the name is centred in what the tag and the dot leave — not in the half, or a
    // long name would run under both
    TFT_print(nm, hx + hw / 2 - TFT_getStringWidth(nm) / 2, ty);
    cfont = f;
    TFT_setFont(DEFAULT_FONT, NULL);

    pad_dot_layer(i, l, half_lit(i, l));
    (void)fh;
}

static void draw_pad_cell(int i, bool lit){
    int x, y, w, h, cx, cy, num_left, num_top;
    pad_cell_rect(i, &x, &y, &w, &h);
    pad_corners(i, x, y, w, h, &cx, &cy, &num_left, &num_top);
    dr_pad_t *p = &dr.pad[i];
    s_wg[i][0].kind = s_wg[i][1].kind = 0;       // (the waveforms drawn below say where they are)
    // sel_pad KEEPS pointing at its pad while the encoder is on the filter box (so
    // the knobs know where to return) — so "selected" is sel_pad AND not-the-box,
    // or the pad stays outlined and two things look selected at once
    bool sel = (i == dr.sel_pad) && !dr.sel_filter && !s_sel_title;
    // wet pads wear an accent-tinted border while an FX slot is actually
    // live — the at-a-glance "which pads are in the chain" marker
    bool wet = p->fx_on && (dr.fx_slot[0] != FXK_OFF || dr.fx_slot[1] != FXK_OFF);
    color_t border = p->enabled ? (wet ? (color_t){40, 140, 160}
                                       : (color_t){90, 90, 110})
                                : (color_t){50, 50, 60};

    if (p->layered){
        int cmid = y + h / 2;
        TFT_fillRect(x, y, w, h, PAD_EMPTY);
        draw_half(i, 0, sel && s_layer == 0);
        draw_half(i, 1, sel && s_layer == 1);
        // the two half-waves CONVERGE on the midline: A grows up to meet it, B grows
        // down from it, with each half's details outside them
        {
            int sfh = 0;
            Font ff = cfont;
            TFT_setFont(DEF_SMALL_FONT, NULL);
            sfh = TFT_getfontheight();
            cfont = ff;
            TFT_setFont(DEFAULT_FONT, NULL);
            int rr = 5;
            int top_floor = y + 3 + sfh + 2;            // under the upper detail row
            int t_dotb    = y + 3 + rr * 2 + 2;
            if (t_dotb > top_floor) top_floor = t_dotb;
            int bot_ceil  = y + h - 3 - sfh - 2;        // over the lower detail row
            int b_dott    = y + h - 3 - rr * 2 - 2;
            if (b_dott < bot_ceil) bot_ceil = b_dott;
            int lt = layer_is_top(i, 0) ? 0 : 1;        // the layer in the upper half
            int lb = 1 - lt;
            half_wave_from(i, lt, x + 5, cmid - 2, w - 10, cmid - 2 - top_floor, true);
            half_wave_from(i, lb, x + 5, cmid + 2, w - 10, bot_ceil - (cmid + 2), false);
        }
        // the cell's own border stays GREY even when a half is selected — only the
        // selected HALF goes white, or the unselected half looks selected too (Arlo)
        _fg = border;
        TFT_drawRect(x, y, w, h, _fg);
        // the divide: BLACK and wide enough to be a gap, so the two halves read as
        // two windows rather than one
        TFT_fillRect(x + 1, cmid - 1, w - 2, 3, SCREEN_BG);
        if (sel){
            int sy0 = (s_layer == 1) ? cmid : y;
            int sh  = h / 2;
            _fg = TFT_WHITE;
            TFT_drawRect(x + 1, sy0 + 1, w - 2, sh - 2, _fg);
            TFT_drawRect(x + 2, sy0 + 2, w - 4, sh - 4, _fg);
        }
        return;
    }

    // ---- a plain pad: the original anatomy, untouched ----
    _bg = p->ly[0].len ? PAD_IDLE : PAD_EMPTY;  // static cell; the dot does the flashing
    TFT_fillRect(x, y, w, h, _bg);
    _fg = sel ? TFT_WHITE : border;
    TFT_drawRect(x, y, w, h, _fg);
    if (sel){
        TFT_drawRect(x + 1, y + 1, w - 2, h - 2, _fg);
        TFT_drawRect(x + 2, y + 2, w - 4, h - 4, _fg);
    }

    char nm[10], n[16], src[16];
    snprintf(nm, sizeof(nm), "%.8s", p->ly[0].sample[0] ? p->ly[0].sample : "-");
    snprintf(n, sizeof(n), "%d", i + 1);
    int sa = p->ly[0].trig_src;
    if (dr.cv_select) snprintf(src, sizeof(src), "sel");
    else trig_name(sa, src, sizeof(src));
    Font f = cfont;

    // numeral + name on the edge opposite the dot: numeral in the outer corner,
    // name centred beside it
    TFT_setFont(DEFAULT_FONT, NULL);
    int fh = TFT_getfontheight();
    int ty = num_top ? y + 4 : y + h - fh - 4;
    _fg = p->enabled ? TFT_WHITE : (color_t){90, 90, 90};
    TFT_print(n, num_left ? x + 6 : x + w - TFT_getStringWidth(n) - 6, ty);
    _fg = p->ly[0].len ? TFT_WHITE : (color_t){110, 110, 110};
    TFT_print(nm, x + w / 2 - TFT_getStringWidth(nm) / 2, ty);

    // trigger source, small, in the free corner: the dot's edge, outer side
    TFT_setFont(DEF_SMALL_FONT, NULL);
    int sfh = TFT_getfontheight();
    int sy = num_top ? y + h - sfh - 4 : y + 4;
    _fg = (color_t){110, 130, 170};
    TFT_print(src, num_left ? x + 6 : x + w - TFT_getStringWidth(src) - 6, sy);
    cfont = f;
    TFT_setFont(DEFAULT_FONT, NULL);

    // the waveform gets EVERYTHING left over — every pixel between the two text
    // rows, full cell width. It is the point of the cell; the text is a caption.
    {
        int r = 9;
        int dot_top = cy - r, dot_bot = cy + r;
        int top, bot;
        if (num_top){                                   // caption on top, dot below
            top = ty + fh + 3;
            bot = (sy < dot_top ? sy : dot_top) - 3;
        } else {                                        // dot on top, caption below
            int under = sy + sfh > dot_bot ? sy + sfh : dot_bot;
            top = under + 3;
            bot = ty - 3;
        }
        half_waveform(i, 0, x + 5, top, w - 10, bot - top);
    }
    pad_dot_layer(i, 0, lit);
}

// ---- the master filter box (menu bar, top right) -----------------------------
// It is the fifth thing the encoder can land on. Same selection language as a
// pad (bold triple-stroke outline), same loaded/empty language for on/off (the
// pad blue when live, black when bypassed).
#define FBOX_W 84

static int s_fbox_mode = -1, s_fbox_cell = -1, s_fbox_on = -1, s_fbox_sel = -1;

static void filter_label(char *s, size_t n){
    // a selector CV can still be pointed at the filter's own channel, which
    // blocks the knob. Say so — a dead knob reads as broken hardware.
    int fsc = cvmtx_src(&dr.mtx, DRM_FILT);
    bool blocked = dr.cv_select && fsc >= 0 &&
                   (dr.sel_src[0] == fsc || dr.sel_src[1] == fsc);
    // the box always SAYS what it is (Arlo). The mode rides along once it is
    // sweeping, and the strip underneath shows how far the sweep has gone — the
    // cutoff in Hz was detail nobody was reading mid-performance.
    if (blocked)          { snprintf(s, n, "Filter sel"); return; }
    if (!dr.flt_on)       { snprintf(s, n, "Filter");     return; }
    if (dr.flt_mode == 0) { snprintf(s, n, "Filter");     return; }
    snprintf(s, n, "Filter %s", (dr.flt_mode == 1) ? "LP" : "HP");
}

static void draw_filter_box(void){
    if (!dr.flt_box) return;
    bool sel = dr.sel_filter;
    int fh = TFT_getfontheight();
    int bh = fh + 8, bw = FBOX_W;
    int bx = _width / 2 - bw / 2, by = (DR_BAR_H - bh) / 2;   // dead centre of the menu bar: it sits
                                            // between pads 1 and 2 in the ring too
    _bg = dr.flt_on ? PAD_IDLE : SCREEN_BG;   // filled = engaged (a pad's grammar)
    TFT_fillRect(bx, by, bw, bh, _bg);
    _fg = sel ? TFT_WHITE : (dr.flt_on ? (color_t){90, 90, 110} : (color_t){60, 60, 70});
    TFT_drawRect(bx, by, bw, bh, _fg);
    if (sel){                                  // the pad's bold selection outline
        TFT_drawRect(bx + 1, by + 1, bw - 2, bh - 2, _fg);
        TFT_drawRect(bx + 2, by + 2, bw - 4, bh - 4, _fg);
    }
    char lab[16];
    filter_label(lab, sizeof(lab));
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _fg = dr.flt_on ? TFT_WHITE : (color_t){120, 120, 140};
    TFT_print(lab, bx + bw / 2 - TFT_getStringWidth(lab) / 2, by + 4);
    TFT_setFont(DEFAULT_FONT, NULL);
    // sweep strip: a centre tick with the depth filled out toward LP or HP
    int sy = by + bh - 3, sx = bx + 4, sw = bw - 8;
    TFT_fillRect(sx, sy, sw, 2, SCREEN_BG);
    TFT_fillRect(sx + sw / 2, sy, 1, 2, (color_t){80, 80, 100});
    if (dr.flt_on && dr.flt_mode){
        int d = (dr.flt_cv - 2048) * (sw / 2) / 2048;
        if (d < 0) TFT_fillRect(sx + sw / 2 + d, sy, -d, 2, ACCENT_F);
        else       TFT_fillRect(sx + sw / 2, sy, d, 2, ACCENT_F);
    }
    _bg = SCREEN_BG;
    s_fbox_mode = dr.flt_mode;
    s_fbox_cell = dr.flt_cv >> 5;       // repaint only on a VISIBLE move
    s_fbox_on   = dr.flt_on ? 1 : 0;
    s_fbox_sel  = sel ? 1 : 0;
}

// repaint the box only when something on it actually changed — it sits on the
// fast timer, and an unconditional redraw strobes
static void filter_box_tick(void){
    if (!dr.flt_box) return;
    if (dr.flt_mode != s_fbox_mode || (dr.flt_cv >> 5) != s_fbox_cell ||
        (dr.flt_on ? 1 : 0) != s_fbox_on || (dr.sel_filter ? 1 : 0) != s_fbox_sel)
        draw_filter_box();
}

// THE TITLE (12-23): machine name small, the KIT big under it, as Synth's patch. It is an encoder stop.
static unsigned s_kit_shown;
static unsigned kit_hash(void){ unsigned h = 5381; for (const char *c = dr.kit; *c; c++) h = h * 33u + (uint8_t)*c; return h; }
static void draw_title(void){
    const int w = _width / 2 - FBOX_W / 2 - 2;          // up to the filter box
    _bg = SCREEN_BG; TFT_fillRect(0, 0, w, DR_BAR_H, SCREEN_BG);
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _fg = (color_t){150, 155, 172}; TFT_print("Drums", 6, 4);
    TFT_setFont(DEJAVU18_FONT, NULL);
    _fg = s_sel_title ? (color_t){160, 240, 255} : dr.kit[0] ? TFT_WHITE : (color_t){120, 124, 138};
    TFT_print(dr.kit[0] ? dr.kit : "unsaved", 6, 14);
    TFT_setFont(DEFAULT_FONT, NULL);
    if (s_sel_title){                                   // selected: the bold outline the pads and the box wear
        TFT_drawRect(1, 0, w - 3, DR_BAR_H - 1, TFT_WHITE);
        TFT_drawRect(2, 1, w - 5, DR_BAR_H - 3, TFT_WHITE);
    }
    s_kit_shown = kit_hash();
}

static void live_full_redraw(void){
    TFT_resetclipwin();
    TFT_fillScreen(SCREEN_BG);
    draw_title();
    for (int i = 0; i < DR_PADS; i++) draw_pad_cell(i, dr.pad[i].playing);
    s_fbox_mode = -1;                      // force the box to paint
    draw_filter_box();
    _bg = SCREEN_BG;       // (no hint line since 12-23, Arlo: its rows went to the pads)
}

// turn = pick the pad (or the filter box) the outline and CV6/CV7 follow; only
// what changed is repainted — a full grid repaint per detent strobes
// The encoder walks every LOADABLE slot: a plain pad is one, a LAYERED pad is two
// (its A half and its B half), then the filter box. Layering is per pad, so the
// slot count is a sum, not a multiplication.
//
// The walk goes ROUND the grid, not along the array (Arlo). Pad index order is
// 1,2,3,4 = top-left, top-right, bottom-left, bottom-right — turning the encoder
// through that jumps the cursor diagonally across the screen on every second
// detent. Visiting them clockwise instead (TL, TR, BR, BL) makes the knob feel
// like it is tracing the grid, and within a pad the halves run top-then-bottom,
// which is the same direction the eye is already travelling.
// The circle Arlo wants, traced on the grid (pads 1..4 = TL, TR, BL, BR):
//
//   1A  ->  FILT  ->  2A          across the top, through the box in the middle
//                     2B          down the right column...
//                     4A  4B      ...through pad 4
//   1B  <-  3A  <-    3B          back along the bottom and up the left column
//
// So a half is only ever adjacent to the half it physically touches. The table is
// (pad, layer) pairs; -1 is the filter box; B entries are skipped for a pad that
// isn't layered.
static const int8_t RING[][2] = {
    {0, 0}, {-1, 0}, {1, 0}, {1, 1}, {3, 0}, {3, 1}, {2, 1}, {2, 0}, {0, 1},
};
#define RING_N ((int)(sizeof(RING) / sizeof(RING[0])))

// The ring is an explicit table, because the filter box lives INSIDE it: the box is
// drawn in the middle of the menu bar, between pads 1 and 2, and the encoder passes
// through it there rather than tacking it on after the last pad (Arlo).
// slot = {pad, layer}; pad == -1 is the filter box.
static int8_t s_slot[DR_PADS * DR_LAYERS + 2][2];      // (+ the filter box, + the title: pad -2, last, so one step back from pad 1)
static int s_nslot;

static void build_ring(void){
    s_nslot = 0;
    for (int k = 0; k < RING_N; k++){
        int pad = RING[k][0], ly = RING[k][1];
        if (pad < 0){                                  // the filter box
            if (!dr.flt_box) continue;
        } else if (ly == 1 && !dr.pad[pad].layered) {
            continue;                                  // no B half on a plain pad
        }
        s_slot[s_nslot][0] = (int8_t)pad;
        s_slot[s_nslot][1] = (int8_t)ly;
        s_nslot++;
    }
    s_slot[s_nslot][0] = -2; s_slot[s_nslot][1] = 0; s_nslot++;      // the title
}

static int live_slot_of(int pad, int layer){
    for (int k = 0; k < s_nslot; k++)
        if (s_slot[k][0] == pad && s_slot[k][1] == layer) return k;
    return 0;
}

static int live_filter_slot(void){
    for (int k = 0; k < s_nslot; k++) if (s_slot[k][0] == -1) return k;
    return -1;
}

static void live_select(int dir){
    build_ring();                              // layering can change between turns
    if (s_nslot == 0) return;
    if (dr.sel_pad >= DR_PADS) dr.sel_pad = 0;
    int prev = s_sel_title ? s_nslot - 1 : dr.sel_filter ? live_filter_slot() : live_slot_of(dr.sel_pad, s_layer);
    if (prev < 0) prev = 0;
    int cur = (prev + dir + s_nslot) % s_nslot;
    if (cur == prev) return;
    int prev_pad = dr.sel_pad;
    bool was_box = dr.sel_filter || s_sel_title;
    const bool title_was = s_sel_title;
    s_sel_title = (s_slot[cur][0] == -2);
    if (s_sel_title){                          // the title: the pad and the box both let go (the knobs stay with the pad)
        dr.sel_filter = false;
        draw_pad_cell(prev_pad, dr.pad[prev_pad].playing);
        draw_filter_box(); draw_title();
        return;
    }
    if (title_was) draw_title();
    if (s_slot[cur][0] < 0){                   // landed on the filter box
        dr.sel_filter = true;   // the filter has its own knobs now — selecting the
                                // box no longer changes what any knob means, so
                                // there is no pickup to arm here
    } else {
        dr.sel_filter = false;
        dr.sel_pad = s_slot[cur][0];
        s_layer    = s_slot[cur][1];
    }
    if (!was_box)       draw_pad_cell(prev_pad, dr.pad[prev_pad].playing);
    if (!dr.sel_filter) draw_pad_cell(dr.sel_pad, dr.pad[dr.sel_pad].playing);
    draw_filter_box();
}

// what a pad cell shows: layering, each layer's sample and whether its
// waveform is ready. A web load (or a preset) changes it behind the page, and
// the Live page is not re-entered for that (menu.c), so the tick compares.
static uint32_t s_pad_sig[DR_PADS];
static uint32_t pad_sig(int i){
    const dr_pad_t *p = &dr.pad[i];
    uint32_t h = 2166136261u ^ (p->layered ? 1u : 0u);
    for (int l = 0; l < DR_LAYERS; l++){
        const dr_layer_t *L = &p->ly[l];
        for (const char *c = L->sample; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
        h = (h ^ (L->wf_valid ? 2u : 0u) ^ (L->len ? 4u : 0u)) * 16777619u;
    }
    return h;
}
static void pad_sig_snap(void){
    for (int i = 0; i < DR_PADS; i++) s_pad_sig[i] = pad_sig(i);
}

static int drum_live_handler(int it_id, int event, void *ev_data){
    switch(event){
        case EV_ENTERED_MENU:
            if (dr.sel_pad >= DR_PADS) dr.sel_pad = 0;
            if (!dr.flt_box) dr.sel_filter = false;
            build_ring();
            live_full_redraw();
            pad_sig_snap();
            break;
        case EV_TIMER_REPEATING_FAST:
        case EV_TIMER_REPEATING_SLOW:
            ui_fast_tick_request(40);               // ~25 frames a second while this page is up (it was 3): dots and played parts keep up with the hits
            {
                bool relayout = false;
                for (int i = 0; i < DR_PADS; i++){
                    uint32_t sg = pad_sig(i);
                    if (sg == s_pad_sig[i]) continue;
                    s_pad_sig[i] = sg;
                    relayout = true;
                }
                if (relayout){                      // a layered flip moves halves: whole page
                    if (!dr.pad[dr.sel_pad].layered) s_layer = 0;
                    build_ring();
                    live_full_redraw();
                    break;
                }
            }
            for (int i = 0; i < DR_PADS; i++){
                dr_pad_t *p = &dr.pad[i];
                int nly = p->layered ? DR_LAYERS : 1;
                if (p->hit){
                    int hl = p->layered ? (p->hit_layer & 1) : 0;
                    p->hit = false;
                    s_flash_col[i]++;               // next hit, next colour
                    pad_dot_layer(i, hl, true);     // dot only — fast enough to groove
                    // a choke means the OTHER half just went dark
                    if (p->layered) pad_dot_layer(i, hl ^ 1, false);
                }
                for (int l = 0; l < nly; l++){
                    bool lit_l = half_lit(i, l);
                    if (lit_l != s_lit[i][l]) pad_dot_layer(i, l, lit_l);
                }
            }
            wave_progress_tick();
            filter_box_tick();
            if (kit_hash() != s_kit_shown) draw_title();        // a kit was saved or loaded behind the page
            break;
        case EV_FWD: live_select(+1); break;
        case EV_BWD: live_select(-1); break;
        case EV_SHORT_PRESS:
            if (s_sel_title){ s_kit_from_live = true; return M_DRUM_KIT; }
            if (dr.sel_filter){                     // the box: click = engage/bypass
                dr.flt_on = !dr.flt_on;
                draw_filter_box();
                break;
            }
            if (!dr.pad[dr.sel_pad].layered) s_layer = 0;   // load into the selected
            s_load_ret = M_DRUM_LIVE;                       // half (A, or B)
            return M_DRUM_LOAD;
        case EV_LONG_PRESS: return M_DRUM_SETUP;   // Live <-> Setup, no hub
        default: break;
    }
    return 0;
}

// ---- shared row style (the sampler's convention) -----------------------------
// A row with a SMALL option set flips in place on a click — no edit mode to
// enter (pad select, ON/OFF, 4-vs-8). Rows whose value is a range keep the
// click-to-edit mode, and while editing the value wears a [ ] bracket, because
// the cyan alone didn't read as a mode.
#define DR_ROW_Y(i) (TFT_getfontheight() + 16 + (i) * (TFT_getfontheight() + 8))

// draws at a SCREEN SLOT (the page scrolls now — the caller maps row -> slot)
static void row_draw(int slot, bool selrow, bool editing, const char *label, const char *raw){
    int fh = TFT_getfontheight();
    int y = DR_ROW_Y(slot);
    _bg = selrow ? (color_t){10, 18, 56} : SCREEN_BG;
    _fg = editing ? TFT_CYAN : TFT_WHITE;
    TFT_fillRect(0, y - 2, _width, fh + 6, _bg);
    TFT_print((char*)label, 8, y);
    char val[32];
    if (editing) snprintf(val, sizeof(val), "[ %s ]", raw);
    else snprintf(val, sizeof(val), "%s", raw);
    TFT_print(val, _width - TFT_getStringWidth(val) - 10, y);
    _bg = SCREEN_BG;
}

// ---- Pads page: per-pad editor (sub-page of Setup) ---------------------------
// Rows are ID-keyed and the visible list is rebuilt per entry (Layer only exists
// when B layers are on). The old index-keyed toggle macro would have silently
// mis-assigned click behaviour the moment a row was inserted.
enum { PR_PAD = 0, PR_LAYERED, PR_LAYER, PR_SAMPLE, PR_TRIG, PR_LEVEL, PR_PAN,
       PR_SEND, PR_FX, PR_PITCH, PR_PITCHCV, PR_PITCHMODE, PR_DECAY, PR_CW,
       PR_RETRIG, PR_ENABLED, PR_COUNT };

static const char *pads_labels[PR_COUNT] = {"Pad", "B Layer", "Layer", "Sample",
                                            "Trig In", "Level", "Pan", "Rev Send",
                                            "FX", "Pitch", "Pitch CV",
                                            "Pitch Mode", "Decay", "Knob6 CW",
                                            "Retrig", "Enabled"};
// small option sets flip on a click; ranges keep click-to-edit
#define PADS_IS_TOGGLE(id) ((id) == PR_PAD || (id) == PR_LAYERED || \
                            (id) == PR_LAYER || (id) == PR_CW || \
                            (id) == PR_FX || (id) == PR_PITCHMODE || \
                            (id) == PR_ENABLED)

static int s_prows[PR_COUNT], s_pnrows;
static int s_ptop = 0;                 // first visible row (the page SCROLLS now)

static int pads_vis(void){
    int fh = TFT_getfontheight();
    return (_height - (fh + 16) - 4) / (fh + 8);
}

static void pads_build_rows(void){
    bool layered = dr.pad[dr.sel_pad].layered;   // layering is per PAD now
    s_pnrows = 0;
    for (int id = 0; id < PR_COUNT; id++){
        if (id == PR_LAYER && !layered) continue;   // nothing to switch between
        if (id == PR_PITCHMODE && dr.pad[dr.sel_pad].pitch_src < 0)
            continue;                               // no source -> no mode to pick
        s_prows[s_pnrows++] = id;
    }
    if (!layered) s_layer = 0;
}

static void pads_value_str(int id, char *v, size_t n){
    dr_pad_t *p = &dr.pad[dr.sel_pad];
    dr_layer_t *L = &p->ly[s_layer];       // Sample + Trig In address the LAYER;
    switch(id){                            // everything else is the pad
        case PR_PAD:   snprintf(v, n, "%d / %d", dr.sel_pad + 1, DR_PADS); break;
        case PR_LAYERED: snprintf(v, n, "%s", p->layered ? "A+B choke" : "OFF"); break;
        case PR_LAYER: snprintf(v, n, "%s", s_layer ? "B" : "A"); break;
        case PR_SAMPLE: snprintf(v, n, "%s", L->sample[0] ? L->sample : "(none)"); break;
        case PR_TRIG:
            if (L->trig_src == DR_SRC_NONE) snprintf(v, n, "none");
            else trig_name(L->trig_src, v, n);
            break;
        // level reads as % of unity: 100 % is the sample as recorded, past that
        // the pad is driven ("drv" = into the soft clipper)
        case PR_LEVEL: {
            int pct = (int)p->level * 100 / DR_LEVEL_UNITY;
            if (p->level > DR_LEVEL_UNITY) snprintf(v, n, "%d%% drv", pct);
            else snprintf(v, n, "%d%%", pct);
            break;
        }
        case PR_SEND:
            if (dr.rv.mode == RV_OFF) snprintf(v, n, "%d%% (rev off)",
                                               (int)p->rv_send * 100 / 255);
            else snprintf(v, n, "%d%%", (int)p->rv_send * 100 / 255);
            break;
        // per-pad FX1/FX2 routing. Routed with the slots empty is legal (and
        // silent) — say so, or the row reads as a broken effect. Plain
        // on/off wording (Arlo: "wet (FX off)" read as a contradiction).
        case PR_FX:
            if (!p->fx_on) snprintf(v, n, "off");
            else if (dr.fx_slot[0] == FXK_OFF && dr.fx_slot[1] == FXK_OFF)
                snprintf(v, n, "on (no FX)");
            else snprintf(v, n, "on");
            break;
        case PR_PITCH:
            if (p->pitch_semi == 0) snprintf(v, n, "native");
            else snprintf(v, n, "%+d st", p->pitch_semi);
            break;
        case PR_PITCHCV:
            if (p->pitch_src == DR_SRC_NONE) snprintf(v, n, "none");
            else snprintf(v, n, "CV%d", (p->pitch_src & 7) + 1);
            break;
        case PR_PITCHMODE:
            snprintf(v, n, "%s", p->pitch_mode == DR_PCV_VOCT ? "V/oct" : "+/-");
            break;
        case PR_PAN:
            if (p->pan == 128) snprintf(v, n, "C");
            else if (p->pan < 128) snprintf(v, n, "L%d", (128 - p->pan) * 100 / 128);
            else snprintf(v, n, "R%d", (p->pan - 128) * 100 / 127);
            break;
        // knob7 CCW writes decay; CW writes whichever target PR_CW selects, so each
        // row shows the value that is actually live
        case PR_DECAY:
            if (p->decay_ms == 0) snprintf(v, n, "FULL");
            else snprintf(v, n, "%dms", p->decay_ms);
            break;
        case PR_CW:
            if (p->cw_mode == DR_CW_NONE)
                snprintf(v, n, "none");
            else if (p->cw_mode == DR_CW_START)
                snprintf(v, n, "start %d%%", (int)p->start_off * 100 / 255);
            else if (p->cw_mode == DR_CW_ATTACK)
                snprintf(v, n, "attack %dms", p->attack_ms);
            else if (p->cw_mode == DR_CW_PITCH) {
                if (p->pitch_semi) snprintf(v, n, "pitch %+d", p->pitch_semi);
                else               snprintf(v, n, "pitch");
            }
            else if (p->loop_ms)                       // named to match the Retrig row
                snprintf(v, n, "retrig %dms", p->loop_ms);
            else
                snprintf(v, n, "retrig");
            break;
        case PR_RETRIG:
            if (p->loop_reps == DR_REPS_INF) snprintf(v, n, "INF");
            else if (p->loop_reps) snprintf(v, n, "%d", p->loop_reps);
            else snprintf(v, n, "sample");     // run the loop out over the sample
            break;
        case PR_ENABLED: snprintf(v, n, "%s", p->enabled ? "ON" : "OFF"); break;
        default: v[0] = 0;
    }
}

static void pads_row_redraw(int idx, int pos, int sel){
    int slot = idx - s_ptop;
    if (slot < 0 || slot >= pads_vis()) return;   // scrolled out of the window
    char raw[24];
    int id = s_prows[idx];
    pads_value_str(id, raw, sizeof(raw));
    row_draw(slot, idx == pos, idx == pos && sel, pads_labels[id], raw);
}

// full page: clamp the scroll window around the cursor, draw what fits (the
// hint line is gone — Arlo: it wasn't earning its row)
static void pads_redraw(int pos, int sel){
    int vis = pads_vis();
    if (pos < s_ptop) s_ptop = pos;
    if (pos >= s_ptop + vis) s_ptop = pos - vis + 1;
    if (s_ptop > s_pnrows - vis) s_ptop = s_pnrows - vis;
    if (s_ptop < 0) s_ptop = 0;
    TFT_resetclipwin();
    _bg = SCREEN_BG; TFT_fillScreen(SCREEN_BG);
    _fg = TFT_WHITE;
    TFT_print("Drum Pads", 6, 4);
    // scroll arrows in the title row when there's more above/below
    _fg = (color_t){110, 110, 130};
    if (s_ptop > 0) TFT_print("^", _width - 16, 4);
    if (s_ptop + vis < s_pnrows)
        TFT_print("v", _width - 16 - (s_ptop > 0 ? 12 : 0), 4);
    _fg = TFT_WHITE;
    for (int i = s_ptop; i < s_pnrows && i < s_ptop + vis; i++)
        pads_row_redraw(i, pos, sel);
    _bg = SCREEN_BG;
}

// selector/trigger cycle: none -> CV1..CV8 -> none
// a layer's trigger: none, CV1..8, TR1, TR2
static int trig_cycle(int src, int dir){
    src += dir;
    if (src > DR_SRC_TR2) src = DR_SRC_NONE;
    if (src < DR_SRC_NONE) src = DR_SRC_TR2;
    return src;
}
static int src_cycle(int src, int dir){
    src += dir;
    if (src > 7) src = DR_SRC_NONE;
    if (src < DR_SRC_NONE) src = 7;
    return src;
}

static void pads_adj(int id, int dir){
    dr_pad_t *p = &dr.pad[dr.sel_pad];
    dr_layer_t *L = &p->ly[s_layer];
    switch(id){
        case PR_PAD:
            dr.sel_pad = (dr.sel_pad + (dir > 0 ? 1 : DR_PADS - 1)) % DR_PADS;
            break;
        case PR_LAYERED:
            p->layered = !p->layered;
            if (!p->layered) s_layer = 0;   // the B half no longer exists to edit
            break;
        case PR_LAYER: s_layer = s_layer ? 0 : 1; break;
        case PR_TRIG:  L->trig_src = trig_cycle(L->trig_src, dir); break;
        case PR_LEVEL: {
            int lv = (int)p->level + dir * 16;
            if (lv < 0) lv = 0;
            if (lv > DR_LEVEL_MAX) lv = DR_LEVEL_MAX;   // past unity = drive
            p->level = (uint16_t)lv;
            break;
        }
        case PR_SEND: {
            int sd = (int)p->rv_send + dir * 16;   // ~6% steps
            if (sd < 0) sd = 0;
            if (sd > 255) sd = 255;
            p->rv_send = (uint8_t)sd;
            break;
        }
        case PR_PAN: {
            int pn = (int)p->pan + dir * 16;
            if (pn < 0) pn = 0;
            if (pn > 255) pn = 255;
            p->pan = (uint8_t)pn;
            break;
        }
        case PR_DECAY: {
            int dm = (int)p->decay_ms + dir * 50;
            if (dm < 0) dm = 0;
            if (dm > 5000) dm = 5000;
            p->decay_ms = (uint16_t)dm;
            break;
        }
        // switching the CW target retires the others — leaving a stale attack (or
        // skipped head, or retrig) applied to a pad whose knob no longer drives it
        // would be a setting nothing on screen explains
        case PR_CW:
            p->cw_mode = (uint8_t)((p->cw_mode + 1) % DR_CW_MODES);
            p->attack_ms = 0;
            p->start_off = 0;
            p->loop_ms = 0;
            break;
        // the retrig ladder: run the loop out over the sample, a fixed count, or
        // INF — hold the stutter until the pad is hit again
        case PR_RETRIG: {
            static const uint8_t reps[] = {0, 2, 3, 4, 6, 8, 12, 16, DR_REPS_INF};
            const int nr = sizeof(reps) / sizeof(reps[0]);
            int k = 0;
            for (int q = 0; q < nr; q++) if (reps[q] == p->loop_reps) { k = q; break; }
            k += dir;
            if (k < 0) k = nr - 1;
            if (k >= nr) k = 0;
            p->loop_reps = reps[k];
            break;
        }
        case PR_FX: p->fx_on = !p->fx_on; break;
        case PR_PITCH: {
            int ps = (int)p->pitch_semi + dir;
            if (ps < -12) ps = -12;
            if (ps > 12) ps = 12;
            p->pitch_semi = (int8_t)ps;
            break;
        }
        case PR_PITCHCV:
            p->pitch_src = src_cycle(p->pitch_src, dir);
            break;
        case PR_PITCHMODE:
            p->pitch_mode = (p->pitch_mode == DR_PCV_VOCT) ? DR_PCV_BI : DR_PCV_VOCT;
            break;
        case PR_ENABLED: p->enabled = !p->enabled; break;
    }
}

static int drum_pads_handler(int it_id, int event, void *ev_data){
    static int pos = 0, sel = 0;
    switch(event){
        case EV_ENTERED_MENU:
            sel = 0;
            if (dr.sel_pad >= DR_PADS) dr.sel_pad = 0;
            pads_build_rows();
            if (pos >= s_pnrows) pos = 0;
            pads_redraw(pos, sel);
            break;
        case EV_FWD:
        case EV_BWD: {
            int dir = (event == EV_FWD) ? +1 : -1;
            if(sel){
                int id = s_prows[pos];
                pads_adj(id, dir);
                if (id == PR_PITCHCV){               // none<->assigned adds/removes
                    pads_build_rows();               // the Pitch Mode row
                    pads_redraw(pos, sel);
                } else
                    pads_row_redraw(pos, pos, sel);  // value edit: one row only
            } else {
                pos = (pos + dir + s_pnrows) % s_pnrows;
                pads_redraw(pos, sel);
            }
            break;
        }
        case EV_SHORT_PRESS: {
            int id = s_prows[pos];
            if(id == PR_SAMPLE){ s_load_ret = M_DRUM_PADS; return M_DRUM_LOAD; }
            if(PADS_IS_TOGGLE(id)){
                pads_adj(id, +1);                    // small option set: flip in place
                // pad / layer / layering all change what the whole page shows —
                // and B Layer adds or removes a row, so the list must be rebuilt
                if (id == PR_PAD || id == PR_LAYER || id == PR_LAYERED){
                    pads_build_rows();
                    if (pos >= s_pnrows) pos = s_pnrows - 1;
                    pads_redraw(pos, sel);
                } else pads_row_redraw(pos, pos, 0);
            } else {
                sel = !sel; pads_row_redraw(pos, pos, sel);
            }
            break;
        }
        case EV_LONG_PRESS: return M_DRUM_SETUP;   // Pads is a sub-page of Setup
        default: break;
    }
    return 0;
}

// ---- Load browser: the shared two-level widget (folders -> big-name list) --
static int drum_load_handler(int it_id, int event, void *ev_data){
    if (event == EV_ENTERED_MENU){
        char t[32];
        if (dr.pad[dr.sel_pad].layered)
            snprintf(t, sizeof(t), "Pad %d%c", dr.sel_pad + 1, s_layer ? 'B' : 'A');
        else
            snprintf(t, sizeof(t), "Pad %d", dr.sel_pad + 1);
        // Drums opens into its home folder (usr/DRUMS) — kits live there
        sample_browser_enter_dir(true, t, dr.pad[dr.sel_pad].ly[s_layer].sample, SAMPLE_DIR_DRUMS);
        return 0;
    }
    int r = sample_browser_event(event);
    if (r == 1){
        // re-loading the sample the layer already holds costs an SD read and
        // rebuilds the thumbnail for nothing (Arlo) — confirming is a no-op
        // — but a kept name with nothing loaded (a failed load) is a retry
        const char *sel = sample_browser_selected();
        const dr_layer_t *L = &dr.pad[dr.sel_pad].ly[s_layer];
        if (!L->len || strcmp(sel, L->sample) != 0)
            drum_load_layer(dr.sel_pad, s_layer, (char*)sel);
        return s_load_ret;
    }
    if (r == 2) return s_load_ret;   // cancel without loading
    return 0;
}

// ---- Setup page (shared framework: TOGGLE press-cycles, RANGE [ ] edits, ------
// ACTION opens a sub-page) ------------------------------------------------------
// Row PADEDIT opens the per-pad editor (Arlo: Pads belongs under Setup, not in
// a hub). The two selector-CV rows exist ONLY in CV-select mode — in Direct
// mode the selectors do nothing, so the page doesn't mention them at all and
// the encoder walks straight past. The visible list (and thus the framework's
// items/n) is rebuilt whenever the trigger mode changes; s_rows[] maps a visible
// index back to its R_* id for the render/adjust/action callbacks.
enum { R_PADEDIT = 0, R_SAVEKIT, R_LOADKIT, R_TRIG, R_SENS, R_SEL1, R_SEL2, R_VEL,
       R_KNOB, R_FILTER, R_MATRIX, R_FX1, R_FX2, R_FX3, R_RVTAP, R_COUNT };

// the full kind table: Pad Setup + the three FX slots open pages (ACTION), the
// two selector CVs are wide (none + 8 channels) so they keep click-to-edit
// (RANGE); everything else is a small option set (TOGGLE). The reverb/delay
// param rows moved into the shared rack's per-slot sub-pages (FX3 = reverb:
// mode + Rev Return); only Send Tap stays here — it's Drums' own send-bus
// architecture, not a rack parameter. Per-pad sends live on the Pads page.
static const setup_item_t dr_all_items[R_COUNT] = {
    [R_PADEDIT] = {"Pad Setup",  ST_ACTION},
    [R_SAVEKIT] = {"Save Kit",   ST_ACTION},
    [R_LOADKIT] = {"Load Kit",   ST_ACTION},
    [R_TRIG]    = {"Trigger",    ST_TOGGLE},
    [R_SENS]    = {"Sensi",      ST_TOGGLE},
    [R_SEL1]    = {"Sel CV TR1", ST_RANGE},
    [R_SEL2]    = {"Sel CV TR2", ST_RANGE},
    [R_VEL]     = {"Velocity",   ST_TOGGLE},
    [R_KNOB]    = {"Knob 5/6",   ST_TOGGLE},
    [R_FILTER]  = {"Filter",     ST_TOGGLE},
    [R_MATRIX]  = {"CV Matrix",  ST_ACTION},
    [R_FX1]     = {"FX1",        ST_ACTION},
    [R_FX2]     = {"FX2",        ST_ACTION},
    [R_FX3]     = {"FX3 Reverb", ST_ACTION},
    [R_RVTAP]   = {"Send Tap",   ST_TOGGLE},
};

// visible rows, rebuilt whenever the trigger mode changes; s_rows[k] = the R_* id
// shown at visible index k, and dr_vis_items[] is the framework's items array
static int s_rows[R_COUNT], s_nrows;
static setup_item_t dr_vis_items[R_COUNT];
static setup_menu_t dr_setup;

static void setup_build_rows(void){
    s_nrows = 0;
    for (int id = 0; id < R_COUNT; id++){
        if ((id == R_SEL1 || id == R_SEL2) && !dr.cv_select) continue;
        s_rows[s_nrows] = id;
        dr_vis_items[s_nrows] = dr_all_items[id];
        s_nrows++;
    }
    dr_setup.items = dr_vis_items;
    dr_setup.n = s_nrows;
}

static void sel_src_str(int src, char *v, size_t n){
    if (src < 0) snprintf(v, n, "none");
    else snprintf(v, n, "CV%d", (src & 7) + 1);
}

static void setup_value_str(int id, char *v, size_t n){
    switch(id){
        case R_PADEDIT: v[0] = 0; break;      // a page link: no value to show
        case R_SAVEKIT: snprintf(v, n, "%s", s_kit_saved); break;      // the id it was just saved as
        case R_LOADKIT: snprintf(v, n, "%s >", dr.kit[0] ? dr.kit : ""); break;
        case R_TRIG: snprintf(v, n, "%s", dr.cv_select ? "CV-select" : "Direct"); break;
        case R_SENS: snprintf(v, n, "%s", dr.sens == 0 ? "Low" : (dr.sens == 2 ? "High" : "Med")); break;
        case R_SEL1: sel_src_str(dr.sel_src[0], v, n); break;
        case R_SEL2: sel_src_str(dr.sel_src[1], v, n); break;
        case R_VEL:  snprintf(v, n, "%s", dr.velocity ? "ON" : "OFF"); break;
        case R_KNOB: snprintf(v, n, "%s", dr.cv_mod ? "level/decay" : "OFF"); break;
        case R_FILTER: snprintf(v, n, "%s", dr.flt_box ? "box" : "OFF"); break;
        case R_MATRIX: snprintf(v, n, "..."); break;
        case R_FX1: snprintf(v, n, "%s >", fxrack_slot_name(&dr_rk, 0)); break;
        case R_FX2: snprintf(v, n, "%s >", fxrack_slot_name(&dr_rk, 1)); break;
        case R_FX3: snprintf(v, n, "%s >", fxrack_slot_name(&dr_rk, 2)); break;
        case R_RVTAP: snprintf(v, n, "%s", dr.rv_post ? "post-filter" : "pre-filter"); break;
        default: v[0] = 0;
    }
}

// selector CV cycles through none -> CV1..CV8 -> none: a trig with no selector
// simply doesn't fire (the sampler's src_cycle, same shape)
static int sel_cycle(int src, int dir){
    src += dir;
    if (src > 7) src = -1;
    if (src < -1) src = 7;
    return src;
}

static void setup_adj(int id, int dir){
    switch(id){
        case R_TRIG: dr.cv_select = !dr.cv_select; break;
        case R_SENS: dr.sens = (dr.sens + (dir > 0 ? 1 : 2)) % 3; break;
        case R_SEL1: dr.sel_src[0] = sel_cycle(dr.sel_src[0], dir); break;
        case R_SEL2: dr.sel_src[1] = sel_cycle(dr.sel_src[1], dir); break;
        case R_VEL:  dr.velocity = !dr.velocity; break;
        case R_KNOB: dr.cv_mod = !dr.cv_mod; break;
        case R_FILTER:
            dr.flt_box = !dr.flt_box;
            if (!dr.flt_box) dr.sel_filter = false;   // don't strand the encoder on a
            break;                                    // box that no longer exists
        case R_RVTAP: dr.rv_post = !dr.rv_post; break;   // flip it while playing
    }
}

// framework callbacks — all index the VISIBLE row; s_rows maps it to the R_* id
static void dr_setup_render(int i, char *v, size_t n){ setup_value_str(s_rows[i], v, n); }

static void dr_setup_adj(int i, int dir){
    int id = s_rows[i];
    setup_adj(id, dir);
    // Trigger mode adds/removes the two selector rows: rebuild the visible list
    // so the framework's next draw reflects it (Trigger sits above them, so pos
    // stays valid).
    if (id == R_TRIG) setup_build_rows();
}

// FX rack slot editor state (shared fxrack machinery drives the rows —
// synth_menu's pattern, verbatim)
static int s_cur_slot = 0;       // slot the FX sub-page is editing
static int s_setup_return = -1;  // Setup row to restore on return from the sub-page

static int dr_setup_action(int i){
    int id = s_rows[i];
    if (id == R_PADEDIT) return M_DRUM_PADS;   // per-pad editor
    if (id == R_SAVEKIT){                      // mint + write, stay on Setup (the row shows the id)
        if (drum_kit_save(s_kit_saved, sizeof(s_kit_saved)) != 0) snprintf(s_kit_saved, sizeof(s_kit_saved), "err");
        return 0;
    }
    if (id == R_LOADKIT){ s_setup_return = i; s_kit_from_live = false; return M_DRUM_KIT; }
    if (id == R_MATRIX)  return M_DRUM_MATRIX; // the assignable CV matrix
    if (id == R_FX1){ s_setup_return = i; s_cur_slot = 0; return M_DRUM_FX; }
    if (id == R_FX2){ s_setup_return = i; s_cur_slot = 1; return M_DRUM_FX; }
    if (id == R_FX3){ s_setup_return = i; s_cur_slot = 2; return M_DRUM_FX; }
    return 0;
}

static int drum_matrix_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    return cvmtx_menu_event(&dr.mtx, event, "Drums CV Matrix",
                            M_DRUM_SETUP, M_DRUM_LIVE);
}

static setup_menu_t dr_setup = {
    .title = "Drum Setup",
    .aff_label = "Machine", .aff_target = M_MORE,
    .live_target = M_DRUM_LIVE,
    .render = dr_setup_render, .adjust = dr_setup_adj, .action = dr_setup_action,
    // .items / .n are set by setup_build_rows() on entry (mode-dependent)
};

static int drum_setup_handler(int it_id, int event, void *ev_data){
    (void)it_id; (void)ev_data;
    if (event == EV_ENTERED_MENU){
        setup_build_rows();                     // list depends on cv_select
        if (s_setup_return >= 0){               // return from the FX sub-page
            int p = s_setup_return; s_setup_return = -1;
            if (p >= s_nrows) p = s_nrows - 1;  // (cv_select can't change in there,
            setup_menu_enter_at(&dr_setup, p);  //  but stay bounds-safe anyway)
            return 0;
        }
    }
    return setup_menu_event(&dr_setup, event);
}

// ---- FX slot editor: one slot at a time, rows driven by the shared fxrack ----
static setup_menu_t dr_fx;       // defined below
static setup_item_t s_drfx_items[FXRACK_MAXROWS];
static int8_t s_drfx_param[FXRACK_MAXROWS];
static int s_drfx_n;

static void drfx_rebuild(void){
    s_drfx_n = fxrack_menu_rows(&dr_rk, s_cur_slot, s_drfx_items, s_drfx_param);
    dr_fx.n = s_drfx_n;
    dr_fx.title = s_cur_slot == 0 ? "Drums FX1" : s_cur_slot == 1 ? "Drums FX2" : "Drums FX3";
    if (dr_fx.sel >= s_drfx_n) dr_fx.sel = s_drfx_n - 1;
    if (dr_fx.sel < 0) dr_fx.sel = 0;
}

static void dr_fx_val(int i, char *v, size_t n){
    if (i < 0 || i >= s_drfx_n) { v[0] = 0; return; }
    fxrack_menu_val(&dr_rk, s_cur_slot, s_drfx_param[i], v, n);
}

static void dr_fx_adj(int i, int dir){
    if (i < 0 || i >= s_drfx_n) return;
    int p = s_drfx_param[i];
    fxrack_menu_adj(&dr_rk, s_cur_slot, p, dir);
    if (p < 0) drfx_rebuild();   // effect changed -> param rows changed
}

static setup_menu_t dr_fx = {
    .items = s_drfx_items,
    .n = 0,                       // set by drfx_rebuild()
    .title = "Drums FX",          // overwritten per-slot by drfx_rebuild()
    .aff_label = "Setup", .aff_target = M_DRUM_SETUP,
    .live_target = M_DRUM_SETUP,  // long-press = up one level to Setup
    .render = dr_fx_val, .adjust = dr_fx_adj, .action = NULL,
};

static int drum_fx_handler(int it_id, int event, void *ev_data){
    (void)it_id; (void)ev_data;
    if (event == EV_ENTERED_MENU) drfx_rebuild();   // dynamic row set for s_cur_slot
    return setup_menu_event(&dr_fx, event);
}

// ---- registration ---------------------------------------------------------
// ---- Load Kit: the list of usr/kits/KIT_NNN.jsn, newest first (Synth's patch list, for kits) ----
#define DR_KIT_MAX 64
static char s_kits[DR_KIT_MAX][12];
static int  s_nkit, s_kit_sel;
static void kit_redraw(void){
    TFT_resetclipwin();
    _bg = TFT_BLACK; TFT_fillScreen(TFT_BLACK);
    int fh = TFT_getfontheight();
    _fg = TFT_WHITE; TFT_print("Load Kit", 6, 4);
    if (s_nkit == 0){
        _fg = (color_t){150, 150, 160};
        TFT_print("(no saved kits)", 8, fh + 20);
        TFT_print("Setup > Save Kit makes one", 8, fh + 20 + fh + 6);
    } else {
        int row_h = fh + 5, y0 = fh + 14;
        int vis = (_height - fh - 6 - y0) / row_h; if (vis < 1) vis = 1;
        int top = s_kit_sel >= vis ? s_kit_sel - vis + 1 : 0;
        for (int r = 0; r < vis && top + r < s_nkit; r++){
            int i = top + r, y = y0 + r * row_h;
            _bg = (i == s_kit_sel) ? (color_t){10, 18, 56} : TFT_BLACK;
            _fg = (i == s_kit_sel) ? TFT_CYAN : TFT_WHITE;
            TFT_fillRect(0, y - 2, _width, fh + 4, _bg);
            TFT_print(s_kits[i], 8, y);
        }
    }
    _bg = TFT_BLACK; _fg = (color_t){90, 90, 90};
    TFT_setFont(DEF_SMALL_FONT, NULL);
    TFT_print("turn: pick   press: load   hold: back", 8, _height - TFT_getfontheight() - 1);
    TFT_setFont(DEFAULT_FONT, NULL);
}
static int drum_kit_handler(int it_id, int event, void *ev_data){
    (void)it_id; (void)ev_data;
    const int back = s_kit_from_live ? M_DRUM_LIVE : M_DRUM_SETUP;
    switch (event){
        case EV_ENTERED_MENU:
            s_nkit = drum_kit_list(s_kits, DR_KIT_MAX);
            s_kit_sel = 0;
            for (int i = 0; i < s_nkit; i++) if (strcmp(s_kits[i], dr.kit) == 0) s_kit_sel = i;   // open on the current one
            kit_redraw();
            break;
        case EV_FWD: if (s_nkit){ s_kit_sel = (s_kit_sel + 1) % s_nkit; kit_redraw(); } break;
        case EV_BWD: if (s_nkit){ s_kit_sel = (s_kit_sel + s_nkit - 1) % s_nkit; kit_redraw(); } break;
        case EV_SHORT_PRESS:
            if (s_nkit) drum_kit_load(s_kits[s_kit_sel]);
            return back;
        case EV_LONG_PRESS: return back;
        default: break;
    }
    return 0;
}

static void drum_register_pages(void *menusys){
    menusys_t *_ms = (menusys_t *)menusys;
    menusys_new_item(_ms, M_DRUM_LIVE);  menusys_item_set_default_cb(_ms, M_DRUM_LIVE, drum_live_handler);
    menusys_new_item(_ms, M_DRUM_PADS);  menusys_item_set_default_cb(_ms, M_DRUM_PADS, drum_pads_handler);
    menusys_new_item(_ms, M_DRUM_LOAD);  menusys_item_set_default_cb(_ms, M_DRUM_LOAD, drum_load_handler);
    menusys_new_item(_ms, M_DRUM_MATRIX);
    menusys_item_set_default_cb(_ms, M_DRUM_MATRIX, drum_matrix_handler);
    menusys_new_item(_ms, M_DRUM_SETUP); menusys_item_set_default_cb(_ms, M_DRUM_SETUP, drum_setup_handler);
    menusys_new_item(_ms, M_DRUM_FX);    menusys_item_set_default_cb(_ms, M_DRUM_FX, drum_fx_handler);
    menusys_new_item(_ms, M_DRUM_KIT);   menusys_item_set_default_cb(_ms, M_DRUM_KIT, drum_kit_handler);
}

static int drum_main_event(int event, void *ev_data){
    if (event == EV_ENTERED_MENU || event == EV_TIMER_REPEATING_SLOW){
        int fh = TFT_getfontheight();
        _bg = TFT_BLACK; TFT_fillRect(0, fh + 12, _width, 24, _bg);
        _fg = (color_t){230, 140, 40};
        int loaded = 0;                            // count LAYERS, not pads
        for (int i = 0; i < DR_PADS; i++)
            for (int l = 0; l < (dr.pad[i].layered ? DR_LAYERS : 1); l++)
                if (dr.pad[i].ly[l].len) loaded++;
        char s[64];
        snprintf(s, sizeof(s), "Drums: %d pads (%d loaded) %s",
                 DR_PADS, loaded, dr.cv_select ? "cv-sel" : "direct");
        TFT_print(s, 6, fh + 16);
    }
    return 0;
}

// hub-less: Pads hangs off Setup now, so the (unreachable) main screen only
// lists the two real pages
static const char *const drum_main_items[] = {"Live", "Setup"};
static const int drum_main_targets[] = {M_DRUM_LIVE, M_DRUM_SETUP};

const machine_ui_t drum_menu_ui = {
    .main_items = drum_main_items,
    .main_targets = drum_main_targets,
    .n_main = 2,
    .register_pages = drum_register_pages,
    .main_event = drum_main_event,
    .boot_target = M_DRUM_LIVE,
    .setup = &dr_setup,
    .caps = MC_FX | MC_MATRIX,
};
