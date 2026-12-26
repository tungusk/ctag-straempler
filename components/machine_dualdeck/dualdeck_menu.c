// Dual-deck UI — Live (side-by-side panels + crossfade meter + big tempo),
// Setup (house row grammar), Load browser (dated, newest first) for the
// focused deck. All drawing change-driven (house discipline).
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "menusys.h"
#include "menu_types.h"
#include "menutft.h"
#include "setup_menu.h"
#include "ui_events.h"
#include "tft.h"
#include "tftspi.h"
#include "machine.h"
#include "cvmtx.h"
#include "audio.h"
#include "sample_ram.h"
#include "sample_browser.h"
#include "beatlisten.h"
#include "menu_config.h"
#include "dualdeck_priv.h"
#include "clock_ui.h"
#include "knobstrip.h"
#include "btnline.h"

static const color_t COL_ARM  = {230, 170, 0};
static int s_load_ret;
static int s_load_deck;                 // which deck the browser loads
// one deck is always the stacked drawing; the Layout row is about two
static int lay(void){ return dd.ndecks == 1 ? DD_LAY_V : dd.layout; }
// deck i is the line input (B only): no track, no transport, a level bar where the waveform would be
static bool is_line(int i){ return i == 1 && dd.bsrc == DD_B_LINE; }
static const color_t WF_GREY  = {125, 125, 135};


// ---- Live -------------------------------------------------------------------
// TWO DISTINCT LAYOUTS, picked in Setup (Arlo: "not two geometries — distinct
// layouts"). They are separate renderers on purpose; each is designed for its
// own shape rather than one drawing routine stretched over both.
//
//   V (stacked, default) — TWO SINGLE DECKS, one above the other. Black
//     background, the deck's real transport bar full width (fat state border,
//     grey waveform, white playhead, the box SHRINKING to the loop window),
//     A's text left-justified above its bar, B's right-justified below its own,
//     and the crossfader as a hairline between them — the layout mirrors around
//     the fader, which is where the mix physically happens.
//   H (side by side) — the panel look: two tiles, each with its own framed
//     waveform strip. sampler3 earns this arrangement because its pads and
//     knobs are physically side by side; kept here because taste is taste.
//
// Shared: the tempo readout, the fader, the state->colour mapping. Nothing else.

// Redraw-speed discipline (2026-09-09): a FULL redraw clears the screen once;
// the black per-element clears are skipped then (coloured fills stay).
static bool s_skip_clear = false;
#define CLEAR_RECT(x, y, w, h) do { if (!s_skip_clear) TFT_fillRect((x), (y), (w), (h), TFT_BLACK); } while (0)
static int  s_last_focus = -1;
enum { SEL_DECK = 0, SEL_SYNC, SEL_FEEL, SEL_CUE, SEL_B, SEL_N };   // what the encoder is on (see draw_chips)
static int  s_sel = SEL_DECK;
static bool s_grab = false;          // a grabbed deck: the turn nudges / scrubs it
static int  s_last_barx[2] = {-1, -1};
static int  s_bar_state[2] = {-1, -1};
static int  s_wf_drawn[2] = {-1, -1};
static int  s_loop_key[2] = {-2, -2};
static char s_last_hdr[2][96];
static int  s_last_dbpm = -1;
static int  s_last_xfx = -1;
static int  s_last_layout = -1;
static int  s_line_w = -1;              // the line input's level bar, as drawn
static int  s_last_fx = -1;

// transport state (shared): 1 = playing, 2 = armed for the bar, 0 = stopped.
// LOOPING is NOT a state colour — the box shrinks to the window instead, and
// that shrink IS the signal (the deck's convention).
static int tbar_state(int i){
    dd_deck_t *v = &dd.d[i];
    if (is_line(i)) return 1;          // the input is always live
    if (v->arm_start || v->arm_stop) return 2;
    return v->playing ? 1 : 0;
}
static color_t tbar_bg(int i){
    switch (tbar_state(i)){
        case 2:  return COL_ARM;                   // armed: fires on the bar
        case 1:  return (color_t){25, 120, 50};    // green: playing
        default: return (color_t){30, 60, 140};    // blue: stopped
    }
}
static int loop_key(int i){
    dd_deck_t *v = &dd.d[i];
    if (is_line(i)) return -1;
    return v->loop_active ? (int)(v->ui_lstart >> 9) * 31 + (int)(v->ui_llen >> 9) : -1;
}

// status string both layouts print ("PLAY  124.0  1:03/5:12"). REVERSED for
// deck 2 in the stacked layout (Arlo: "for symmetry the info text in deck 2 can
// be reverse order: time, tempo, play/stop") — it is right-justified there, so
// reversing puts the state word on the outside edge, mirroring deck 1.
static void deck_info_str(int i, char *out, size_t n, bool rev){
    dd_deck_t *v = &dd.d[i];
    char st[20];
    int stt = tbar_state(i);
    if (is_line(i)) { snprintf(out, n, dd.in_mute ? "MUTED" : "LIVE"); return; }
    if (v->resync_armed){              // both trigs held: the beat lands on release
        snprintf(st, sizeof(st), "RESYNC");
    } else if (v->loop_active){
        char b[8];
        dd_fmt_beats(v->loop_beats, b, sizeof(b));
        snprintf(st, sizeof(st), "LOOP %s", b);
    } else snprintf(st, sizeof(st), "%s", stt == 1 ? "PLAY" : stt == 2 ? "ARM" : "STOP");
    // NO LIVE TIME (Arlo: "the visuals are also choppy... feel free to drop the
    // live time readouts"). The elapsed clock changed every second, and since the
    // whole header repaints when its string changes, that was a full-width repaint
    // of BOTH decks' name+info rows once a second — for a number nobody reads
    // mid-set. The playhead already says where you are, continuously and cheaply.
    // What is left changes only on a STATE change, so the header now sits still.
    if (v->file_frames){
        int tt = (int)(v->file_frames / DD_RATE);
        if (v->track_bpm > 0){
            if (rev) snprintf(out, n, "%d:%02d  %.1f  %s", tt / 60, tt % 60, v->track_bpm, st);
            else     snprintf(out, n, "%s  %.1f  %d:%02d", st, v->track_bpm, tt / 60, tt % 60);
        } else {
            if (rev) snprintf(out, n, "no grid  %s", st);
            else     snprintf(out, n, "%s  no grid", st);
        }
    } else snprintf(out, n, "%s", st);
}

// display EMA of the shared external tempo (deck pattern: raw per-pulse bpm
// dances ~+/-0.35 from block-quantized edges; snap through real changes)
static float ext_bpm_disp(void){
    static float ema = 0;
    static uint32_t last_tk = 0;
    float x = clock_core_beat_bpm();
    if (x <= 0) { ema = 0; return 0; }
    float d = x - ema;
    if (ema <= 0 || d > 2.0f || d < -2.0f) { ema = x; return ema; }
    uint32_t tk = xTaskGetTickCount();
    if (tk - last_tk >= pdMS_TO_TICKS(250)) { last_tk = tk; ema += 0.08f * d; }
    return ema;
}

static void draw_big_bpm(void){
    float bpm = ext_bpm_disp();
    int d = (int)(bpm * 10.0f + 0.5f);
    if (d == s_last_dbpm) return;
    s_last_dbpm = d;
    char s[16];
    if (d > 0) snprintf(s, sizeof(s), "%d.%d", d / 10, d % 10);
    else snprintf(s, sizeof(s), "---");
    Font f = cfont;
    TFT_setFont(DEJAVU24_FONT, NULL);
    int bw = 90, bh = TFT_getfontheight() + 4;      // the header chips end at x 228
    _bg = TFT_BLACK;
    CLEAR_RECT(_width - bw, 2, bw, bh);
    _fg = clock_core()->clk.locked ? (color_t){40, 200, 90} : TFT_WHITE;
    TFT_print(s, _width - TFT_getStringWidth(s) - 8, 4);
    cfont = f;
}

// =====================================================================
//  V LAYOUT — two single decks, stacked. Black canvas, the real deck bar.
// =====================================================================
#define V_TB_X   8
#define V_TB_W   (_width - 16)
#define V_TB_H   (dd.ndecks == 1 ? 68 : 36)   // one deck has the room for a taller bar
#define V_LAG_Y  (V_BAR_A + V_TB_H + 5)  // one deck: the sync-lag meter under the bar
#define V_LAG_H  7
#define V_TB_BW  3                       // fat state border (deck idiom)
#define V_NAME_H 30                      // the big track-name row (DEJAVU24)
#define V_A_NAME 34
#define V_A_INFO (V_A_NAME + V_NAME_H)
#define V_BAR_A  (V_A_INFO + TFT_getfontheight() + 5)
// the fader is a HAIRLINE between the decks; deck 2 comes right back up to meet
// it (Arlo: "theres extra padding below the crossfader, tighten that up")
#define V_XF_Y   (V_BAR_A + V_TB_H + 8)
#define V_BAR_B  (V_XF_Y + 8)
#define V_B_INFO (V_BAR_B + V_TB_H + 5)
#define V_B_NAME (V_B_INFO + TFT_getfontheight() + 3)

static int v_bar_y(int i){ return i == 0 ? V_BAR_A : V_BAR_B; }

// THE CUE TICK: a short notch at the top and bottom of the bar where the deck starts, parks and wraps (the
// playhead is full height, so the two never read as each other). WHITE = a cue the player set; GREY = nobody set
// one, so it sits on the first downbeat. Clipped to [sx, sx+sw) like everything else in a slice.
static uint32_t cue_at(const dd_deck_t *v){
    if (v->cue && v->cue < v->file_frames) return v->cue;
    return v->grid_offset < v->file_frames ? v->grid_offset : 0;
}
static void cue_tick(const dd_deck_t *v, int tx, int y, int h, int sx, int sw){
    if (!v->file_frames) return;
    const color_t c = (v->cue && v->cue < v->file_frames) ? (color_t){245, 245, 245} : (color_t){120, 130, 160};
    int a = tx > sx ? tx : sx;
    int b = (tx + 3) < (sx + sw) ? (tx + 3) : (sx + sw);
    if (b <= a) return;
    TFT_fillRect(a, y, b - a, 6, c);
    TFT_fillRect(a, y + h - 6, b - a, 6, c);
}

// black canvas + grey waveform, clipped to [x, x+w) so a playhead erase repaints it
static void v_paint_slice(int i, int x, int w){
    dd_deck_t *v = &dd.d[i];
    int by = v_bar_y(i);
    TFT_fillRect(x, by + V_TB_BW, w, V_TB_H - 2 * V_TB_BW, (color_t){0, 0, 0});
    if (is_line(i)) return;
    if (v->wf_state == 2){
        int wx = V_TB_X + V_TB_BW + 1, ww = V_TB_W - 2 * V_TB_BW - 2;
        int wy = by + V_TB_BW + 1, wh = V_TB_H - 2 * V_TB_BW - 2;
        for (int c = 0; c < ww - 1; c += 2){
            int px = wx + c;
            if (px + 2 <= x || px >= x + w) continue;
            float a = sqrtf((float)v->wf[(c * DD_WF_W) / ww] / 255.0f);
            int h = (int)(a * (float)wh);
            if (h < 2) h = 2;
            TFT_fillRect(px, wy + (wh - h) / 2, 2, h, WF_GREY);
        }
    }
    if (i == dd.focus && s_sel == SEL_DECK && (dd.ndecks == 2 || s_grab)){   // SELECTED track: thin white centre line, fat while grabbed
        int cwx = V_TB_X + V_TB_BW, cww = V_TB_W - 2 * V_TB_BW;
        int lx = x > cwx ? x : cwx;
        int lr = (x + w) < (cwx + cww) ? (x + w) : (cwx + cww);
        if (lr > lx) TFT_fillRect(lx, by + V_TB_H / 2 - (s_grab ? 1 : 0), lr - lx, s_grab ? 3 : 1, (color_t){245, 245, 245});
    }
    if (v->file_frames)
        cue_tick(v, V_TB_X + V_TB_BW + 2 + (int)((uint64_t)cue_at(v) * (V_TB_W - 2 * V_TB_BW - 6) / v->file_frames),
                 by + V_TB_BW, V_TB_H - 2 * V_TB_BW, x, w);
}

// THE BOX IS THE LOOP: the fat border stops framing the whole track and shrinks
// to frame the WINDOW, keeping the transport colour.
static void v_loop_box(int i, int sx, int sw){
    dd_deck_t *v = &dd.d[i];
    if (is_line(i) || !v->loop_active || !v->file_frames || !v->ui_llen) return;
    int by = v_bar_y(i);
    int bx = V_TB_X + V_TB_BW + 1, bw = V_TB_W - 2 * V_TB_BW - 6;
    int x0 = bx + (int)((uint64_t)v->ui_lstart * bw / v->file_frames);
    int x1 = bx + (int)((uint64_t)(v->ui_lstart + v->ui_llen) * bw / v->file_frames);
    if (x1 < x0 + 2 * V_TB_BW) x1 = x0 + 2 * V_TB_BW;   // stay legible when tiny
    color_t pk = tbar_bg(i);
    struct { int x, w, y, h; } seg[4] = {
        { x0, x1 - x0, by, V_TB_BW },
        { x0, x1 - x0, by + V_TB_H - V_TB_BW, V_TB_BW },
        { x0, V_TB_BW, by, V_TB_H },
        { x1 - V_TB_BW, V_TB_BW, by, V_TB_H },
    };
    for (int k = 0; k < 4; k++){
        int a = seg[k].x > sx ? seg[k].x : sx;
        int b = (seg[k].x + seg[k].w) < (sx + sw) ? (seg[k].x + seg[k].w) : (sx + sw);
        if (b > a) TFT_fillRect(a, seg[k].y, b - a, seg[k].h, pk);
    }
}

static void v_bar_frame(int i){
    dd_deck_t *v = &dd.d[i];
    int by = v_bar_y(i);
    if (v->loop_active && !is_line(i)){
        TFT_fillRect(V_TB_X, by, V_TB_W, V_TB_H, (color_t){0, 0, 0});   // no full border
        v_paint_slice(i, V_TB_X, V_TB_W);
    } else {
        TFT_fillRect(V_TB_X, by, V_TB_W, V_TB_H, tbar_bg(i));           // border colour
        v_paint_slice(i, V_TB_X + V_TB_BW, V_TB_W - 2 * V_TB_BW);       // black canvas
    }
    _bg = TFT_BLACK;            // shared global: leaking the bar colour tints text
    s_last_barx[i] = -1;
    s_bar_state[i] = tbar_state(i);
    s_wf_drawn[i] = v->wf_state;
    s_line_w = -1;
}

// THE LINE INPUT'S BAR: its level, left to right, in the bar where a track's waveform would be. Only the part
// that changed is drawn.
static void line_meter(int x0, int y0, int w, int h){
    static float disp;
    const int pk = dd.in_pk;
    dd.in_pk = 0;
    float a = sqrtf((float)pk / 32767.0f);
    if (a > 1.0f) a = 1.0f;
    disp = (a > disp) ? a : disp * 0.8f;
    int nw = (int)(disp * (float)w + 0.5f);
    if (s_line_w < 0) { TFT_fillRect(x0, y0, w, h, (color_t){0, 0, 0}); s_line_w = 0; }
    if (nw > s_line_w) TFT_fillRect(x0 + s_line_w, y0, nw - s_line_w, h, disp > 0.97f ? COL_ARM : BTNLINE_PLAY);
    else if (nw < s_line_w) TFT_fillRect(x0 + nw, y0, s_line_w - nw, h, (color_t){0, 0, 0});
    s_line_w = nw;
}

static void v_bar(int i){
    dd_deck_t *v = &dd.d[i];
    if (tbar_state(i) != s_bar_state[i] ||
        (v->wf_state == 2) != (s_wf_drawn[i] == 2) ||
        loop_key(i) != s_loop_key[i]){
        v_bar_frame(i);
        v_loop_box(i, V_TB_X, V_TB_W);
        s_loop_key[i] = loop_key(i);
    }
    if (is_line(i)){
        line_meter(V_TB_X + V_TB_BW + 2, v_bar_y(i) + V_TB_BW + 4, V_TB_W - 2 * V_TB_BW - 4, V_TB_H - 2 * V_TB_BW - 8);
        return;
    }
    if (!v->file_frames) return;
    int by = v_bar_y(i);
    int x = V_TB_X + V_TB_BW + 1 +
            (int)((uint64_t)v->ui_fpos * (V_TB_W - 2 * V_TB_BW - 6) / v->file_frames);
    if (x == s_last_barx[i]) return;
    if (s_last_barx[i] > 0){
        v_paint_slice(i, s_last_barx[i], 5);
        v_loop_box(i, s_last_barx[i], 5);
    }
    TFT_fillRect(x, by + V_TB_BW, 5, V_TB_H - 2 * V_TB_BW, (color_t){245, 245, 245});
    s_last_barx[i] = x;
}

// A: name/info LEFT above its bar. B: RIGHT below its own — mirrored on the fader.
static void v_hdr(int i, bool full){
    dd_deck_t *v = &dd.d[i];
    bool focus = (i == dd.focus);
    bool right = (i == 1);              // deck 2 mirrors deck 1 around the fader
    char nm[32], info[48], sig[96];
    // the info line takes the OPPOSITE justification from the number+name, so
    // each deck spans the screen: its number on one edge, its state on the other
    bool inf_right = !right;
    deck_info_str(i, info, sizeof(info), inf_right);
    // auto-BPM in progress on this (stopped) deck — tells you WHY it can't loop
    // yet, right where "no grid" would otherwise sit. Progress in the sig repaints.
    if (dd.an_running && dd.an_deck == i && !is_line(i))
        snprintf(info, sizeof(info), "analyzing %d%%", dd.an_progress);
    const char *tn = is_line(i) ? "Line In" : v->track[0] ? v->track : "(empty)";
    snprintf(nm, sizeof(nm), dd.ndecks == 1 ? "%.16s" : "%.10s", tn);
    snprintf(sig, sizeof(sig), "%d|%s|%s", focus ? 1 : 0, nm, info);
    if (!full && strcmp(sig, s_last_hdr[i]) == 0) return;
    strlcpy(s_last_hdr[i], sig, sizeof(s_last_hdr[i]));

    int ny = (i == 0) ? V_A_NAME : V_B_NAME;
    int iy = (i == 0) ? V_A_INFO : V_B_INFO;
    _bg = TFT_BLACK;
    CLEAR_RECT(0, ny - 2, _width, V_NAME_H);

    // THE NUMBER IS THE SELECTION (Arlo): the focused deck wears its number as
    // BLACK ON A WHITE SQUARE — unmissable at a glance, which is what focus has
    // to be when the trigs and both knobs address it. The unfocused deck gets a
    // dim plate, so the geometry never shifts.
    Font f = cfont;
    TFT_setFont(DEJAVU24_FONT, NULL);
    int nfh = TFT_getfontheight();
    char num[12];
    snprintf(num, sizeof(num), "%d", i + 1);
    int numw = TFT_getStringWidth(num);
    int boxw = numw + 12, boxh = nfh + 4;
    int namew = TFT_getStringWidth(nm);
    // deck 1 leads with its number, deck 2 TRAILS with it — the numbers sit on
    // the OUTER edges ("move the 2 to the right, following the track name")
    int boxx = right ? (V_TB_X + V_TB_W - boxw) : V_TB_X;
    int namex = right ? (V_TB_X + V_TB_W - boxw - 10 - namew) : (V_TB_X + boxw + 10);
    if (dd.ndecks == 1){               // one deck: nothing to tell apart, no badge
        _fg = TFT_WHITE;
        TFT_print(nm, V_TB_X, ny);
        cfont = f;
        goto info;
    }

    // FOCUSED: black on a filled WHITE plate. UNFOCUSED: blue numeral in a blue
    // OUTLINE on black (Arlo) — same square either way, so the two decks read as
    // the same badge in two states and nothing shifts when focus moves.
    if (focus){
        TFT_fillRect(boxx, ny - 2, boxw, boxh, TFT_WHITE);
        _bg = TFT_WHITE; _fg = TFT_BLACK;
    } else {
        color_t bl = (color_t){70, 110, 190};
        _fg = bl;
        TFT_drawRect(boxx, ny - 2, boxw, boxh, _fg);
        _bg = TFT_BLACK; _fg = bl;
    }
    TFT_print(num, boxx + (boxw - numw) / 2, ny);
    _bg = TFT_BLACK;
    _fg = focus ? TFT_WHITE : (color_t){95, 105, 135};
    TFT_print(nm, namex, ny);
    cfont = f;
info:;
    int fh = TFT_getfontheight();
    CLEAR_RECT(0, iy - 1, _width, fh + 2);
    _fg = (color_t){120, 130, 160};
    TFT_print(info, inf_right ? V_TB_X + V_TB_W - TFT_getStringWidth(info) : V_TB_X, iy);
}

// =====================================================================
//  H LAYOUT — side-by-side panels (the original), with taller tiles.
// =====================================================================
static const color_t PANEL_BG = {5, 9, 28};
#define H_PANEL_Y (TFT_getfontheight() + 30)
#define H_PANEL_H 108      // (118 until 12-21: the button line took the rows)
#define H_BAR_H   44
#define H_XF_Y    (H_PANEL_Y + H_PANEL_H + 8)

static int h_px(int i){ return (i == 0) ? 4 : _width / 2 + 2; }
static int h_pw(void){ return _width / 2 - 6; }

static void h_bar_slice(int i, int sx, int sw){
    dd_deck_t *v = &dd.d[i];
    int bx = h_px(i) + 3, bw = h_pw() - 6;
    int by = H_PANEL_Y + H_PANEL_H - H_BAR_H - 4;
    if (sx < bx) { sw -= bx - sx; sx = bx; }
    if (sx + sw > bx + bw) sw = bx + bw - sx;
    if (sw <= 0) return;
    TFT_fillRect(sx, by, sw, H_BAR_H, (color_t){0, 0, 0});
    if (is_line(i)) { s_line_w = -1; return; }
    if (v->wf_state == 2){
        int wy = by + 2, wh = H_BAR_H - 4;
        for (int c = 0; c < bw - 1; c += 2){
            int x = bx + c;
            if (x + 2 <= sx || x >= sx + sw) continue;
            float a = sqrtf((float)v->wf[(c * DD_WF_W) / bw] / 255.0f);
            int h = (int)(a * (float)wh);
            if (h < 2) h = 2;
            TFT_fillRect(x, wy + (wh - h) / 2, 2, h, WF_GREY);
        }
    }
    if (i == dd.focus && s_sel == SEL_DECK){            // SELECTED track: thin white centre line, fat while grabbed
        int lx = sx > bx ? sx : bx;
        int lr = (sx + sw) < (bx + bw) ? (sx + sw) : (bx + bw);
        if (lr > lx) TFT_fillRect(lx, by + H_BAR_H / 2 - (s_grab ? 1 : 0), lr - lx, s_grab ? 3 : 1, (color_t){245, 245, 245});
    }
    // loop window: rails top and bottom + end posts, in the transport colour
    if (v->loop_active && v->ui_llen && v->file_frames){
        color_t lc = tbar_bg(i);
        int x0 = bx + (int)((uint64_t)v->ui_lstart * (bw - 3) / v->file_frames);
        int x1 = bx + (int)((uint64_t)(v->ui_lstart + v->ui_llen) * (bw - 3) / v->file_frames);
        if (x1 <= x0) x1 = x0 + 1;
        if (x1 > bx + bw - 1) x1 = bx + bw - 1;
        int cx = (x0 < sx) ? sx : x0;
        int cw = ((x1 < sx + sw) ? x1 : sx + sw) - cx;
        if (cw > 0){
            TFT_fillRect(cx, by, cw, 2, lc);
            TFT_fillRect(cx, by + H_BAR_H - 2, cw, 2, lc);
        }
        if (x0 >= sx && x0 < sx + sw) TFT_fillRect(x0, by, 1, H_BAR_H, lc);
        if (x1 >= sx && x1 < sx + sw) TFT_fillRect(x1, by, 1, H_BAR_H, lc);
    }
    if (v->file_frames) cue_tick(v, bx + (int)((uint64_t)cue_at(v) * (bw - 3) / v->file_frames), by, H_BAR_H, sx, sw);
}

static void h_playhead(int i){
    dd_deck_t *v = &dd.d[i];
    int bx = h_px(i) + 3, bw = h_pw() - 6;
    int by = H_PANEL_Y + H_PANEL_H - H_BAR_H - 4;
    int ph = -1;
    if (is_line(i)) { line_meter(bx + 2, by + 6, bw - 4, H_BAR_H - 12); return; }
    if (v->file_frames && v->track[0])
        ph = (int)((uint64_t)(v->ui_fpos < v->file_frames ? v->ui_fpos : v->file_frames)
                   * (bw - 3) / v->file_frames);
    if (ph == s_last_barx[i]) return;
    if (s_last_barx[i] >= 0) h_bar_slice(i, bx + s_last_barx[i], 3);
    if (ph >= 0) TFT_fillRect(bx + ph, by, 3, H_BAR_H, tbar_bg(i));
    s_last_barx[i] = ph;
}

static void h_panel(int i, bool full){
    dd_deck_t *v = &dd.d[i];
    int pw = h_pw(), px = h_px(i);
    bool focus = (i == dd.focus);
    char nm[32], info[48], sig[96];
    snprintf(nm, sizeof(nm), "%c %.11s", i == 0 ? '1' : '2',
             is_line(i) ? "Line In" : v->track[0] ? v->track : "(empty)");
    // the tile is half a screen wide: state and tempo only (the long line ran
    // out of the tile), and "analyzing" where "no grid" would sit
    {
        char st[32];
        deck_info_str(i, st, sizeof(st), false);
        char *cut = strstr(st, "  ");                       // "PLAY  124.0  5:12" -> "PLAY"
        if (cut) *cut = 0;
        if (is_line(i)) snprintf(info, sizeof(info), dd.in_mute ? "MUTED" : "LIVE");
        else if (dd.an_running && dd.an_deck == i) snprintf(info, sizeof(info), "analyzing %d%%", dd.an_progress);
        else if (!v->file_frames) snprintf(info, sizeof(info), "%s", st);
        else if (v->track_bpm > 0) snprintf(info, sizeof(info), "%s  %.1f", st, v->track_bpm);
        else snprintf(info, sizeof(info), "%s  no grid", st);
    }
    snprintf(sig, sizeof(sig), "%d|%s|%s|%d", focus ? 1 : 0, nm, info,
             v->wf_state == 2 ? 1 : 0);
    bool repaint = full || strcmp(sig, s_last_hdr[i]) != 0;
    if (!repaint){
        // a loop window that moved repaints the bar strip, not the whole tile
        if (loop_key(i) != s_loop_key[i]){
            s_loop_key[i] = loop_key(i);
            h_bar_slice(i, h_px(i) + 3, h_pw() - 6);
            s_last_barx[i] = -1;
        }
        h_playhead(i);
        return;
    }
    s_loop_key[i] = loop_key(i);
    strlcpy(s_last_hdr[i], sig, sizeof(s_last_hdr[i]));

    _bg = PANEL_BG;
    TFT_fillRect(px, H_PANEL_Y, pw, H_PANEL_H, _bg);
    _fg = focus ? TFT_WHITE : (color_t){40, 60, 110};
    TFT_drawRect(px, H_PANEL_Y, pw, H_PANEL_H, _fg);
    if (focus) TFT_drawRect(px + 1, H_PANEL_Y + 1, pw - 2, H_PANEL_H - 2, _fg);
    int fh = TFT_getfontheight();
    _fg = TFT_WHITE;
    TFT_print(nm, px + 6, H_PANEL_Y + 6);
    _fg = tbar_bg(i);
    TFT_print(info, px + 6, H_PANEL_Y + 6 + fh + 4);
    _bg = TFT_BLACK;
    h_bar_slice(i, px + 3, pw - 6);
    s_last_barx[i] = -1;
    h_playhead(i);
}

// =====================================================================
//  Shared: the crossfader — a thin RULE with a scrubber crossing it (Arlo)
// =====================================================================
#define XF_RULE  1      // a hairline (Arlo)
#define XF_OVER  5      // the scrubber crosses it by a few px
static int xf_y(void){ return lay() == DD_LAY_V ? V_XF_Y : H_XF_Y; }

static void draw_xfade(bool full){
    int y = xf_y(), x0 = 8, w = _width - 16;
    int xfx = (int)(dd.xf * (float)(w - 5));
    if (!full && xfx == s_last_xfx) return;
    int sy = y - XF_OVER, sh = XF_RULE + 2 * XF_OVER;
    if (!full && s_last_xfx >= 0)
        TFT_fillRect(x0 + s_last_xfx, sy, 5, sh, (color_t){0, 0, 0});   // erase old
    s_last_xfx = xfx;
    TFT_fillRect(x0, y, w, XF_RULE, (color_t){40, 60, 110});            // the rule
    TFT_fillRect(x0 + w / 2, sy + 1, 1, sh - 2, (color_t){40, 60, 110});// centre detent
    color_t sc = dd.auto_active ? COL_ARM : (color_t){170, 200, 240};
    TFT_fillRect(x0 + xfx, sy, 5, sh, sc);                              // the scrubber
    _bg = TFT_BLACK;
}

// =====================================================================
//  Shared: what the four knobs and the two buttons do RIGHT NOW
// =====================================================================
static kstrip_t s_ks;
static const color_t KS_ACCENT = {40, 200, 90};

// K5..K8, left to right, each showing the job the CV matrix gives it for the
// SELECTED deck. A knob that has not picked its value up yet shows where it
// sits (the strip's white tick), so "turn it until it catches" is visible.
static void knob_cells(kstrip_cell_t c[KSTRIP_N]){
    int f = dd.focus & 1;
    dd_deck_t *v = &dd.d[f];
    int clk = clock_core_src();
    unsigned live = dd.ui_live;
    memset(c, 0, sizeof(kstrip_cell_t) * KSTRIP_N);
    for (int k = 0; k < KSTRIP_N; k++){
        int ch = 4 + k;
        if (ch == clk) continue;                       // that knob is the clock input
        c[k].knob01 = (float)dd.ui_cv[ch] / 4095.0f;
        c[k].live = true;
        if (cvmtx_src(dd.mx, DDM_FILT) == ch){
            int fcv = dd.filt_cv[f];
            snprintf(c[k].label, sizeof(c[k].label), "Filter");
            snprintf(c[k].val, sizeof(c[k].val), "%s", fcv < 2048 - 150 ? "low" : fcv > 2048 + 150 ? "high" : "off");
            c[k].v01 = (float)fcv / 4095.0f;
            c[k].live = (live & 1) != 0;
        } else if (cvmtx_src(dd.mx, DDM_XFADE) == ch){
            if (dd.ndecks == 1){
                snprintf(c[k].label, sizeof(c[k].label), "Speed");
                if (dd.sync) snprintf(c[k].val, sizeof(c[k].val), "%s", dd.pitch_cv < 1024 ? "x0.5" : dd.pitch_cv > 3072 ? "x2" : "x1");
                else snprintf(c[k].val, sizeof(c[k].val), "%.2f", v->rate);
                c[k].v01 = (float)dd.pitch_cv / 4095.0f;
            } else {
                snprintf(c[k].label, sizeof(c[k].label), "Fader");
                int pc = (int)(dd.xf * 100.0f + 0.5f);
                if (pc <= 1) snprintf(c[k].val, sizeof(c[k].val), "1");
                else if (pc >= 99) snprintf(c[k].val, sizeof(c[k].val), "2");
                else { char t[28]; snprintf(t, sizeof(t), "%d:%d", 100 - pc, pc); strlcpy(c[k].val, t, sizeof(c[k].val)); }
                c[k].v01 = dd.xf;
            }
            c[k].live = (live & 2) != 0;
        } else if (is_line(f) && (cvmtx_src(dd.mx, DDM_LWIN(f)) == ch || cvmtx_src(dd.mx, DDM_LLEN(f)) == ch)){
            c[k].live = false;                         // no loop on the input
        } else if (cvmtx_src(dd.mx, DDM_LWIN(f)) == ch){
            snprintf(c[k].label, sizeof(c[k].label), "Window");
            if (v->loop_active && v->file_frames && v->track_bpm > 20.0f){
                double beat = 60.0 * DD_RATE / (double)v->track_bpm;
                int b = (int)(((double)v->ui_lstart - (double)v->grid_offset) / beat + 0.5);
                char t[16];
                snprintf(t, sizeof(t), "@%d", b + 1);
                strlcpy(c[k].val, t, sizeof(c[k].val));
                c[k].v01 = (float)v->ui_lstart / (float)v->file_frames;
                c[k].live = (live & (4u << (2 * f))) != 0;
            } else snprintf(c[k].val, sizeof(c[k].val), "-");
        } else if (cvmtx_src(dd.mx, DDM_LLEN(f)) == ch){
            char bt[8];
            snprintf(c[k].label, sizeof(c[k].label), "Length");
            int q = v->loop_active ? v->loop_beats : dd.loop_len_beats;
            dd_fmt_beats(q, bt, sizeof(bt));
            snprintf(c[k].val, sizeof(c[k].val), "%s", bt);
            int idx = 0;
            for (int r = 0; r < DD_LOOP_STEPS; r++) if (dd_loop_q[r] == q) idx = r;
            c[k].v01 = (float)idx / (float)(DD_LOOP_STEPS - 1);
            if (v->loop_active) c[k].live = (live & (8u << (2 * f))) != 0;
        }
    }
}
// where the strip goes: under the one deck, under the side-by-side tiles; the
// stacked two-deck layout has no room for it (-1)
static int ks_y(void){
    if (dd.ndecks == 1 || lay() == DD_LAY_H) return _height - KSTRIP_H;   // along the bottom, the button line above it
    return -1;
}
static void draw_knobs(void){
    int y = ks_y();
    if (y < 0) return;
    kstrip_cell_t c[KSTRIP_N];
    knob_cells(c);
    kstrip_draw(&s_ks, y, c, KS_ACCENT);
    _bg = TFT_BLACK;
}

// ONE LINE for the two buttons (the shared btnline, as on Tape and Groove): what
// TR1 and TR2 will do if pressed now, in the colour of what is going on —
// waiting for the bar, playing, refusing. What a HOLD does shows only while the
// button is down. With a knob strip the line sits big in the gap above it; the
// stacked two-deck layout has no strip and keeps a small line on the last rows.
// SYNC LAG (Arlo 12-21: "some other scope we can put there like a sync lag meter"). One deck only: a hairline
// under the bar, centre = on the clock, ticks every 5 ms out to +-15; the marker is where the deck's beat sits
// against the clock right now (right = late). Green inside 2 ms, amber outside. Blank when nothing is followed.
static int s_lag_x = -2;
static void lag_meter(bool force){
    if (dd.ndecks != 1) return;
    dd_deck_t *v = &dd.d[0];
    const clockin_t *c = clock_core();
    const bool on = dd.sync && v->playing && c->clk.locked && clock_core_src() != CLK_SRC_OFF;
    const int x0 = V_TB_X + V_TB_BW, w = V_TB_W - 2 * V_TB_BW, cx = x0 + w / 2, y = V_LAG_Y;
    static float sm;
    int x = -1;
    float ms = 0.0f;
    if (on){
        ms = v->phase_err * (float)c->clk.period * (1000.0f / 44100.0f);   // phase_err > 0 = the deck is behind
        sm += 0.3f * (ms - sm);
        float px = sm * ((float)(w / 2 - 3) / 15.0f);
        if (px > (float)(w / 2 - 3)) px = (float)(w / 2 - 3); else if (px < -(float)(w / 2 - 3)) px = -(float)(w / 2 - 3);
        x = cx + (int)(px < 0 ? px - 0.5f : px + 0.5f);
    } else sm = 0.0f;
    if (!force && x == s_lag_x) return;
    TFT_fillRect(x0, y, w, V_LAG_H, (color_t){0, 0, 0});
    if (on){
        const color_t dim = {70, 76, 96};
        TFT_fillRect(x0, y + V_LAG_H / 2, w, 1, dim);
        for (int k = -3; k <= 3; k++){
            const int tx = cx + k * (w / 2 - 3) / 3;
            if (k == 0) TFT_fillRect(tx, y, 1, V_LAG_H, (color_t){150, 155, 172});
            else TFT_fillRect(tx, y + 1, 1, V_LAG_H - 2, dim);
        }
        const float a = sm < 0 ? -sm : sm;
        TFT_fillRect(x - 2, y, 5, V_LAG_H, a <= 2.0f ? BTNLINE_PLAY : BTNLINE_WAIT);
    }
    s_lag_x = x;
}

static void btn_line(bool force){
    int f = dd.focus & 1;
    dd_deck_t *v = &dd.d[f];
    char a[16], b[20], r[14] = "";
    color_t ca = BTNLINE_PLAIN, cb = BTNLINE_PLAIN, cr = BTNLINE_PLAIN;
    bool badge = false;
    const uint8_t held = dd.tr_held;
    const bool lk = clock_core()->clk.locked && clock_core_src() != CLK_SRC_OFF;
    const bool follows = (f == 1 || dd.sync);      // deck 1 may run free; deck 2 always follows
    const bool ln = is_line(f);
    if (ln)                   { snprintf(a, sizeof(a), dd.in_mute ? "MUTED" : "LIVE"); ca = dd.in_mute ? BTNLINE_STOP : BTNLINE_PLAY; }
    else if (v->resync_armed) { snprintf(a, sizeof(a), "RESYNC"); ca = BTNLINE_WAIT; }
    else if (!v->track[0])    { snprintf(a, sizeof(a), "NO TRACK"); }
    else if (v->arm_stop)     { snprintf(a, sizeof(a), "STOPS ON BAR"); ca = BTNLINE_WAIT; }
    else if (v->arm_start)    { snprintf(a, sizeof(a), "%s ON BAR", v->playing ? "RESTARTS" : "STARTS"); ca = BTNLINE_WAIT; }
    else if (v->loading && v->playing) { snprintf(a, sizeof(a), "LOADING"); ca = BTNLINE_WAIT; }
    else if (v->playing && (held & 1)) { snprintf(a, sizeof(a), "hold: STOP"); ca = BTNLINE_WAIT; }
    else if (v->playing)      { snprintf(a, sizeof(a), "RESTART"); ca = BTNLINE_PLAY; }
    else                      { snprintf(a, sizeof(a), "START"); }
    if (ln)                   { snprintf(b, sizeof(b), "-"); }
    else if (v->resync_armed) { snprintf(b, sizeof(b), "let go on 1"); cb = BTNLINE_WAIT; }
    else if (dd.an_running && dd.an_deck == f) { snprintf(b, sizeof(b), "FINDING %d%%", dd.an_progress); cb = BTNLINE_WAIT; }
    else if (!v->track[0])    { snprintf(b, sizeof(b), "-"); }
    else if (v->track_bpm <= 20.0f) { snprintf(b, sizeof(b), "NO GRID"); cb = BTNLINE_REC; }   // why TR2 does nothing
    else {
        char bt[8];
        dd_fmt_beats(v->loop_active ? v->loop_beats : dd.loop_len_beats, bt, sizeof(bt));
        snprintf(b, sizeof(b), "LOOP %s", bt);
        if (v->loop_active)   { cb = BTNLINE_WAIT; badge = true; }       // on: black on amber, as Groove's
        if ((held & 2) && v->loop_active) { snprintf(b, sizeof(b), "let go: OUT"); badge = false; }
    }
    if (!follows)             { snprintf(r, sizeof(r), "FREE"); }
    else if (!lk)             { snprintf(r, sizeof(r), "NO CLOCK"); cr = BTNLINE_WAIT; }
    else if (dd.ndecks == 1 && dd.speed_mult != 1.0f) { snprintf(r, sizeof(r), "%s", dd.speed_mult < 1.0f ? "HALF" : "DOUBLE"); cr = BTNLINE_PLAY; }
    else                      { snprintf(r, sizeof(r), "LOCK"); cr = BTNLINE_PLAY; }
    const btnline_t l = { .a = a, .b = b, .r = r, .ca = ca, .cb = cb, .cr = cr, .badge_b = badge };
    const int sy = ks_y();
    if (sy < 0) {                                        // stacked decks: the small line on the last rows
        TFT_setFont(DEF_SMALL_FONT, NULL);
        const int fh = TFT_getfontheight();
        TFT_setFont(DEFAULT_FONT, NULL);
        btnline_draw(_height - fh - 1, _height, &l, force);
        return;
    }
    btnline_over_strip(sy, &l, force);                   // 12-22: hard against the strip, as on the Tracker (was centred in the gap)
}

// ---- CONTROLS IN THE HEADER (Arlo 12-25: "put them right up front where they can be scrolled through
// w/encoder"). The turn walks deck 1 > deck 2 > SYNC > CLOCK; the press works what is selected: on a chip it
// changes the value, on a deck with a track it GRABS the deck (the turn then nudges or scrubs it, as it did
// before the chips; press again lets go), on an empty deck it opens the browser.
static int  s_chip_key = -1;
#define CHIP_Y    4
#define CHIP_X0   48
#define CHIP_W    45
static int  b_want(void);
static void bside_step(int dir);
static void chip(int k, const char *t, bool sel, bool lit){
    const int x = CHIP_X0 + k * CHIP_W, h = TFT_getfontheight() + 4;
    const color_t box = {235, 235, 235};
    TFT_fillRect(x, CHIP_Y, CHIP_W - 1, h, sel ? box : (color_t){0, 0, 0});
    _bg = sel ? box : TFT_BLACK;
    _fg = sel ? TFT_BLACK : lit ? TFT_WHITE : WF_GREY;
    TFT_print((char *)t, x + (CHIP_W - 1 - TFT_getStringWidth((char *)t)) / 2, CHIP_Y + 2);
    _bg = TFT_BLACK; _fg = TFT_WHITE;
}
// SYNC / FREE (deck 1), the selected deck's half / double, its cue, and what deck 2 is
static void draw_chips(bool force){
    const dd_deck_t *v = &dd.d[dd.focus & 1];
    const int fl = v->feel == 0.5f ? 1 : v->feel == 2.0f ? 2 : 0;
    const int key = s_sel | (dd.sync ? 16 : 0) | (fl << 5) | (v->cue ? 128 : 0) | (b_want() << 8) | ((dd.focus & 1) << 10);
    if (!force && key == s_chip_key) return;
    s_chip_key = key;
    Font f = cfont;
    TFT_setFont(DEF_SMALL_FONT, NULL);
    chip(0, dd.sync ? "SYNC" : "FREE", s_sel == SEL_SYNC, false);
    chip(1, fl == 1 ? "x0.5" : fl == 2 ? "x2" : "x1", s_sel == SEL_FEEL, fl != 0);
    chip(2, "CUE", s_sel == SEL_CUE, v->cue != 0);
    chip(3, b_want() == DD_B_TRACK ? "2 TRK" : b_want() == DD_B_LINE ? "2 LINE" : "2 OFF", s_sel == SEL_B, b_want() != DD_B_NONE);
    cfont = f;
}

// everything that changes which drawing is on screen: layout, how many decks, what B is
static int live_shape(void){ return lay() | (dd.ndecks << 4) | (dd.bsrc << 8); }
static void live_full_redraw(void){
    TFT_resetclipwin();
    TFT_fillScreen(TFT_BLACK);
    _bg = TFT_BLACK; _fg = TFT_WHITE;
    TFT_print("Deck", 6, 4);
    s_last_dbpm = -1;
    s_last_focus = -1;
    s_last_xfx = -1;
    s_last_fx = -1;
    s_last_layout = live_shape();
    s_line_w = -1;
    for (int i = 0; i < 2; i++){
        s_bar_state[i] = -1;
        s_loop_key[i] = -2;
        s_last_barx[i] = -1;
        s_last_hdr[i][0] = 0;
    }
    s_skip_clear = true;                 // the screen is already black
    draw_big_bpm();
    for (int i = 0; i < dd.ndecks; i++){
        if (lay() == DD_LAY_V){ v_hdr(i, true); v_bar(i); }
        else h_panel(i, true);
    }
    s_last_focus = dd.focus;
    if (dd.ndecks == 2) draw_xfade(true);
    s_skip_clear = false;
    kstrip_reset(&s_ks);
    draw_knobs();
    lag_meter(true);
    btn_line(true);
    draw_chips(true);
    _bg = TFT_BLACK;
}

// the encoder moved the selection to the other deck: repaint what shows it
// (both headers, both bars), not the whole screen
static void live_focus_redraw(void){
    for (int i = 0; i < dd.ndecks; i++){
        s_bar_state[i] = -1;
        s_last_hdr[i][0] = 0;
        if (lay() == DD_LAY_V){ v_hdr(i, true); v_bar(i); }
        else h_panel(i, true);
    }
    s_last_focus = dd.focus;
    draw_knobs();
    lag_meter(false);
    btn_line(false);
}

static void live_tick(void){
    draw_big_bpm();
    for (int i = 0; i < dd.ndecks; i++){
        if (lay() == DD_LAY_V){ v_hdr(i, false); v_bar(i); }
        else h_panel(i, false);
    }
    s_last_focus = dd.focus;
    if (dd.ndecks == 2) draw_xfade(false);
    draw_knobs();
    lag_meter(false);
    btn_line(false);
    draw_chips(false);
}

static int dd_live_handler(int it_id, int event, void *ev_data){
    switch(event){
        case EV_ENTERED_MENU:
            s_grab = false;
            live_full_redraw();
            break;
        case EV_TIMER_REPEATING_SLOW:
        case EV_TIMER_REPEATING_FAST: {
            if (dd.ndecks == 1 && s_sel == SEL_DECK) dd.focus = 0;
            if (live_shape() != s_last_layout){ live_full_redraw(); break; }
            live_tick();
            if (event == EV_TIMER_REPEATING_SLOW){
                char dbg[96];
                snprintf(dbg, sizeof(dbg), "A%c s%lu E%+d | B%c s%lu E%+d | x%d p%lu L%d k%lu",
                         dd.d[0].loop_active ? 'L' : (dd.d[0].playing ? 'P' : 's'),
                         (unsigned long)dd.d[0].dbg_starve,
                         (int)(dd.d[0].phase_err * 100),
                         dd.d[1].loop_active ? 'L' : (dd.d[1].playing ? 'P' : 's'),
                         (unsigned long)dd.d[1].dbg_starve,
                         (int)(dd.d[1].phase_err * 100),
                         (int)(dd.xf * 100),
                         (unsigned long)(clock_core()->clk.period / 44),
                         (int)clock_core()->clk.locked,
                         (unsigned long)dd.rd_stack_min);   // reader task: least free stack
                audio_status_set_voices(dd.ndecks == 1 ? "deck" : "doubledecker", dbg);
            }
            break;
        }
        case EV_FWD:
        case EV_BWD:
        {
            int dir = (event == EV_FWD) ? 1 : -1;
            if (s_grab && s_sel == SEL_DECK){
                // a GRABBED deck: locked and following the clock = a fine phase nudge, otherwise a one-bar scrub
                const int f = dd.focus & 1;
                if (is_line(f)) break;
                if (clock_core()->clk.locked && (f == 1 || dd.sync)){
                    float po = dd.d[f].phase_offset - dir * DD_NUDGE_STEP;
                    dd.d[f].phase_offset = po;
                } else dualdeck_seek_beats(f, dir * 4);
                break;
            }
            // the walk: deck 1 > (deck 2) > SYNC > CLOCK, stopping at the ends
            int at = (s_sel == SEL_DECK) ? (dd.focus & 1) : dd.ndecks + s_sel - 1;
            const int n = dd.ndecks + SEL_N - 1;
            at += dir;
            if (at < 0 || at >= n) break;
            if (at < dd.ndecks){
                const bool moved = (s_sel != SEL_DECK) || (dd.focus != at);
                s_sel = SEL_DECK; dd.focus = at;
                if (moved) live_focus_redraw();
            } else {
                const bool was_deck = (s_sel == SEL_DECK);
                s_sel = at - dd.ndecks + 1;
                if (was_deck) live_focus_redraw();
            }
            draw_chips(false);
            break;
        }
        case EV_SHORT_PRESS: {
            if (s_sel == SEL_SYNC){ dd.sync = !dd.sync; draw_chips(false); btn_line(false); break; }
            if (s_sel == SEL_FEEL){                   // x1 > x2 > x0.5, the selected deck's (kept with its track)
                const int f = dd.focus & 1;
                if (!is_line(f) && dd.d[f].track[0])
                    dualdeck_set_feel(f, dd.d[f].feel == 1.0f ? 2.0f : dd.d[f].feel == 2.0f ? 0.5f : 1.0f);
                draw_chips(false);
                break;
            }
            if (s_sel == SEL_CUE){ if (!is_line(dd.focus & 1)) dualdeck_cue_toggle(dd.focus & 1); s_bar_state[dd.focus & 1] = -1; s_last_hdr[dd.focus & 1][0] = 0; draw_chips(false); break; }
            if (s_sel == SEL_B){ bside_step(1); draw_chips(false); break; }
            const int f = dd.focus & 1;
            if (is_line(f)) break;
            if (dd.d[f].track[0] && (dd.ndecks == 2 || dd.d[f].playing)){
                s_grab = !s_grab;                      // the turn is the deck's own until the next press
                live_focus_redraw();
                break;
            }
            // one stopped deck, or an empty one: the browser. Never onto a PLAYING deck (Arlo).
            s_grab = false;
            if (dd.d[f].playing) break;
            s_load_ret = M_DD_LIVE;
            s_load_deck = f;
            return M_DD_LOAD;
        }
        case EV_LONG_PRESS:
            return M_DD_SETUP;
        default: break;
    }
    return 0;
}

static void setup_back_track(void);
// ---- Load browser: the shared two-level widget (folders -> big-name list) --
static int dd_load_handler(int it_id, int event, void *ev_data){
    if (event == EV_ENTERED_MENU){
        char t[32];
        if (dd.ndecks == 1 && s_load_deck == 0) snprintf(t, sizeof(t), "Load track");
        else snprintf(t, sizeof(t), "Load -> deck %d", s_load_deck + 1);
        sample_browser_enter(true, t, dd.d[s_load_deck].track);
        return 0;
    }
    int r = sample_browser_event(event);
    if (r == 1) dualdeck_load_track(s_load_deck, (char*)sample_browser_selected());
    if (r == 1 || r == 2){
        if (s_load_ret == M_DD_SETUP) setup_back_track();   // the row that opened it
        return s_load_ret;
    }
    return 0;
}

// ---- Setup (shared setup-menu framework) ----
// TOGGLE = small cycle-on-press option set; RANGE = press [ ] edit + turn (the
// wide Clock Src CV list + the ppb list); ACTION = press opens a sub-page.
// ONE row table, TWO row lists: the merged engine shows each machine the rows
// that mean something to it. Row ids, not positions, so a list can be reordered.
enum { R_TRACK, R_BSIDE, R_TRACK_B, R_SYNC, R_CLKSRC, R_CLK, R_TAKE, R_LLEN, R_LREL, R_TLOOP, R_LAYOUT,
       R_KNOBS, R_FLOCK, R_FEEL_A, R_FEEL_B, R_BPM, R_GRID, R_ANALYZE, R_AUTOBPM,
       R_CVMAP, R_N };
static const setup_item_t k_row[R_N] = {
    [R_TRACK]   = {"Track",        ST_ACTION},
    [R_BSIDE]   = {"Deck 2",       ST_TOGGLE},
    [R_TRACK_B] = {"Track 2",      ST_ACTION},
    [R_SYNC]    = {"Sync",         ST_TOGGLE},
    [R_CLKSRC]  = {"Clock Src",    ST_RANGE},
    [R_CLK]     = {"Clock",        ST_RANGE},
    [R_TAKE]    = {"Takeover",     ST_TOGGLE},
    [R_LLEN]    = {"Loop Len",     ST_TOGGLE},
    [R_LREL]    = {"Loop Release", ST_TOGGLE},
    [R_TLOOP]   = {"Track Loop",   ST_TOGGLE},
    [R_LAYOUT]  = {"Layout",       ST_TOGGLE},
    [R_KNOBS]   = {"Knobs",        ST_TOGGLE},
    [R_FLOCK]   = {"Fader Lock",   ST_TOGGLE},
    [R_FEEL_A]  = {"Feel",         ST_TOGGLE},
    [R_FEEL_B]  = {"Feel 2",       ST_TOGGLE},
    [R_BPM]     = {"BPM",          ST_RANGE},
    [R_GRID]    = {"Grid Nudge",   ST_RANGE},
    [R_ANALYZE] = {"Analyze",      ST_ACTION},
    [R_AUTOBPM] = {"Auto BPM",     ST_TOGGLE},
    [R_CVMAP]   = {"CV Matrix",    ST_ACTION},
};
// ONE PAGE whose rows follow what is on B (12-24). "Deck 2" is the second row and everything that comes and
// goes sits below it, so choosing a B never moves the row under the cursor.
static setup_item_t s_items[R_N];
static uint8_t s_rows[R_N];
static int s_rows_b = -1;               // the B the rows were built for
static bool s_b_nomem;                  // the last ask for a track deck found no memory
static setup_menu_t dd_setup;
static void rows_build(void);
static int b_want(void){ return dd.b_req ? dd.b_req - 1 : dd.bsrc; }
static void rows_build(void){
    const int b = b_want();
    int n = 0;
    s_rows[n++] = R_TRACK;
    s_rows[n++] = R_BSIDE;
    if (b == DD_B_TRACK) s_rows[n++] = R_TRACK_B;
    s_rows[n++] = R_SYNC;                              // deck 1 only: deck 2 always follows the clock
    s_rows[n++] = R_CLKSRC; s_rows[n++] = R_CLK;
    s_rows[n++] = R_LLEN; s_rows[n++] = R_LREL; s_rows[n++] = R_TLOOP;
    s_rows[n++] = R_FEEL_A;
    if (b == DD_B_TRACK) s_rows[n++] = R_FEEL_B;
    s_rows[n++] = R_BPM; s_rows[n++] = R_GRID; s_rows[n++] = R_ANALYZE; s_rows[n++] = R_AUTOBPM;
    if (b != DD_B_NONE) { s_rows[n++] = R_TAKE; s_rows[n++] = R_LAYOUT; s_rows[n++] = R_KNOBS; s_rows[n++] = R_FLOCK; }
    s_rows[n++] = R_CVMAP;
    for (int k = 0; k < n; k++) s_items[k] = k_row[s_rows[k]];
    if (b != DD_B_NONE) for (int k = 0; k < n; k++) {
        if (s_rows[k] == R_TRACK) s_items[k].label = "Track 1";
        if (s_rows[k] == R_FEEL_A) s_items[k].label = "Feel 1";
    }
    dd_setup.n = n;
    s_rows_b = b;
}

static int s_stamp_wait[2];             // slow ticks until a hand-edited BPM / grid is written to the card
static const char *feel_str(float f){ return f == 0.5f ? "x0.5" : f == 2.0f ? "x2" : "x1"; }

static void setup_value_str(int i, char *v, size_t n){
    dd_deck_t *fv = &dd.d[dd.focus & 1];
    // BPM / Grid / Analyze act on the SELECTED deck; with two, say which
    const char *pf = (dd.bsrc == DD_B_TRACK) ? (dd.focus ? "2: " : "1: ") : "";
    switch(s_rows[i]){
        case R_TRACK: snprintf(v, n, "%s", dd.d[0].track[0] ? dd.d[0].track : "(none)"); break;
        case R_BSIDE:
            if (s_b_nomem) snprintf(v, n, "no memory");
            else snprintf(v, n, "%s", b_want() == DD_B_TRACK ? "track" : b_want() == DD_B_LINE ? "line input" : "none");
            break;
        case R_TRACK_B: snprintf(v, n, "%s", dd.d[1].track[0] ? dd.d[1].track : "(none)"); break;
        case R_SYNC:  snprintf(v, n, "%s", dd.sync ? "ON" : "OFF"); break;
        case R_CLKSRC: snprintf(v, n, "%s", clock_source_name(clock_core_src())); break;   // core clock
        case R_CLK: snprintf(v, n, "%s", clock_ui_ppq_name()); break;
        case R_TAKE:                     // -1 = the fader never moves itself
            if (dd.fade_beats < 0) snprintf(v, n, "off");
            else if (dd.fade_beats == 0) snprintf(v, n, "cut");
            else snprintf(v, n, "%d beats", dd.fade_beats);
            break;
        case R_LLEN: {                  // QUARTER-beats: 1/4 .. 256
            char b[8];
            dd_fmt_beats(dd.loop_len_beats, b, sizeof(b));
            snprintf(v, n, "%s beat%s", b, dd.loop_len_beats == 4 ? "" : "s");
            break;
        }
        case R_LREL: snprintf(v, n, "%s", dd.loop_freeze ? "stays" : "catches up"); break;
        case R_TLOOP: snprintf(v, n, "%s", dd.tloop ? "ON" : "OFF"); break;
        case R_LAYOUT: snprintf(v, n, "%s", dd.layout == DD_LAY_V ? "stacked" : "side by side"); break;
        case R_KNOBS:
            snprintf(v, n, "%s", dd.knob_mode == DD_KNOB_CTX ? "contextual" : "fixed");
            break;
        case R_FLOCK: snprintf(v, n, "%s", dd.fader_lock ? "on" : "off"); break;
        case R_FEEL_A: snprintf(v, n, "%s", feel_str(dd.d[0].feel)); break;
        case R_FEEL_B: snprintf(v, n, "%s", feel_str(dd.d[1].feel)); break;
        case R_BPM:
            if (fv->track_bpm > 0) snprintf(v, n, "%s%.1f", pf, fv->track_bpm);
            else snprintf(v, n, "%s?", pf);
            break;
        case R_GRID: snprintf(v, n, "%s%lu ms", pf, (unsigned long)(fv->grid_offset * 1000 / DD_RATE)); break;
        case R_ANALYZE:
            if (dd.an_running) snprintf(v, n, "%d: %d%%", dd.an_deck + 1, dd.an_progress);
            else if (!fv->track[0]) snprintf(v, n, "no track");
            else if (fv->playing) snprintf(v, n, "stop first");
            else if (dd.an_last == 1) snprintf(v, n, "%.1f bpm", dd.an_bpm);
            else if (dd.an_last == 2) snprintf(v, n, "FAILED");
            else snprintf(v, n, "%spress", pf);
            break;
        case R_AUTOBPM: snprintf(v, n, "%s", dd.auto_an ? "ON" : "OFF"); break;
        case R_CVMAP:      // contextual mode overrides the map it would show
            snprintf(v, n, "%s", (dd.ndecks == 2 && dd.knob_mode == DD_KNOB_CTX) ? "(overridden)" : "...");
            break;
        default: v[0] = 0;
    }
}

// none > track > line input (Arlo 12-25; the stored values keep their meaning). Setup row and header chip.
static void bside_step(int dir){
    static const int k_ord[3] = { DD_B_NONE, DD_B_TRACK, DD_B_LINE };
    int at = 0;
    for (int k = 0; k < 3; k++) if (k_ord[k] == b_want()) at = k;
    s_b_nomem = false;
    if (!dualdeck_set_b(k_ord[(at + (dir > 0 ? 1 : 2)) % 3])) { s_b_nomem = true; return; }
    rows_build();
}
static void feel_step(int d, int dir){
    float f = dd.d[d].feel;
    f = (dir > 0) ? (f == 0.5f ? 1.0f : 2.0f) : (f == 2.0f ? 1.0f : 0.5f);
    dualdeck_set_feel(d, f);
}

static void setup_adj(int i, int dir){
    dd_deck_t *fv = &dd.d[dd.focus & 1];
    switch(s_rows[i]){
        case R_SYNC: dd.sync = !dd.sync; break;
        case R_BSIDE: bside_step(dir); break;
        case R_CLKSRC:
            clock_ui_cycle_src(dir);   // the CORE clock's source (write-through, wakes the ear on AUDIO)
            break;
        case R_CLK:
            clock_ui_cycle_ppq(dir);   // core clock pulses-per-beat
            break;
        case R_TAKE: {
            static const int steps[5] = {-1, 0, 1, 4, 8};   // off, cut, N beats
            int k = 0;
            for (int s = 0; s < 5; s++) if (steps[s] == dd.fade_beats) k = s;
            k = (k + (dir > 0 ? 1 : 4)) % 5;
            dd.fade_beats = steps[k];
            break;
        }
        case R_LLEN: {
            int k = 4;                      // default 1 beat (4 quarters)
            for (int s = 0; s < DD_LOOP_STEPS; s++)
                if (dd_loop_q[s] == dd.loop_len_beats) k = s;
            k = (k + (dir > 0 ? 1 : DD_LOOP_STEPS - 1)) % DD_LOOP_STEPS;
            dd.loop_len_beats = dd_loop_q[k];   // next engage uses it
            break;
        }
        case R_LREL: dd.loop_freeze = !dd.loop_freeze; break;
        case R_TLOOP: dd.tloop = !dd.tloop; break;
        case R_LAYOUT:
            dd.layout = (dd.layout == DD_LAY_V) ? DD_LAY_H : DD_LAY_V;
            break;
        case R_KNOBS:
            dd.knob_mode = (dd.knob_mode == DD_KNOB_CTX) ? DD_KNOB_FIXED : DD_KNOB_CTX;
            break;
        case R_FLOCK: dd.fader_lock = !dd.fader_lock; break;
        case R_FEEL_A: feel_step(0, dir); break;
        case R_FEEL_B: feel_step(1, dir); break;
        case R_BPM: {
            if (!fv->track[0]) break;
            float b = fv->track_bpm > 0 ? fv->track_bpm : 120.0f;
            b += dir * 0.5f;
            if (b < 40) b = 40;
            if (b > 240) b = 240;
            fv->track_bpm = b;
            fv->bpm_raw = b / (fv->feel > 0 ? fv->feel : 1.0f);
            s_stamp_wait[dd.focus & 1] = 3;      // kept in the track's sidecar once the edit rests
            break;
        }
        case R_GRID: {
            if (!fv->track[0]) break;
            // the grid repeats every beat: nudge WITHIN one beat (it had no upper
            // limit, and the readout ran off the row). 2 ms steps: 10 was coarser
            // than what the nudge is for.
            int32_t beat = (fv->track_bpm > 20.0f) ? (int32_t)(60.0f * DD_RATE / fv->track_bpm) : DD_RATE;
            int32_t g = (int32_t)fv->grid_offset + dir * (DD_RATE / 500);
            while (g < 0) g += beat;
            while (g >= beat) g -= beat;
            fv->grid_offset = (uint32_t)g;
            s_stamp_wait[dd.focus & 1] = 3;
            break;
        }
        case R_AUTOBPM: dd.auto_an = !dd.auto_an; break;
        default: break;
    }
}

static int dd_setup_action(int i){
    switch(s_rows[i]){
        case R_TRACK:   s_load_ret = M_DD_SETUP; s_load_deck = 0; return M_DD_LOAD;
        case R_TRACK_B: s_load_ret = M_DD_SETUP; s_load_deck = 1; return M_DD_LOAD;
        case R_ANALYZE: dualdeck_analyze(dd.focus); return 0;      // fire, stay
        case R_CVMAP:   return M_DD_CV;                            // its own page (drums idiom)
        default: return 0;
    }
}

static setup_menu_t dd_setup = {
    .items       = s_items,
    .n           = 0,
    .title       = "Deck Setup",
    .aff_label   = "Machine",
    .aff_target  = M_MORE,
    .live_target = M_DD_LIVE,
    .render      = setup_value_str,
    .adjust      = setup_adj,
    .action      = dd_setup_action,
};

static void setup_back_to(int row_id){
    for (int k = 0; k < dd_setup.n; k++) if (s_rows[k] == row_id) setup_menu_enter_at(&dd_setup, k);
}

static void setup_back_track(void){ setup_back_to(s_load_deck ? R_TRACK_B : R_TRACK); }

// every slow tick, on any page: write a rested BPM / grid edit to the sidecar
void dualdeck_ambient(void){
    // B changed from somewhere other than its own row (a preset, the web page): the row list follows
    if (b_want() != s_rows_b) { rows_build(); if (dd_setup.pos >= dd_setup.n) dd_setup.pos = 0; }
    for (int d = 0; d < 2; d++)
        if (s_stamp_wait[d] > 0 && --s_stamp_wait[d] == 0) dualdeck_stamp_save(d);
}

static int dd_setup_handler(int it_id, int event, void *ev_data){
    (void)it_id; (void)ev_data;
    // B changed from somewhere else (a preset, the web page): the rows follow before the page handles anything
    if (b_want() != s_rows_b) { rows_build(); if (dd_setup.pos >= dd_setup.n) dd_setup.pos = 0; }
    return setup_menu_event(&dd_setup, event);
}

// ---- registration ---------------------------------------------------------
// ---- CV MATRIX. Was a bespoke CV Map page with its own storage keys and its own
// amber/red warnings; it is the shared widget now, so DoubleDecker's assignments
// show up in the web matrix and on the panel like every other machine's. The red
// "on the CLOCK channel" mark is cvmtx's skip_src, and the amber "borrowed while
// looping" is simply two rows sharing a channel, which the grid shows directly.
static int dd_cv_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    int r = cvmtx_menu_event(dd.mx, event, "Deck CV Matrix", M_DD_SETUP, M_DD_LIVE);
    if (r == M_DD_SETUP) setup_back_to(R_CVMAP);      // back on the row that opened it
    return r;
}

static void dd_register(void *menusys){
    menusys_t *_ms = (menusys_t *)menusys;
    s_b_nomem = false;
    rows_build();                        // pages are rebuilt on every machine switch
    s_load_ret = M_DD_LIVE;
    s_load_deck = 0;
    menusys_new_item(_ms, M_DD_LIVE);
    menusys_item_set_default_cb(_ms, M_DD_LIVE, dd_live_handler);
    menusys_new_item(_ms, M_DD_SETUP);
    menusys_item_set_default_cb(_ms, M_DD_SETUP, dd_setup_handler);
    menusys_new_item(_ms, M_DD_LOAD);
    menusys_item_set_default_cb(_ms, M_DD_LOAD, dd_load_handler);
    menusys_new_item(_ms, M_DD_CV);
    menusys_item_set_default_cb(_ms, M_DD_CV, dd_cv_handler);
}

static const char *const dd_main_items[] = {"Live", "Setup"};
static const int dd_main_targets[] = {M_DD_LIVE, M_DD_SETUP};

const machine_ui_t deck1_menu_ui = {
    .main_items = dd_main_items,
    .main_targets = dd_main_targets,
    .n_main = 2,
    .register_pages = dd_register,
    .ambient = dualdeck_ambient,
    .boot_target = M_DD_LIVE,
    .setup = &dd_setup,
    .caps = MC_CLOCK | MC_MATRIX,
};
