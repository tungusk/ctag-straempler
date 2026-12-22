// Tracker UI — Live (title, format, position, transport bar), Setup
// (file/loop/sound/sync/clock), and the module browser. Change-driven redraws
// only (full-region repaints every tick strobe the screen). Cloned from the
// deck's menu patterns.
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include <esp_http_server.h>
#include "menusys.h"
#include "menu_types.h"
#include "menutft.h"
#include "ui_events.h"
#include "tft.h"
#include "tftspi.h"
#include "machine.h"
#include "cvmtx.h"
#include "clock.h"
#include "beatlisten.h"
#include "menu_config.h"
#include "audio.h"
#include "setup_menu.h"
#include "tracker_priv.h"
#include "clock_ui.h"
#include "knobstrip.h"
#include "btnline.h"
#include "ui_call.h"

static char (*s_mods)[TRK_NAME_LEN] = NULL;
static int  s_n_mods = 0, s_mod_idx = 0;
static int  s_load_ret = M_TRACKER_SETUP;

static void refresh_mods(void){
    s_n_mods = tracker_list_modules(&s_mods);
    s_mod_idx = 0;
    for (int i = 0; i < s_n_mods; i++)
        if (strcmp(s_mods[i], trk.file) == 0) { s_mod_idx = i; break; }
}

// ---- Live -------------------------------------------------------------------
// Live layout (320x240, 12-21): header (name of the machine, module type), big title, one status line, THE
// SCROLL (the rows around the one that is sounding, a cell a channel, coloured by instrument, with the note's
// name where there is room), CHANNEL METERS under its columns, the shared button line and knob strip. Above
// the scroll, THE SONG MAP: the order list as blocks, the playhead and the loop's window (Arlo 12-21: "the h bar
// is important for the looper"). With Info Text on, the sample-name panel takes the scroll's place.
#define HDR_Y    4
#define TITLE_Y  22
#define STAT_Y   52
#define MAP_X    8
#define MAP_W    (_width - 16)
#define MAP_Y    70
#define MAP_H    14
#define MAP_HEAD 3
#define LOOP_MIN_W 6         // a 4-step loop in a 1000-step song is ~1px: floor it
#define VIS_X    8
#define VIS_W    (_width - 16)
#define VIS_Y    87
#define VIS_H    88           // eight rows of note names, or twenty-two of plain blocks
#define VIS_MAXR 22
#define MET_Y    (VIS_Y + VIS_H + 2)
#define MET_H    3            // (the channel meters stood here; Arlo 12-21: "do hide the level meters". Now: the
                              //  mark under the channel K5 picked to play over)
#define BODY_Y   VIS_Y       // the sample-name panel (Info Text): in place of the scroll and the meters
#define BODY_BOT (MET_Y + MET_H)
#define STRIP_Y  (_height - KSTRIP_H)
static char s_type[48] = "", s_stat[48] = "";
// Redraw-speed discipline (2026-09-09): a FULL redraw clears the screen once;
// the per-element clears below are skipped then.
static bool s_skip_clear = false;
#define CLEAR_RECT(x, y, w, h) do { if (!s_skip_clear) TFT_fillRect((x), (y), (w), (h), TFT_BLACK); } while (0)
static char s_title[TRK_TITLE_LEN] = "";
static char s_body_sig[32] = "";
static int  s_body_top = -999;
static kstrip_t s_ks;

// full-saturation colour off the hue wheel (the house palette, Arlo 12-11), at brightness v. The callers keep
// to yellow .. violet (45 .. 305): red is the recording colour and stays out of a player's screen.
static color_t hue_col(int h, int v){
    h %= 360; if (h < 0) h += 360;
    const int f = (h % 60) * v / 60;
    switch (h / 60){
        case 0:  return (color_t){v, f, 0};
        case 1:  return (color_t){v - f, v, 0};
        case 2:  return (color_t){0, v, f};
        case 3:  return (color_t){0, v - f, v};
        case 4:  return (color_t){f, 0, v};
        default: return (color_t){v, 0, v - f};
    }
}

// the row that is SOUNDING, as an absolute step of the song (-1: nothing to show)
static int now_step(void){
    int o, r;
    if (!trk.n_orders || !trk.total_steps) return -1;
    if (!trk_vis_now(&o, &r)) { o = trk.cur_pos; r = trk.cur_row; }
    if (o < 0 || o >= trk.n_orders) return -1;
    uint32_t st = trk.order_step0[o] + (uint32_t)r;
    if (st >= trk.total_steps) st = trk.total_steps - 1;
    return (int)st;
}
static int order_of(uint32_t st){
    int lo = 0, hi = trk.n_orders - 1;
    while (lo < hi){ const int m = (lo + hi + 1) / 2; if (trk.order_step0[m] <= st) lo = m; else hi = m - 1; }
    return lo;
}

// ---- THE SONG MAP. Each order is a block as wide as its rows, in its pattern's shade, so a repeated pattern
// reads as the same block coming back. While a loop is on, everything outside the window goes dim.
static int s_map_head = -1, s_map_sig = -1;
static int map_x_of(uint32_t st){ return MAP_X + 1 + (int)((uint64_t)st * (MAP_W - 2) / (trk.total_steps ? trk.total_steps : 1)); }
static void loop_px(int *pa, int *pb){
    int a = MAP_X + 1 + trk.loop_a_pm * (MAP_W - 2) / 1000, b = MAP_X + 1 + trk.loop_b_pm * (MAP_W - 2) / 1000;
    if (b < a + LOOP_MIN_W) b = a + LOOP_MIN_W;
    const int lim = MAP_X + MAP_W - 1;
    if (b > lim) { b = lim; if (a > b - LOOP_MIN_W) a = b - LOOP_MIN_W; }
    *pa = a; *pb = b;
}
static void map_paint(int sx, int sw){
    int ex = sx + sw;
    if (sx < MAP_X + 1) sx = MAP_X + 1;
    if (ex > MAP_X + MAP_W - 1) ex = MAP_X + MAP_W - 1;
    if (ex <= sx) return;
    const int iy = MAP_Y + 1, ih = MAP_H - 2;
    if (!trk.n_orders || !trk.total_steps){ TFT_fillRect(sx, iy, ex - sx, ih, (color_t){16, 18, 26}); return; }
    int la = -1, lb = -1;
    if (trk.loop_engage) loop_px(&la, &lb);
    // THE COLOUR IS THE TRANSPORT (Arlo 12-21: "red would mean recording. convention is red=rec, green=playing,
    // blue=stopped"): green or blue, never a hue of its own. The PATTERN is the shade, six of them, so a repeat
    // still reads as the same block coming back.
    const color_t base = trk.state == TRK_FAIL ? (color_t){120, 124, 136} : trk.playing ? (color_t){70, 215, 115} : (color_t){70, 130, 210};
    static const uint8_t k_shade[6] = { 100, 62, 82, 48, 92, 72 };
    for (int o = 0; o < trk.n_orders; o++){
        if (!trk.order_rows[o]) continue;
        int x0 = map_x_of(trk.order_step0[o]), x1 = map_x_of(trk.order_step0[o] + trk.order_rows[o]);
        if (x1 <= sx) continue;
        if (x0 >= ex) break;
        const int gap = (x1 - x0 >= 4) ? 1 : 0;              // a hairline between blocks that have the room
        // up to three runs: before the window, inside it, after it
        const int cut[4] = { x0, la > x0 && la < x1 ? la : x0, lb > x0 && lb < x1 ? lb : x1, x1 - gap };
        for (int k = 0; k < 3; k++){
            int a = cut[k], b = cut[k + 1];
            if (k == 2 && cut[2] == x1) b = x1 - gap;
            if (a < sx) a = sx;
            if (b > ex) b = ex;
            if (b <= a) continue;
            const bool in = la < 0 || (a >= la && a < lb);
            const int sh = k_shade[trk.order_pat ? trk.order_pat[o] % 6 : 0] * (in ? 4 : 1);          // /400: outside a loop's window, a quarter
            TFT_fillRect(a, iy, b - a, ih, (color_t){base.r * sh / 400, base.g * sh / 400, base.b * sh / 400});
        }
        if (gap && x1 - 1 >= sx && x1 - 1 < ex) TFT_fillRect(x1 - 1, iy, 1, ih, TFT_BLACK);
    }
}
static void draw_map(bool force){
    int la = 0, lb = 0;
    if (trk.loop_engage) loop_px(&la, &lb);
    const int sig = (trk.playing ? 1 : 0) | (trk.loop_engage ? 2 : 0) | (trk.state << 2) | (la << 6) | (lb << 16) | (trk.n_orders << 26);
    if (force || sig != s_map_sig){
        s_map_sig = sig;
        TFT_drawRect(MAP_X, MAP_Y, MAP_W, MAP_H, (color_t){60, 70, 90});
        map_paint(MAP_X + 1, MAP_W - 2);
        s_map_head = -1;
    }
    const int st = now_step();
    if (st < 0) return;
    int x = map_x_of((uint32_t)st);
    if (x > MAP_X + MAP_W - 1 - MAP_HEAD) x = MAP_X + MAP_W - 1 - MAP_HEAD;
    if (x == s_map_head) return;
    if (s_map_head > 0) map_paint(s_map_head, MAP_HEAD);
    TFT_fillRect(x, MAP_Y + 1, MAP_HEAD, MAP_H - 2, (color_t){255, 255, 255});
    s_map_head = x;
}

// ---- THE BLOCK SCROLL and THE METERS. Fifteen rows, the sounding one in the middle on a grey band; a cell is a
// note starting on that channel, its colour the instrument, its brightness the volume. The rows a loop holds are tinted. A meter jumps when its channel starts a note.
static int s_vis_step = -2;
static uint8_t s_vis_wait;
static uint32_t s_vis_line[VIS_MAXR];       // what each line shows now (a hash): a line that would look the same is not redrawn
static const uint8_t *vis_cells(int st, int *row){
    if (st < 0 || (uint32_t)st >= trk.total_steps || !trk.vis || !trk.vis_ch || !trk.order_pat) return NULL;
    const int o = order_of((uint32_t)st), r = st - (int)trk.order_step0[o], p = trk.order_pat[o];
    *row = r;
    if (trk.vis_off[p] == 0xFFFFFFFFu || r >= trk.vis_rows[p]) return NULL;
    return trk.vis + trk.vis_off[p] + (uint32_t)r * (uint32_t)trk.vis_ch * 2;
}
static void draw_scroll(bool force){
    const int nch = trk.vis_ch;
    const int st = now_step();
    if (nch < 1 || st < 0){
        if (force || s_vis_step != -1){ CLEAR_RECT(0, VIS_Y, _width, BODY_BOT - VIS_Y); s_vis_step = -1; }
        return;
    }
    const int cw = VIS_W / nch, w = cw > 2 ? cw - 1 : cw;
    if (s_vis_step < 0) force = true;                   // the first look at a module: everything, meters' floor too
    {   // the channel K5 picked to play over: a mark under its column, green while the voice sounds
        static int s_ovm = -3;
        const int oc = trk.ov_chan, sig = oc < 0 ? -1 : oc * 2 + (trk.ov_sound ? 1 : 0);
        if (force || sig != s_ovm){
            TFT_fillRect(VIS_X, MET_Y, VIS_W, MET_H, TFT_BLACK);
            if (oc >= 0 && oc < nch) TFT_fillRect(VIS_X + oc * cw, MET_Y, w, MET_H, (sig & 1) ? (color_t){70, 215, 115} : (color_t){200, 204, 216});
            s_ovm = sig;
        }
    }
    // THE LINES MOVE AT MOST EVERY THIRD TICK (about eight times a second). A fast IT module steps sixteen rows a
    // second; repainting fifteen busy lines for each cost 12 ms of every 50 on the unit, for a blur nobody reads.
    if (s_vis_wait) s_vis_wait--;
    if (!force && (st == s_vis_step || s_vis_wait)) return;
    s_vis_step = st; s_vis_wait = 2;
    // the loop's window, in steps
    int la = -1, ll = 0;
    if (trk.loop_engage && trk.loop_len > 0 && trk.loop_start_ord >= 0 && trk.loop_start_ord < trk.n_orders){
        la = (int)trk.order_step0[trk.loop_start_ord] + trk.loop_start_row; ll = trk.loop_len;
    }
    // NOTE NAMES where a channel is wide enough for three small letters (Arlo 12-21: "with the width of the channel
    // bars we could probably put smallest letters there"): eight taller rows, black letters on the instrument's
    // colour. Narrower than that, the plain blocks, twenty-two rows.
    Font f0 = cfont;
    TFT_setFont(DEF_SMALL_FONT, NULL);
    const int fh = TFT_getfontheight();
    const bool text = cw >= 22;
    const int rh = text ? VIS_H / 8 : 4, rows = VIS_H / rh, midr = text ? 3 : rows / 2;
    static int8_t s_text = -1;
    if ((int)text != s_text) { s_text = text; force = true; TFT_fillRect(0, VIS_Y, _width, VIS_H, TFT_BLACK); }
    for (int i = 0; i < rows; i++){
        int rs = st + i - midr;
        const bool lp = la >= 0 && rs >= la && rs < la + ll;      // a row of the loop's window
        const int y = VIS_Y + i * rh;
        int row = -1; const uint8_t *c = vis_cells(rs, &row);
        const bool mid = i == midr, in = rs >= 0 && (uint32_t)rs < trk.total_steps;
        {   // most rows are empty, and an empty row scrolling onto an empty row is nothing to draw
            uint32_t h = 2166136261u ^ (uint32_t)(mid ? 1 : 0) ^ (uint32_t)(in ? 2 : 0) ^ (uint32_t)(lp ? 4 : 0);
            if (c) for (int k = 0; k < nch * 2; k++) h = (h ^ c[k]) * 16777619u;
            if (!force && h == s_vis_line[i]) continue;
            s_vis_line[i] = h;
        }
        // the sounding row's band (darker, Arlo 12-21); the rows a loop holds, a faint green just off black
        // (Arlo: "can we subtle highlight looped rows in the scroll")
        const color_t band = mid ? (lp ? (color_t){20, 38, 26} : (color_t){24, 26, 34}) : lp ? (color_t){0, 20, 8} : (color_t){0, 0, 0};
        // (the whole row height: a note name's box is a pixel taller than the cell and left its colour in the gap)
        TFT_fillRect(VIS_X, y, VIS_W, rh, (color_t){0, 0, 0});
        if (mid || lp) TFT_fillRect(VIS_X, y, VIS_W, lp && !text ? rh : rh - 1, band);
        if (!c) continue;
        // THE OLD TRACKER LOOK (Arlo 12-21: "they dont need to be on a colored background to represent a note. i
        // want to make it look like an og tracker"): letters on black. The note in white, the sample number after
        // it (hex, where the column has the room) in that instrument's colour, dim dots for an empty cell. The sounding row is the same, brighter, on its band.
        for (int k = 0; k < nch; k++){
            const int note = c[k * 2], iv = c[k * 2 + 1], x = VIS_X + k * cw;
            if (!text){
                if (iv) TFT_fillRect(x, y, w, rh - 1, hue_col(45 + (iv & 63) * 47 % 260, mid ? 255 : 105 + (iv >> 6) * 40));
                continue;
            }
            _bg = band;
            if (iv && note >= 1 && note <= 120){
                static const char k_nm[12][3] = { "C-", "C#", "D-", "D#", "E-", "F-", "F#", "G-", "G#", "A-", "A#", "B-" };
                char t[5]; snprintf(t, sizeof(t), "%s%d", k_nm[(note - 1) % 12], (note - 1) / 12);
                const int v = mid ? 255 : 150 + (iv >> 6) * 30;
                _fg = (color_t){v, v, v};
                TFT_print(t, x + 1, y + (rh - 1 - fh) / 2);
                if (cw >= 44){
                    snprintf(t, sizeof(t), "%02X", (iv & 63) - 1);
                    _fg = hue_col(45 + (iv & 63) * 47 % 260, mid ? 255 : 190);
                    TFT_print(t, x + 30, y + (rh - 1 - fh) / 2);
                }
            } else if (note == 255){                          // a key-off
                _fg = (color_t){110, 116, 136};
                TFT_print("==", x + 1, y + (rh - 1 - fh) / 2);
            } else {                                          // nothing here: dots (Arlo 12-21)
                _fg = (color_t){70, 76, 96};
                TFT_print("...", x + 1, y + (rh - 1 - fh) / 2);
            }
        }
    }
    _bg = TFT_BLACK;
    cfont = f0;
    // the sounding row's mark, on the right edge
    TFT_fillRect(_width - 6, VIS_Y + midr * rh, 5, rh - 1, (color_t){255, 255, 255});
}

static void draw_title(void){
    if (strcmp(trk.title, s_title) == 0) return;
    strlcpy(s_title, trk.title, sizeof(s_title));
    Font f = cfont;
    TFT_setFont(DEJAVU24_FONT, NULL);
    int bh = TFT_getfontheight();
    _bg = TFT_BLACK; CLEAR_RECT(0, TITLE_Y, _width, bh + 4);
    _fg = TFT_WHITE;
    char nm[24]; snprintf(nm, sizeof(nm), "%.22s", trk.title[0] ? trk.title : "(untitled)");
    TFT_print(nm, 8, TITLE_Y);
    cfont = f;
}

// NUDGE indicator: accumulates detents while the ~800 ms TTL is fresh and
// rides the change-driven status repaint (draw_info compares strings, so the
// prefix appears/expires without any extra draw calls)
static int s_nudge_val = 0;
static uint32_t s_nudge_tick = 0;
static void nudge_note(int dir){
    uint32_t tk = xTaskGetTickCount();
    if (tk - s_nudge_tick >= pdMS_TO_TICKS(800)) s_nudge_val = 0;
    s_nudge_val += dir;
    s_nudge_tick = tk;
}

// header right: the module's type and channel count. Status line: where in the song, and the tempo (the
// EXTERNAL one, tagged EXT, while the module follows a locked clock). Transport and loop are the button line's.
static void draw_info(void){
    TFT_setFont(DEFAULT_FONT, NULL);
    int fh = TFT_getfontheight();
    char ty[48], st[48];
    if (trk.state == TRK_FAIL){
        ty[0] = 0;
        snprintf(st, sizeof(st), "FAIL: %.36s", trk.fail_why);
    } else {
        snprintf(ty, sizeof(ty), "%.19s  %d ch", trk.fmt[0] ? trk.fmt : "(no module)", trk.channels);
        char bs[16];
        if (trk.sync && clock_core()->clk.locked && clock_core()->clk.bpm > 0)
            snprintf(bs, sizeof(bs), "%d bpm EXT", (int)(clock_core()->clk.bpm / TRK_PPB_EFF() + 0.5f));
        else
            snprintf(bs, sizeof(bs), "%d bpm", trk.mod_bpm);
        int o = trk.cur_pos, r = trk.cur_row;
        trk_vis_now(&o, &r);
        if (s_nudge_val != 0 && xTaskGetTickCount() - s_nudge_tick < pdMS_TO_TICKS(800))
            snprintf(st, sizeof(st), "NUDGE %+d   pat %02d/%02d   %s", s_nudge_val, o, trk.num_pat, bs);
        else if (trk.loop_engage)
            snprintf(st, sizeof(st), "pat %02d/%02d   loop @ %02d:%02d   %s", o, trk.num_pat, trk.loop_start_ord, trk.loop_start_row, bs);
        else
            snprintf(st, sizeof(st), "pat %02d/%02d   %s", o, trk.num_pat, bs);
    }
    if (strcmp(ty, s_type) != 0){
        strcpy(s_type, ty);
        _bg = TFT_BLACK; CLEAR_RECT(90, HDR_Y, _width - 90, fh + 2);
        _fg = (color_t){120, 200, 255};
        if (ty[0]) TFT_print(ty, _width - 8 - TFT_getStringWidth(ty), HDR_Y);
    }
    if (strcmp(st, s_stat) != 0){
        strcpy(s_stat, st);
        _bg = TFT_BLACK; CLEAR_RECT(0, STAT_Y, _width, fh + 2);
        _fg = (trk.state == TRK_FAIL) ? BTNLINE_WAIT : (color_t){150, 155, 172};      // (amber: red is recording)
        if (st[0]) TFT_print(st, 8, STAT_Y);
    }
}

// Module "message" panel: the sample/instrument name slots in a small font,
// scrolled by knob7/CV7. Redraws only when scroll position or content changes.
static void draw_body(bool force){
    Font f = cfont;
    TFT_setFont(DEF_SMALL_FONT, NULL);
    int lh = TFT_getfontheight() + 2;
    int rows = (BODY_BOT - BODY_Y) / lh; if (rows < 1) rows = 1;
    int n = trk.n_names;
    int maxtop = n > rows ? n - rows : 0;

    // knob7/CV7 scrolls the list — but only in the TOP HALF of its range (the
    // lower half rests at line 1), and NOT while looping (there CV7 = loop len).
    uint16_t cv[8]; audio_get_cv(cv);
    // hysteresis: the knob must move a real amount (24 counts ~ 0.6 %) before
    // the scroll position is recomputed, so ADC jitter on a row boundary can't
    // flip `top` back and forth and repaint the whole panel every tick
    static int s_scroll_cv = -1000;
    int dcv = (int)cv[6] - s_scroll_cv;
    if (force || dcv > 24 || dcv < -24) s_scroll_cv = cv[6];
    int top = 0;
    if (trk.loop_engage){
        top = s_body_top >= 0 ? s_body_top : 0;   // hold position while looping
    } else if (maxtop > 0 && s_scroll_cv > 2048){
        top = (int)((int64_t)(s_scroll_cv - 2048) * maxtop / (4095 - 2048));
        if (top < 0) top = 0;
        if (top > maxtop) top = maxtop;
    }
    char sig[32]; snprintf(sig, sizeof(sig), "N%d.%d:%.10s", n, top, n ? trk.names[0] : "");
    if (!force && top == s_body_top && strcmp(sig, s_body_sig) == 0){ cfont = f; return; }
    s_body_top = top; strlcpy(s_body_sig, sig, sizeof(s_body_sig));
    _bg = TFT_BLACK; CLEAR_RECT(0, BODY_Y, _width, BODY_BOT - BODY_Y);
    int y = BODY_Y;
    for (int i = 0; i < rows && top + i < n; i++){
        int has = trk.names[top + i][0] != 0;
        _fg = has ? (color_t){205, 205, 205} : (color_t){60, 60, 60};
        char ln[40]; snprintf(ln, sizeof(ln), "%2d %.30s", top + i + 1,
                              has ? trk.names[top + i] : "-");
        TFT_print(ln, 8, y); y += lh;
    }
    cfont = f;
}

// the scroll and the meters, or (Info Text on) the sample names in their place
static int s_mid_mode = -1;
static void draw_mid(bool force){
    const int mode = trk.show_text ? 1 : 0;
    if (mode != s_mid_mode){
        s_mid_mode = mode; force = true;
        CLEAR_RECT(0, VIS_Y, _width, BODY_BOT - VIS_Y);
        s_body_sig[0] = 0; s_body_top = -999;
    }
    if (mode) draw_body(force); else draw_scroll(force);
}

static const char *s_mlabel_short(int d){ static const char *n[TRKM_N] = {"LoopPos","Filter","LoopLen","Reso","Speed","Chan"}; return n[d]; }
// K5..K8 by what the CV matrix gives them (defaults: K6 window, K7 length, K8 filter)
static void draw_knobs(void){
    kstrip_cell_t c[KSTRIP_N];
    uint16_t cv[8]; audio_get_cv(cv);
    const int clk = clock_core_src();
    memset(c, 0, sizeof(c));
    for (int k = 0; k < KSTRIP_N; k++){
        const int ch = 4 + k;
        if (ch == clk) continue;                           // that knob is the clock input
        // (v01 in steps of 1/32: a raw knob's noise repainted the cell every other tick)
        c[k].knob01 = (float)cv[ch] / 4095.0f; c[k].v01 = (float)(cv[ch] >> 7) / 31.0f; c[k].live = true;
        if (cvmtx_src(&trk.mtx, TRKM_CHAN) == ch){
            const int oc = trk.ov_chan, nch = trk.channels > TRK_VIS_CH ? TRK_VIS_CH : trk.channels;
            snprintf(c[k].label, sizeof(c[k].label), "Chan");
            if (oc < 0) snprintf(c[k].val, sizeof(c[k].val), "off"); else snprintf(c[k].val, sizeof(c[k].val), "%d", (oc + 1) % 100);
            c[k].v01 = nch > 0 ? (float)(oc + 1) / (float)nch : 0.0f;
        } else if (cvmtx_src(&trk.mtx, TRKM_SPEED) == ch){
            const float m = trk.speed_mult;
            snprintf(c[k].label, sizeof(c[k].label), "Speed");
            if (m == 0.5f || m == 1.0f || m == 2.0f) snprintf(c[k].val, sizeof(c[k].val), "%s", m == 0.5f ? "x0.5" : m == 2.0f ? "x2" : "x1");
            else snprintf(c[k].val, sizeof(c[k].val), "%.2f", m);
            c[k].v01 = (float)trk.speed_cv / 4095.0f;
        } else if (cvmtx_src(&trk.mtx, TRKM_LPOS) == ch){
            snprintf(c[k].label, sizeof(c[k].label), "Pos");
            if (trk.loop_engage) snprintf(c[k].val, sizeof(c[k].val), "%02d:%02d", trk.loop_start_ord, trk.loop_start_row);
            else snprintf(c[k].val, sizeof(c[k].val), "-");
        } else if (cvmtx_src(&trk.mtx, TRKM_LLEN) == ch){
            snprintf(c[k].label, sizeof(c[k].label), "Length");
            if (trk.retrig_div > 0) snprintf(c[k].val, sizeof(c[k].val), "1/%d", trk.retrig_div);
            else snprintf(c[k].val, sizeof(c[k].val), "%d", trk.loop_len);
        } else if (cvmtx_src(&trk.mtx, TRKM_FILT) == ch){
            snprintf(c[k].label, sizeof(c[k].label), "Filter");
            snprintf(c[k].val, sizeof(c[k].val), "%s", trk.flt_mode == 1 ? "low" : trk.flt_mode == 2 ? "high" : "off");
            c[k].v01 = (float)trk.filt_cv / 4095.0f;
        } else if (cvmtx_src(&trk.mtx, TRKM_RESO) == ch){
            snprintf(c[k].label, sizeof(c[k].label), "Reso");
            snprintf(c[k].val, sizeof(c[k].val), "%d", trk.flt_res_cv * 100 / 4095);
            c[k].v01 = (float)trk.flt_res_cv / 4095.0f;
        }
    }
    kstrip_draw(&s_ks, STRIP_Y, c, (color_t){40, 200, 90});
    {   // MOCK: the CV row. CV1 = the play-over voice's pitch, CV4 = the clock when it is the source, the rest bare
        kstrip_cv_t v[KSTRIP_N]; memset(v, 0, sizeof(v));
        for (int k = 0; k < KSTRIP_N; k++){
            const int mv = ((int)cv[k] - 877) * 100 / 588;            // hundredths of a volt above the jack's idle
            v[k].v01 = (float)(cv[k] >> 5) / 127.0f;
            snprintf(v[k].val, sizeof(v[k].val), "%s%d.%dV", mv < 0 ? "-" : "+", abs(mv) / 100, abs(mv) % 100 / 10);
            for (int d = 0; d < TRKM_N; d++) if (cvmtx_src(&trk.mtx, d) == k) snprintf(v[k].label, sizeof(v[k].label), "%.7s", s_mlabel_short(d));
        }
        if (trk.ov_chan >= 0){
            int semis = ((int)cv[0] - 877 + 24) / 49; if (semis < 0) semis = 0; if (semis > 60) semis = 60;
            snprintf(v[0].label, sizeof(v[0].label), "Pitch"); snprintf(v[0].val, sizeof(v[0].val), "+%d", semis);
            v[0].v01 = (float)semis / 60.0f;
        }
        if (clk == 3){ snprintf(v[3].label, sizeof(v[3].label), "Clock"); snprintf(v[3].val, sizeof(v[3].val), "%d", (int)(clock_core()->clk.bpm + 0.5f)); }
        kstrip_draw_cv(&s_ks, STRIP_Y, v, (color_t){40, 200, 90});
    }
    _bg = TFT_BLACK;
}

// the two buttons, as on Tape, Groove and the decks: what a press does now, what a hold does only while held
static void btn_line(bool force){
    char a[16], b[20], r[12] = "";
    color_t ca = BTNLINE_PLAIN, cb = BTNLINE_PLAIN, cr = BTNLINE_PLAIN;
    bool badge = false;
    const uint8_t held = trk.tr_held;
    if (trk.state == TRK_LOADING)      { snprintf(a, sizeof(a), "LOADING"); ca = BTNLINE_WAIT; }
    else if (trk.state != TRK_READY)   { snprintf(a, sizeof(a), "NO MODULE"); }
    else if (trk.ov_chan >= 0)         { snprintf(a, sizeof(a), "TRIG %d", (trk.ov_chan + 1) % 100); if (trk.ov_sound) ca = BTNLINE_PLAY; }
    else if (held & 1)                 { snprintf(a, sizeof(a), "let go: TOP"); ca = BTNLINE_WAIT; }
    else if (trk.playing)              { snprintf(a, sizeof(a), "STOP"); ca = BTNLINE_PLAY; }
    else                               { snprintf(a, sizeof(a), "PLAY"); }
    char len[8];
    if (trk.retrig_div > 0) snprintf(len, sizeof(len), "1/%d", trk.retrig_div); else snprintf(len, sizeof(len), "%d", trk.loop_len);
    if (trk.state != TRK_READY)        { snprintf(b, sizeof(b), "-"); }
    else if (trk.loop_engage && (held & 2)) { snprintf(b, sizeof(b), "let go: OUT"); cb = BTNLINE_WAIT; }
    else if (trk.loop_engage)          { snprintf(b, sizeof(b), "%s %s", trk.retrig_div > 0 ? "RETRIG" : "LOOP", len); badge = true; cb = BTNLINE_WAIT; }
    else                               { snprintf(b, sizeof(b), "LOOP %s", len); }
    const bool lk = clock_core()->clk.locked && clock_core_src() != CLK_SRC_OFF;
    if (!trk.sync)  { snprintf(r, sizeof(r), "FREE"); }
    else if (!lk)   { snprintf(r, sizeof(r), "NO CLOCK"); cr = BTNLINE_WAIT; }
    else            { snprintf(r, sizeof(r), "LOCK"); cr = BTNLINE_PLAY; }
    const btnline_t l = { .a = a, .b = b, .r = r, .ca = ca, .cb = cb, .cr = cr, .badge_b = badge };
    // hard against the strip (Arlo 12-21: "more pad than needed between the button hint and the knob lines"):
    // the strip's own top rows are the gap, and the scroll gets the rows the centring spent
    btnline_draw(STRIP_Y - 20, STRIP_Y, &l, force);
    _bg = TFT_BLACK;
}

static void live_full_redraw(void){
    TFT_resetclipwin();
    TFT_fillScreen(TFT_BLACK);
    _bg = TFT_BLACK; _fg = TFT_WHITE;
    TFT_setFont(DEFAULT_FONT, NULL);
    TFT_print("Tracker", 6, HDR_Y);
    s_skip_clear = true;                 // the screen is already black
    s_title[0] = 0; draw_title();
    s_type[0] = 0; s_stat[0] = 0; draw_info();
    draw_map(true);
    s_mid_mode = -1; s_vis_step = -2; draw_mid(true);
    kstrip_reset(&s_ks); kstrip_two_rows(&s_ks, true); draw_knobs();
    btn_line(true);
    s_skip_clear = false;
}

static int tracker_live_handler(int it_id, int event, void *ev_data){
    static int  scrub_target = -1;
    static bool scrub_pending = false, scrub_moved = false;
    switch(event){
        case EV_ENTERED_MENU: live_full_redraw(); break;
        case EV_TIMER_REPEATING_FAST:
        case EV_TIMER_REPEATING_SLOW:
            if (event == EV_TIMER_REPEATING_FAST) ui_fast_tick_request(40);      // the scroll and the meters animate
            draw_title();
            draw_info();
            draw_map(false);
            draw_mid(false);
            draw_knobs();
            btn_line(false);
            // commit a pattern scrub only once the encoder has SETTLED (no new
            // detent for a tick); jumping on every detent mid-scrub is choppy.
            // The engine then applies it on the next beat.
            if (scrub_pending){
                if (scrub_moved) scrub_moved = false;
                else { trk.seek_pos = scrub_target; trk.seek_req = true; scrub_pending = false; }
            }
            if (event == EV_TIMER_REPEATING_SLOW){
                char dbg[48];
                snprintf(dbg, sizeof(dbg), "%c %.6s %dch r%d S%lu",
                         trk.playing ? 'P' : 's', trk.fmt, trk.channels,
                         trk.cur_row, (unsigned long)trk.dbg_starve);
                audio_status_set_voices("tracker", dbg);
            }
            break;
        case EV_SHORT_PRESS:
            // playing over a channel, TR1 is the trigger and the press is play / stop (modules load from Setup)
            if (trk.ov_chan >= 0 && trk.state == TRK_READY) { trk.playing = !trk.playing; break; }
            refresh_mods(); s_load_ret = M_TRACKER_LIVE;
            return M_TRACKER_LOAD;
        // MODAL encoder (house pattern, deck precedent): synced+locked =
        // STEP-NUDGE (whole-pulse row shifts the servo can't pull back out);
        // otherwise the existing pattern scrub. Loop mode keeps its behaviour
        // (CV6 covers position there; a nudge would be undone at re-seat).
        case EV_FWD:
            if (trk.sync && clock_core()->clk.locked && !trk.loop_engage && trk.playing){
                trk.nudge_req++;
                nudge_note(+1);
            } else if (trk.num_pat > 0){
                if (!scrub_pending) scrub_target = trk.cur_pos;
                scrub_target = (scrub_target + 1) % trk.num_pat;
                scrub_pending = true; scrub_moved = true;
            }
            break;
        case EV_BWD:
            if (trk.sync && clock_core()->clk.locked && !trk.loop_engage && trk.playing){
                trk.nudge_req--;
                nudge_note(-1);
            } else if (trk.num_pat > 0){
                if (!scrub_pending) scrub_target = trk.cur_pos;
                scrub_target = (scrub_target + trk.num_pat - 1) % trk.num_pat;
                scrub_pending = true; scrub_moved = true;
            }
            break;
        case EV_LONG_PRESS: return M_TRACKER_SETUP;   // toggle Live -> Setup
        default: break;
    }
    return 0;
}

// ---- Setup (shared setup-menu framework) ------------------------------------
// Module = ACTION (opens the module browser); Loop/Sound/Sync/Clock Src/Info
// Text/Loop Freeze = TOGGLE cycles; Clock (ppb ladder) = RANGE (bidirectional
// turn cycles the core clock ppq ladder).
static const setup_item_t trk_setup_items[] = {
    {"Module",      ST_ACTION},
    {"Loop",        ST_TOGGLE},
    {"Sound",       ST_TOGGLE},
    {"Sync",        ST_TOGGLE},
    {"Clock Src",   ST_TOGGLE},
    {"Clock",       ST_RANGE},
    {"Info Text",   ST_TOGGLE},
    {"Loop Freeze", ST_TOGGLE},
    {"Resonance",   ST_RANGE},    // the filter's (K8); was a knob
    {"CV Matrix",   ST_ACTION},   // -> M_TRACKER_MATRIX
};

static void trk_setup_render(int i, char *v, size_t n){
    switch(i){
        case 0: snprintf(v, n, "%s", trk.file[0] ? trk.file : "(none)"); break;
        case 1: snprintf(v, n, "%s", trk.loop ? "ON" : "OFF"); break;
        case 2: snprintf(v, n, "%s", trk.amiga ? "Amiga" : "Clean"); break;
        case 3: snprintf(v, n, "%s", trk.sync ? "ON" : "OFF"); break;
        case 4: snprintf(v, n, "%s", clock_source_name(clock_core_src())); break;   // core clock
        case 5: snprintf(v, n, "%s", clock_ui_ppq_name()); break;
        case 6: snprintf(v, n, "%s", trk.show_text ? "ON" : "OFF"); break;
        case 7: snprintf(v, n, "%s", trk.loop_freeze ? "ON" : "OFF"); break;
        case 8: snprintf(v, n, "%d%%", (trk.flt_res_cv * 100 + 2047) / 4095); break;
    }
}

static void trk_setup_adj(int i, int dir){
    switch(i){
        case 1: trk.loop = !trk.loop; break;
        case 2: trk.amiga = !trk.amiga; trk.sound_dirty = true; break;
        case 3: trk.sync = !trk.sync; break;
        case 4:
            clock_ui_cycle_src(dir);   // the CORE clock's source (write-through, wakes the ear on AUDIO)
            break;
        case 5: clock_ui_cycle_ppq(dir); break;   // core clock pulses-per-beat
        case 6: trk.show_text = !trk.show_text; break;
        case 7: trk.loop_freeze = !trk.loop_freeze; break;
        case 8: {                                   // 5% steps
            int pc = (trk.flt_res_cv * 100 + 2047) / 4095 + dir * 5;
            pc = pc < 0 ? 0 : pc > 100 ? 100 : pc;
            trk.flt_res_cv = pc * 4095 / 100;
            break;
        }
    }
}

static int tracker_matrix_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    return cvmtx_menu_event(&trk.mtx, event, "Tracker CV Matrix",
                            M_TRACKER_SETUP, M_TRACKER_LIVE);
}

static int trk_setup_action(int i){
    if (i == 9) return M_TRACKER_MATRIX;   // the assignable CV matrix
    if (i == 0){ refresh_mods(); s_load_ret = M_TRACKER_SETUP; return M_TRACKER_LOAD; }
    return 0;
}

static setup_menu_t trk_setup = {
    .items = trk_setup_items, .n = 10, .title = "Tracker Setup",
    .aff_label = "Machine", .aff_target = M_MORE, .live_target = M_TRACKER_LIVE,
    .render = trk_setup_render, .adjust = trk_setup_adj, .action = trk_setup_action,
};

static int tracker_setup_handler(int it_id, int event, void *ev_data){
    (void)it_id; (void)ev_data;
    return setup_menu_event(&trk_setup, event);
}

// ---- Load browser -----------------------------------------------------------
static void load_redraw(void){
    TFT_resetclipwin();
    TFT_fillScreen(TFT_BLACK);
    int fh = TFT_getfontheight();
    _bg = TFT_BLACK; _fg = TFT_LIGHTGREY;
    char h[48];
    snprintf(h, sizeof(h), "Load Module  (%d/%d)", s_n_mods ? s_mod_idx + 1 : 0, s_n_mods);
    TFT_print(h, _width / 2 - TFT_getStringWidth(h) / 2, 4);
    if (!s_n_mods){
        char *m = "no modules in usr/";
        TFT_print(m, _width / 2 - TFT_getStringWidth(m) / 2, _height / 2);
        return;
    }
    int cy = _height / 2;
    Font f = cfont;
    TFT_setFont(DEJAVU24_FONT, NULL);
    int bigfh = TFT_getfontheight();
    _fg = TFT_WHITE;
    char *sel = s_mods[s_mod_idx];
    TFT_print(sel, _width / 2 - TFT_getStringWidth(sel) / 2, cy - bigfh / 2);
    cfont = f;
    _fg = (color_t){110, 110, 110};
    for (int k = 1; k <= 3; k++){
        int up = s_mod_idx - k, dn = s_mod_idx + k;
        int yup = cy - bigfh / 2 - k * (fh + 4) - 4;
        int ydn = cy + bigfh / 2 + (k - 1) * (fh + 4) + 6;
        if (up >= 0){ char *nn = s_mods[up]; TFT_print(nn, _width / 2 - TFT_getStringWidth(nn) / 2, yup); }
        if (dn < s_n_mods){ char *nn = s_mods[dn]; TFT_print(nn, _width / 2 - TFT_getStringWidth(nn) / 2, ydn); }
    }
    _fg = (color_t){90, 90, 90};
    TFT_setFont(DEF_SMALL_FONT, NULL);
    char *hint = "turn:browse  press:load  hold:cancel";
    TFT_print(hint, _width / 2 - TFT_getStringWidth(hint) / 2, _height - TFT_getfontheight() - 1);
    TFT_setFont(DEFAULT_FONT, NULL);
}

static int tracker_load_handler(int it_id, int event, void *ev_data){
    switch(event){
        case EV_ENTERED_MENU: load_redraw(); break;
        case EV_FWD: if (s_n_mods){ s_mod_idx = (s_mod_idx + 1) % s_n_mods; load_redraw(); } break;
        case EV_BWD: if (s_n_mods){ s_mod_idx = (s_mod_idx + s_n_mods - 1) % s_n_mods; load_redraw(); } break;
        case EV_SHORT_PRESS:
            // pressing the already-loaded track just exits (no reload); a
            // different track loads. Either way we leave the browser.
            if (s_n_mods && strcmp(s_mods[s_mod_idx], trk.file) != 0)
                tracker_request_load(s_mods[s_mod_idx]);
            return s_load_ret;
        case EV_LONG_PRESS: return s_load_ret;   // cancel — exit without loading
        default: break;
    }
    return 0;
}

// ---- registration -----------------------------------------------------------
static void tracker_register_pages(void *menusys){
    menusys_t *_ms = (menusys_t *)menusys;
    menusys_new_item(_ms, M_TRACKER_LIVE);  menusys_item_set_default_cb(_ms, M_TRACKER_LIVE, tracker_live_handler);
    menusys_new_item(_ms, M_TRACKER_SETUP); menusys_item_set_default_cb(_ms, M_TRACKER_SETUP, tracker_setup_handler);
    menusys_new_item(_ms, M_TRACKER_LOAD);  menusys_item_set_default_cb(_ms, M_TRACKER_LOAD, tracker_load_handler);
    menusys_new_item(_ms, M_TRACKER_MATRIX); menusys_item_set_default_cb(_ms, M_TRACKER_MATRIX, tracker_matrix_handler);
}

static const char *const tracker_main_items[] = {"Live", "Setup"};
static const int tracker_main_targets[] = {M_TRACKER_LIVE, M_TRACKER_SETUP};

// module upload/list/download/delete now live in the core REST layer
// (rest-api.c, /trk/*) so they work regardless of the active machine.
const machine_ui_t tracker_menu_ui = {
    .main_items = tracker_main_items,
    .main_targets = tracker_main_targets,
    .n_main = 2,
    .register_pages = tracker_register_pages,
    .boot_target = M_TRACKER_LIVE,
    .setup = &trk_setup,
    .caps = MC_CLOCK | MC_MATRIX,
};
