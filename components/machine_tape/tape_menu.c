// Tape UI — one big waveform (the whole tape) with the loop window lit and the
// material outside it dimmed, a beat grid (the take's own beat when stamped,
// else the clock's), a white (red while recording) playhead, a status panel
// (what TR1/TR2 do now, what the four knobs read) and a strip of buttons.
// Encoder: turn walks the strip and the IN / OUT / WIN readouts; press grabs
// the selected one (turn then moves it, grid-snapped, zero-cross without a
// grid) or fires the button; long-press = Setup.
// TR1 = play/stop, TR2 = record / overdub. Everything else lives in Setup.
#include <esp_http_server.h>
#include <stdio.h>
#include <math.h>
#include <ctype.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "menusys.h"
#include "menu_types.h"
#include "menutft.h"
#include "setup_menu.h"
#include "ptab.h"
#include "ui_events.h"
#include "tft.h"
#include "tftspi.h"
#include "esp_heap_caps.h"   // DMA band buffer for the waveform blit
#include "machine.h"
#include "sample_browser.h"
#include "sample_ram.h"
#include "tape_priv.h"
#include "clock_ui.h"
#include "ui_call.h"
#include "disp_lock.h"
#include "btnline.h"

static const color_t WF_DIM   = {70, 70, 80};     // outside the crop
static const color_t CROP_COL = {70, 200, 235};   // crop edge ticks (cyan)
static const color_t GRID_COL = {30, 38, 54};     // beat ticks (dim)
static const color_t BAR_COL  = {58, 76, 104};    // bar lines
static const color_t PH_COL   = {240, 240, 245};
static const color_t REC_COL  = {230, 60, 50};

// ---- geometry ----------------------------------------------------------------
#define W_X 8
#define W_W 300
// big filename up top (like the other machines), then a tall waveform, then a
// static button row along the bottom.
static int w_y(void) { return 47; }              // wave top (below Tape header + big name, + pad)
static int w_h(void) { return 128; }             // waveform height (106 until 12-23: the readout and the trigger words shrank a step, the idle hint went)
static int crop_ry(void) { return 178; }         // crop readout (IN/OUT/beats)
static int strip_y(void) { return 192; }         // edit + FX button row

// on-screen elements the encoder scrolls (turn = move selection, press = act):
// the NAME title (= the Load affordance, upper-left in the wave), the crop points,
// then the edit actions. Pressing a crop point grabs it (turn adjusts, press drops).
// CW scroll order through the loop elements is START > WINDOW > END (Arlo
// 2026-07-25) — the window sits between the two points it slides, so turning
// right walks the loop left-edge, whole-loop, right-edge.
enum { TB_NAME = 0, TB_IN, TB_WIN, TB_OUT, TB_REV, TB_NORM, TB_FADE, TB_CLR,
       TB_FX1, TB_FX2, TB_FX3, TB_ROUTE, TB_N };
static int  s_btn  = 0;               // selected element
static bool s_grab = false;           // a crop point is grabbed -> turn adjusts it
static int  s_cur_slot = 0;           // FX slot the sub-page edits (shared with Setup FX rows)
static int  s_setup_return = -1;      // Setup row (TR_*) to restore on return from a sub-page
// THE SETUP ROWS, in the order they are shown; tape_rows[] below is indexed by
// these, so a row is added, moved or removed in ONE place.
enum { TR_TR1 = 0, TR_PMODE, TR_FEEL, TR_LOCK,                                  // playing
       TR_CLKSRC, TR_BPM, TR_LBEATS, TR_TEMPO,                        // clock and grid
       TR_FX1, TR_FX2, TR_FX3, TR_RESO, TR_DRIVE, TR_LEVEL,           // sound (FX1..FX3 stay together: TR_FX1 + slot)
       TR_RSRC, TR_MON, TR_SCOPE, TR_LVIEW, TR_RMODE, TR_RDEST, TR_OVR, TR_KEEP,          // recording
       TR_CV,                                                         // patching (Fit CV Range is the last row of that page)
       TR_TLEN, TR_CHAN, TR_CLEAR,                                    // the tape itself
       TR_N };
static bool tb_is_crop(int b) { return b >= TB_IN && b <= TB_OUT; }

// The Live button strip is a fixed GRID, sized for growth (Arlo 2026-07-25:
// "we'll be making room for more cells tho, prepare for like two rows of six").
// Cell positions are pinned by this table rather than by scroll order, so a new
// button is one entry here plus its TB_* id — nothing re-flows. -1 = reserved
// space. Row 1 = tape edits, row 2 = the FX chain; the spares sit at the end of
// each row so each group grows into its own gap.
#define STRIP_COLS 4          // bump to 6 when the new cells land
#define STRIP_ROWS 2
static const int8_t strip_cell[STRIP_ROWS][STRIP_COLS] = {
    { TB_REV, TB_NORM, TB_FADE, TB_CLR   },
    { TB_FX1, TB_FX2,  TB_FX3,  TB_ROUTE },
};
static bool tb_is_fx(int b)   { return b >= TB_FX1 && b <= TB_FX3; }
static bool tp_ui_stopped(void) { return !tp.playing && !tp.recording; }

// waveform lit-colour reflects transport state (no box border): red recording,
// green playing, blue stopped.
static color_t wave_lit(void)
{
    if (tp.recording) return (color_t){255, 40, 40};    // saturated red
    if (tp.playing)   return (color_t){30, 235, 80};    // saturated green
    return (color_t){35, 120, 255};                     // saturated blue
}

// Redraw-speed discipline (2026-09-09): a FULL redraw clears the screen once;
// the black per-element clears are skipped then.
static bool s_skip_clear = false;
#define CLEAR_RECT(x, y, w, h) do { if (!s_skip_clear) TFT_fillRect((x), (y), (w), (h), TFT_BLACK); } while (0)

static int s_last_ph = -1;
static int s_last_state = -1;         // last transport state for the border
static unsigned s_sig_head = 0, s_sig_crop = 0, s_sig_name = 0;
static uint32_t s_wave_len = 0;       // len at last wave draw (record growth)

// view spans the RECORDED length (zoom to content), not the full capacity — a
// short take fills the bar instead of being a sliver on a 30 s tape.
// (tape_view_span() lives in tape.c: a take being recorded grows across a span
// that doubles, so it can be drawn as it arrives)
static int frame_x(uint32_t fr)
{
    uint32_t span = tape_view_span();
    if (span == 0) return W_X;
    if (fr > span) fr = span;
    return W_X + (int)((uint64_t)fr * W_W / span);
}

static void fmt_secs(uint32_t fr, char *b, size_t n)
{
    snprintf(b, n, "%.2fs", (float)fr / (float)TP_RATE);
}

// ---- drawing -------------------------------------------------------------------
// The top bar is TWO independently-repainted bands (split 2026-07-25). Row A
// (status) ticks with the playhead ~10x/s; row B (the big filename) is static.
// They used to share one draw_header() that cleared the whole bar, so the name
// was erased and redrawn 10 times a second during playback — that was the
// "flashing filename". Each band now clears only its OWN rows.
#define HDR_A_H 13                                 // row A band: y 0..12 (row B starts at 13)

// the big filename in row B — also the Load affordance
static const char *header_name(char *buf, size_t n)
{
    if (tp.rec_dest == TPD_CARD) return tape_card_last[0] && !tp.recording ? tape_card_last : "Card Record";   // the take just saved, once there is one
    if (tp.len == 0)             return "Blank Tape";
    if (tp.restore_id[0])        return tp.restore_id;
    snprintf(buf, n, "REC-%03d", tp.take_num);
    return buf;
}

// row A: machine name (left) + state/pos/bpm (right), small. Repainted on the
// fast tick — must NOT touch row B's rows.
// Row A's readout is three FIXED-WIDTH fields, right to left: bpm/clock,
// position, state word. Only the position field changes while rolling, so the
// fast tick repaints that one field (~1k px + 8 small glyphs) instead of the
// whole row (4k px + ~25 glyphs, ~7 ms every 300 ms — redraw-speed work
// 2026-09-09). Same reading order as before: "PLAY  12.3/30s   120 CLK".
static void status_fields_x(int *xs, int *xp, int *xb, int *sw, int *pw, int *bw)
{
    // small font is current when called
    *bw = TFT_getStringWidth("999 LOCK");
    *pw = TFT_getStringWidth(tp.rec_dest == TPD_CARD ? "0000.0s" : "00.0/00s");
    *sw = TFT_getStringWidth("STOP");
    const int gap = 10;
    *xb = _width - 6 - *bw;
    *xp = *xb - gap - *pw;
    *xs = *xp - gap - *sw;
}
static void draw_status_fields(bool state_f, bool pos_f)
{
    TFT_setFont(DEF_SMALL_FONT, NULL);
    int xs, xp, xb, sw, pw, bw;
    status_fields_x(&xs, &xp, &xb, &sw, &pw, &bw);
    tape_beat_frames();
    _bg = TFT_BLACK;
    _fg = tp.recording ? REC_COL : tp.playing ? (color_t){40, 200, 90}
        : tp.play_cue ? (color_t){230, 170, 40} : (color_t){140, 145, 160};
    char b[24];
    if (state_f) {
        // CUE = play pressed, waiting for the loop's bar line; LOCK = the loop is
        // being held on the clock (a stamped take with Clock Lock on)
        const char *st = tp.recording ? "REC" : tp.playing ? "PLAY" : tp.play_cue ? "CUE" : "STOP";
        CLEAR_RECT(xs, 0, sw, HDR_A_H);
        TFT_print((char *)st, xs, 2);
        snprintf(b, sizeof(b), "%.0f %s", tp.disp_bpm, tp.locked_now ? "LOCK" : tp.follow_now ? "SYNC" : tp.disp_clk ? "CLK" : "man");
        CLEAR_RECT(xb, 0, bw, HDR_A_H);
        TFT_print(b, _width - 6 - TFT_getStringWidth(b), 2);
    }
    if (pos_f) {
        if (tp.rec_dest == TPD_CARD) snprintf(b, sizeof(b), "%.1fs", (float)tp.pos / TP_RATE);
        else snprintf(b, sizeof(b), "%.1f/%.0fs", (float)tp.pos / TP_RATE, (float)tp.cap / TP_RATE);
        int w = TFT_getStringWidth(b);
        CLEAR_RECT(xp, 0, pw, HDR_A_H);
        TFT_print(b, xp + pw - w, 2);          // right-aligned inside its field
    }
    TFT_setFont(DEFAULT_FONT, NULL);
}

static void draw_header_status(void)
{
    _bg = TFT_BLACK; CLEAR_RECT(0, 0, _width, HDR_A_H);
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _fg = (color_t){150, 155, 172}; TFT_print("Tape", 6, 2);
    int hx = 6 + TFT_getStringWidth("Tape") + 8;
    const char *chn = tp.stereo ? "stereo" : "mono";  // Setup Channels, always in view
    _fg = tp.stereo ? (color_t){110, 190, 215} : (color_t){110, 114, 130}; TFT_print((char *)chn, hx, 2);
    hx += TFT_getStringWidth((char *)chn) + 8;
    if (fabsf(tp.spd_user - 1.0f) > 0.004f) {        // Speed off noon: say how fast the tape runs
        char sp[12]; snprintf(sp, sizeof(sp), "x%.2f", tp.spd_user);
        _fg = (color_t){235, 190, 60}; TFT_print(sp, hx, 2);
        hx += TFT_getStringWidth(sp) + 8;
    }
    if (tp.rec_clip) { _fg = (color_t){255, 70, 60}; TFT_print("CLIP", hx, 2); }   // this take hit the input's ceiling
    draw_status_fields(true, true);
}

// the input meter shares row B (drawn by draw_meter, further down)
// The input meter is hidden (Arlo 12-23: the standing trace shows the level now). 1 brings it back.
#define TAPE_VU 0
#define MT_W  96
#define MT_X  (W_X + W_W - MT_W)
#define MT_Y  25
#define MT_BH 4
static int16_t s_mt_h[2] = { -1, -1 };
// row B: the big filename + saved check + selection box. Repainted only when its
// CONTENT changes (see name_sig), never on the playhead tick.
static void draw_header_name(void)
{
    // clear to the waveform top (not w_y()-2): the selection box needs the extra
    // rows, and anything drawn below the cleared band becomes a STALE line that
    // nothing erases — which is exactly how the thick box left an "underline"
    _bg = TFT_BLACK; CLEAR_RECT(0, HDR_A_H, _width, w_y() - HDR_A_H);
    s_mt_h[0] = s_mt_h[1] = -1;                    // the band was cleared: the meter repaints on its next tick
    char nb[SAMPLE_ID_LEN + 8];
    const char *nm = header_name(nb, sizeof(nb));
    if (nm != nb) strlcpy(nb, nm, sizeof(nb));     // header_name may return a literal
    bool sel = (s_btn == TB_NAME) && tp.rec_dest == TPD_TAPE;
    bool saved = tp.rec_dest == TPD_TAPE ? tp.restore_id[0] != 0 : tape_card_last[0] && !tp.recording;   // (a card take is on the card when it has a name)
    TFT_setFont(DEJAVU24_FONT, NULL);
    // pool ids run to SAMPLE_ID_LEN now: drop a size before trimming, and leave
    // room for the saved-check and the selection outline the width feeds
    int avail = _width - 16 - (saved ? 26 : 12) - (TAPE_VU ? MT_W + 8 : 0);   // the input meter sits right of the name
    if (TFT_getStringWidth(nb) > avail) TFT_setFont(DEFAULT_FONT, NULL);
    menuTFTEllipsize(nb, avail);
    nm = nb;
    int bh = TFT_getfontheight(), nw = TFT_getStringWidth((char *)nm);
    int nx = 8, ny = 16;                           // +1px pad above the title
    // SELECTED = BOLD AND WHITE, otherwise plain and grey; no box (Arlo 12-23). Bold is the name printed again
    // one and two pixels to the right, over itself.
    _fg = sel ? (color_t){245, 247, 250} : (color_t){150, 154, 168};
    TFT_print((char *)nm, nx, ny);
    if (sel) {
        const uint8_t ft = font_transparent; font_transparent = 1;
        TFT_print((char *)nm, nx + 1, ny); TFT_print((char *)nm, nx + 2, ny);
        font_transparent = ft; nw += 2;
    }
    if (saved) {                                   // green check after the name
        int cx = nx + nw + 8, cy = ny + bh / 2; color_t g = {70, 220, 120};
        TFT_drawLine(cx, cy, cx + 4, cy + 5, g);   TFT_drawLine(cx + 1, cy, cx + 5, cy + 5, g);
        TFT_drawLine(cx + 4, cy + 5, cx + 11, cy - 5, g); TFT_drawLine(cx + 5, cy + 5, cx + 12, cy - 5, g);
    }
    TFT_setFont(DEFAULT_FONT, NULL);
}

// changes exactly when row B's pixels would change
static unsigned name_sig(void)
{
    char nb[SAMPLE_ID_LEN + 8];
    const char *nm = header_name(nb, sizeof(nb));
    unsigned h = 2166136261u;
    for (const char *p = nm; *p; p++) h = (h ^ (unsigned char)*p) * 16777619u;
    return h ^ ((s_btn == TB_NAME) ? 2u : 0u)
             ^ (tp.restore_id[0] ? 4u : 0u)
             ^ ((unsigned)tp.rec_dest << 3);
}

static void draw_header(void) { draw_header_status(); draw_header_name(); }

// One waveform column, described: what wave_col() paints for column x. Both
// the single-column painter (playhead erase) and the band rasterizer
// (draw_wave) paint from this, so they cannot disagree pixel for pixel.
typedef struct {
    uint8_t grid;    // 0 none, 1 GRID_COL, 2 BAR_COL (full height + 1 px overshoot)
    uint8_t lit;     // wave colour: 1 = transport colour, 0 = dim
    uint8_t crop;    // crop-edge tick (full height)
    uint8_t box;     // loop box: 0 none, 1 full-height edge, 2 top/bottom 3 px
    int16_t ph;      // wave half-height, 0 = no wave
} wcol_t;

// What every column of one repaint shares: the window, the view span and the
// grid spacing. Worked out ONCE per repaint (it was once per column: 300 times
// the window and the span for a full strip).
typedef struct {
    int h, xi, xo;
    uint32_t ein, eout, span;
    bool stamped; float bf, pxb; long boff;
} wview_t;
static void wave_view(wview_t *v)
{
    v->h = w_h();
    tape_eff_window(&v->ein, &v->eout);
    v->xi = frame_x(v->ein); v->xo = frame_x(v->eout);
    if (v->xo > W_X + W_W - 1) v->xo = W_X + W_W - 1;      // a loop that runs to the end of the view: its edge is the last column (it had no tick)
    v->span = tape_view_span();
    v->stamped = tp.tape_bf > 0.0f;
    v->bf = v->stamped ? tp.tape_bf : (float)tape_beat_frames();
    v->pxb = v->span ? v->bf * (float)W_W / (float)v->span : 0.0f;
    v->boff = (v->stamped && v->bf > 0.0f) ? lroundf((float)tp.in_pt / v->bf + tp.tape_g0) : 0;   // beats into the bar at the loop start
}
static bool wave_col_desc(int x, wcol_t *d, const wview_t *v)
{
    const int h = v->h, xi = v->xi, xo = v->xo;
    const uint32_t ein = v->ein, eout = v->eout;
    memset(d, 0, sizeof(*d));
    if (x < W_X || x >= W_X + W_W) return false;
    // grid tick at this column? A clock-stamped take shows ITS OWN beats and bar
    // lines (the places scrub and Length land on); an unstamped one shows the
    // clock's beat counted from the loop start. Zoomed out, the beat ticks go
    // first, then the bar lines, so the strip never fills with lines.
    if (tp.len) {
        const float bf = v->bf, pxb = v->pxb;
        const uint32_t span = v->span;
        if (bf > 2205.0f && pxb * 4.0f >= 5.0f) {
            long fr = (long)((uint64_t)(x - W_X) * span / W_W);
            long bi = (long)floorf((float)(fr - (long)tp.in_pt) / bf);
            const long boff = v->boff;
            for (int k = 0; k < 2 && !d->grid; k++) {
                float tick = (float)tp.in_pt + (float)(bi + k) * bf;
                if (tick < 0.0f || x != frame_x((uint32_t)(tick + 0.5f))) continue;
                bool bar = (((bi + k + boff) % 4) + 4) % 4 == 0;
                if (bar) d->grid = 2; else if (pxb >= 5.0f) d->grid = 1;
            }
        }
    }
    // column -> frame (via the zoomed view span) -> cap-binned peak index, so the
    // waveform lines up with the crop/playhead (peaks are binned over tp.cap).
    long fr = (long)((uint64_t)(x - W_X) * v->span / W_W);
    int pi = tp.peak_span ? (int)((uint64_t)fr * TP_PEAKS / tp.peak_span) : -1;
    if (pi >= 0 && pi < TP_PEAKS && tp.peaks[pi]) {
        int ph = tp.peaks[pi] * (h / 2 - 2) / 255;
        if (ph < 1) ph = 1;
        // lit region = the crop; but a fresh take has no real crop until punch-out
        // (raw out_pt == in_pt), so while recording light the whole recorded extent
        // so the red state colour shows.
        bool crop_set = tp.out_pt > tp.in_pt;
        bool inside = crop_set ? (fr >= (long)ein && fr < (long)eout)
                               : (tp.recording && fr < (long)tp.len);
        d->ph = (int16_t)ph;
        d->lit = inside ? 1 : 0;
    }
    // always-on crop edge ticks (1px cyan) — the loop's boundaries stay marked
    // even when nothing is selected; the box and draw_crop_sel paint over them
    if (x == xi || x == xo) d->crop = 1;
    // LOOP BOX (Arlo 2026-07-25): a thick outline around the loop area, drawn
    // ONLY while the Window element is selected — WHITE while merely
    // highlighted, GREEN once grabbed, so green always means "turning the
    // encoder moves this". The rest of the time the lit-vs-dim waveform already
    // shows the loop, so the box stays out of the way. Drawn per-column so the
    // playhead erase (which repaints single columns) can't punch holes in the
    // top/bottom edges; kept inside y0..y0+h-1, the band wave_col clears.
    if (s_btn == TB_WIN && x >= xi && x <= xo) {
        const int BOX_T = 3;                        // outline thickness (px)
        d->box = (x < xi + BOX_T || x > xo - BOX_T) ? 1 : 2;
    }
    return true;
}
static color_t wave_box_col(void)   { return s_grab ? (color_t){30, 215, 90} : (color_t){235, 238, 245}; }
static color_t wave_origin_col(void) { return (color_t){200, 206, 218}; }

// one waveform column (also used to erase the playhead)
static void wave_col_v(int x, const wview_t *v)
{
    int y0 = w_y(), h = w_h(), cy = y0 + h / 2, yb = y0 + h - 1;
    wcol_t d;
    if (!wave_col_desc(x, &d, v)) return;
    _bg = TFT_BLACK; TFT_fillRect(x, y0, 1, h, _bg);
    if (d.grid) TFT_drawLine(x, y0, x, yb, d.grid == 2 ? BAR_COL : GRID_COL);   // (to yb: it ran one row below the strip this column clears)
    if (d.ph)   TFT_drawLine(x, cy - d.ph, x, cy + d.ph, d.lit ? wave_lit() : WF_DIM);
    if (d.crop) TFT_drawLine(x, y0, x, yb, CROP_COL);
    if (d.box == 1) TFT_drawLine(x, y0, x, yb, wave_box_col());
    else if (d.box == 2) {
        color_t bc = wave_box_col();
        for (int k = 0; k < 3; k++) { TFT_drawPixel(x, y0 + k, bc, 1); TFT_drawPixel(x, yb - k, bc, 1); }
    }
    TFT_drawPixel(x, cy, wave_origin_col(), 1);   // white origin line (over the wave centre)
}
static void wave_col(int x) { wview_t v; wave_view(&v); wave_col_v(x, &v); }

// The whole strip in one pass: rasterise 6-row bands into a DMA buffer and
// blit each (about 18 transfers) instead of 300 columns x 3-4 transactions.
// Paints exactly what wave_col() paints, in the same priority order. The
// 2 px margins either side of the wave are painted black like the old strip
// clear did. Returns false (nothing drawn) if the buffers can't be had.
static bool draw_wave_blit(void)
{
    const int x0 = W_X - 2, wcols = W_W + 4, y0 = w_y(), h = w_h(), cyr = h / 2;
    const int BAND = 6;
    color_t *buf  = heap_caps_malloc((size_t)wcols * BAND * sizeof(color_t), MALLOC_CAP_DMA);
    wcol_t  *desc = heap_caps_malloc((size_t)wcols * sizeof(wcol_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf || !desc) { free(buf); free(desc); return false; }
    { wview_t v; wave_view(&v);
      for (int c = 0; c < wcols; c++) wave_col_desc(x0 + c, &desc[c], &v); }
    const color_t black = {0, 0, 0}, lit = wave_lit(), dim = WF_DIM, bc = wave_box_col(), org = wave_origin_col();
    for (int r0 = 0; r0 < h; r0 += BAND) {
        int rows = (h - r0 < BAND) ? (h - r0) : BAND;
        for (int r = 0; r < rows; r++) {
            int rr = r0 + r;
            color_t *row = buf + r * wcols;
            for (int c = 0; c < wcols; c++) {
                const wcol_t *d = &desc[c];
                color_t px = black;
                if (d->grid) px = (d->grid == 2) ? BAR_COL : GRID_COL;
                if (d->ph && rr >= cyr - d->ph && rr <= cyr + d->ph) px = d->lit ? lit : dim;
                if (d->crop) px = CROP_COL;
                if (d->box == 1 || (d->box == 2 && (rr < 3 || rr > h - 4))) px = bc;
                if (rr == cyr) px = org;
                row[c] = px;
            }
        }
        // Send, then read the band's first pixels back off the panel. Now and
        // then a band arrives with stale bytes ahead of it (a red or blue bar
        // across a green waveform, 2026-12-15); a band that reads back wrong is
        // sent again. s_rb: -1 untried, 1 this panel reads back, 0 it does not.
        static int8_t s_rb = -1;
        for (int attempt = 0; attempt < 3; attempt++) {
            if (disp_select() != ESP_OK) break;
            send_data(x0, y0 + r0, x0 + wcols - 1, y0 + r0 + rows - 1, (uint32_t)(wcols * rows), buf);
            disp_deselect();
            if (s_rb == 0) break;
            enum { VN = 16 };
            uint8_t rd[VN * 3 + 1];
            if (read_data(x0, y0 + r0, x0 + VN - 1, y0 + r0, VN, rd, 1) != ESP_OK) { s_rb = 0; break; }
            bool same = true;
            for (int i = 0; i < VN && same; i++)
                same = !(((rd[1 + i * 3] ^ buf[i].r) | (rd[2 + i * 3] ^ buf[i].g) | (rd[3 + i * 3] ^ buf[i].b)) & 0xFC);
            if (s_rb < 0) {                       // first band ever: does this panel read back at all?
                if (same) s_rb = 1; else if (attempt == 2) s_rb = 0;
                if (same) break; else continue;
            }
            disp_vfy_n++;
            if (same) break;
            disp_vfy_bad++;
        }
    }
    free(buf); free(desc);
    return true;
}

// bold the selected crop edge so it's obvious which point you're editing
// (extra-bold + green while grabbed). WIN is deliberately NOT handled here — the
// whole-loop box in wave_col turns green for it, which is the clearer cue and
// would otherwise be painted over by these bars.
static void draw_crop_sel(void)
{
    if (tp.len == 0 || tp.rec_dest != TPD_TAPE) return;
    int y0 = w_y(), h = w_h();
    uint32_t ein, eout; tape_eff_window(&ein, &eout);
    color_t hi = s_grab ? (color_t){25, 175, 70}     // grabbed (clicked in to move) = green
                        : (color_t){150, 235, 255};  // selected = bright cyan
    int wdt = s_grab ? 5 : 4;                        // bold selected crop edge
    if (s_btn == TB_IN) {
        int x = frame_x(ein);
        for (int k = 0; k < wdt && x + k < W_X + W_W; k++) TFT_drawLine(x + k, y0, x + k, y0 + h - 1, hi);
    }
    if (s_btn == TB_OUT) {
        int x = frame_x(eout);
        if (x > W_X + W_W - 1) x = W_X + W_W - 1;
        for (int k = 0; k < wdt && x - k >= W_X; k++) TFT_drawLine(x - k, y0, x - k, y0 + h - 1, hi);
    }
}

// fixed: the input is drawn to the waveform's own scale, so what comes in and what was recorded look the same
// height (Arlo 12-22: the fitted scope made the input look taller than the take)
static scope_view_t s_scope = { .fixed = true };
// THE STRIP IS THE SCOPE (Arlo 12-22), in the transport's colour, and it changes colour without a blink:
//   stopped    blue   the input ("instead of the waveform")
//   a new take red    the input; a take that runs out of tape goes straight back to blue
//   playing    green  what the tape puts out. Setup Loop View "waveform": only while the loop is the whole one
//                     (Length full, Scrub at home), and a loop that is set shows the waveform
// THE WAVEFORM takes the strip when there is a loop to look at: playing with Length or Scrub off their full /
// home places, an overdub (the loop it is written into), and at any time while the loop is being worked on:
// the encoder on IN / window / OUT, a grab, and for two seconds after Length or Scrub moved it.
#define WAVE_HOLD_TICKS 50
static int s_wave_hold;
static int s_wave_cool;                  // ticks after a transport change in which a moved loop does not start the hold
static bool s_strip_scope;               // the strip holds the scope's picture now
static bool loop_whole(void)
{
    uint32_t a, b; tape_eff_window(&a, &b);
    return a == tp.in_pt && b == (tp.out_pt > tp.in_pt ? tp.out_pt : tp.len);
}
static bool scope_up(void)
{
    if (tp.tr2_armed) return false;
    if (tp.rec_dest == TPD_CARD) return true;       // card mode has no tape to draw: the strip is the input, live (12-24)
    if (tp.recording) return tp.rec_extend;
    if (tp.len == 0) return true;
    if (s_wave_hold || tb_is_crop(s_btn) || s_grab) return false;
    return tp.playing ? (tp.loop_view || loop_whole()) : true;
}
static void draw_wave(void)
{
    int y0 = w_y(), h = w_h();
    if (scope_up()) {
        if (!s_strip_scope) {                   // (already the scope: leave its picture alone)
            _bg = TFT_BLACK; CLEAR_RECT(W_X - 2, y0, W_W + 4, h);
            scope_reset(&s_scope);
            s_strip_scope = true;
        }
        s_last_ph = -1;
        s_wave_len = tp.len;
        return;
    }
    s_strip_scope = false;
    if (tp.len && draw_wave_blit()) {          // the fast path paints every pixel of the strip
        draw_crop_sel();
        s_last_ph = -1;
        s_wave_len = tp.len;
        return;
    }
    _bg = TFT_BLACK; CLEAR_RECT(W_X - 2, y0, W_W + 4, h);
    if (tp.len == 0) {
        if (tp.tr2_armed) {                            // long-press erased, waiting for release
            const char *m = "Armed: Release to Record!";
            _fg = (color_t){60, 220, 120};
            TFT_print((char *)m, W_X + (W_W - TFT_getStringWidth((char *)m)) / 2, y0 + h / 2 - TFT_getfontheight() / 2);
        } else {
            // THE INPUT, LIVE (Arlo 12-21: the scope's first job, "tape when stopped, showing input signal being
            // live"): scope_up() is true here, so this is not reached; kept for a page that turns the scope off.
        }
        s_last_ph = -1;
        s_wave_len = 0;
        return;
    }
    if (s_skip_clear) TFT_fillRect(W_X - 2, y0, W_W + 4, h, TFT_BLACK);   // fallback path: wave_col needs a black strip
    { wview_t v; wave_view(&v); for (int x = W_X; x < W_X + W_W; x++) wave_col_v(x, &v); }
    draw_crop_sel();
    s_last_ph = -1;
    s_wave_len = tp.len;
}

// INPUT METER: two thin horizontal bars above the waveform, right of the title,
// left input over right (both the same on a mono tape). 48 dB across the bar,
// green to -12 dB, amber to -3, red above; the end of a bar stays red for a
// moment after the input reached full scale. Falls about its length a second.
static int16_t s_mt_fall[2];
static uint8_t s_mt_clip[2], s_mt_clipdrawn[2];
static uint8_t s_in_clip;
static int meter_px(int pk, int h)
{
    if (pk < 130) return 0;                                   // under -48 dB
    float db = 20.0f * log10f((float)pk / 32767.0f);
    int px = (int)((db + 48.0f) * (float)h / 48.0f + 0.5f);
    return px < 0 ? 0 : px > h ? h : px;
}
static void draw_meter(bool full)
{
    // (the input's clip light is the stopped trace turning yellow, Arlo 12-23: held about half a second)
    if (tp.in_pk[0] >= 32700 || tp.in_pk[1] >= 32700) s_in_clip = 12; else if (s_in_clip) s_in_clip--;
    if (!TAPE_VU) { tp.in_pk[0] = tp.in_pk[1] = 0; return; }
    const int h = MT_W;
    int g_top = h * 36 / 48, a_top = h * 45 / 48;             // -12 dB and -3 dB
    for (int c = 0; c < 2; c++) {
        int pk = tp.in_pk[c]; tp.in_pk[c] = 0;
        if (pk >= 32700) s_mt_clip[c] = 30;                   // ~1.2 s at 25 frames a second
        else if (s_mt_clip[c]) s_mt_clip[c]--;
        int px = meter_px(pk, h);
        if (px < s_mt_fall[c] - 4) px = s_mt_fall[c] - 4;
        s_mt_fall[c] = (int16_t)px;
        bool clip = s_mt_clip[c] != 0;
        if (!full && s_mt_h[c] >= 0 && px == s_mt_h[c] && clip == (s_mt_clipdrawn[c] != 0)) continue;
        int y = MT_Y + c * (MT_BH + 2);
        TFT_fillRect(MT_X + px, y, h - px, MT_BH, (color_t){22, 25, 34});
        int g = px < g_top ? px : g_top, a = px < a_top ? px : a_top;
        if (g > 0)      TFT_fillRect(MT_X, y, g, MT_BH, (color_t){40, 200, 90});
        if (a > g_top)  TFT_fillRect(MT_X + g_top, y, a - g_top, MT_BH, (color_t){235, 180, 50});
        if (px > a_top) TFT_fillRect(MT_X + a_top, y, px - a_top, MT_BH, (color_t){240, 60, 50});
        if (clip)       TFT_fillRect(MT_X + h - 4, y, 4, MT_BH, (color_t){255, 40, 40});
        s_mt_h[c] = (int16_t)px; s_mt_clipdrawn[c] = clip;
    }
}

static void draw_playhead(void)
{
    int y0 = w_y(), h = w_h();
    int ph = -1;
    if (scope_up()) return;                     // the strip is the input scope: no head, and no columns to restore
    if ((tp.len || tp.recording) && tp.rec_dest == TPD_TAPE) ph = frame_x(tape_head_frame());
    if (ph == s_last_ph && !tp.recording) return;
    if (s_last_ph >= 0 && s_last_ph != ph) wave_col(s_last_ph);
    if (ph >= 0) TFT_drawLine(ph, y0, ph, y0 + h - 1, tp.recording ? REC_COL : PH_COL);
    s_last_ph = ph;
}

// crop readout below the wave: IN / OUT / beats, the selected point emphasised
// (crop points are selected "in place" by scrolling, not via buttons).
static void crop_readout_body(int y);
static bool loop_whole(void);
static void draw_crop_readout(void)
{
    int y = crop_ry();
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _bg = TFT_BLACK; CLEAR_RECT(0, y, _width, TFT_getfontheight() + 2);
    crop_readout_body(y);
    TFT_setFont(DEFAULT_FONT, NULL);
}
static void crop_readout_body(int y)
{
    if (tp.rec_dest == TPD_CARD) return;
    uint32_t bt = tape_beat_frames();
    if (tp.recording) {                              // while recording, the crop is meaningless —
        // show live elapsed time + beats, COLUMN-ALIGNED with the IN/OUT/beats
        // readout below (so the numbers don't jump when recording stops).
        int xout   = 6 + TFT_getStringWidth("IN 00.00s") + 16;      // OUT-segment column
        int xbeats = xout + TFT_getStringWidth("OUT 00.00s") + 16;  // beats column
        char t[16]; _fg = REC_COL;
        TFT_print("REC", 6, y);                                     // where "IN" sits
        snprintf(t, sizeof(t), "%.2fs", (float)tp.pos / TP_RATE);
        TFT_print(t, xout + TFT_getStringWidth("OUT "), y);         // under the OUT time
        if (tp.disp_bpm > 0 && bt) {
            snprintf(t, sizeof(t), "%.1f beats", (float)tp.pos / (float)bt);
            TFT_print(t, xbeats, y);                                // under the crop beats
        }
        return;
    }
    if (tp.len == 0) return;
    // no loop, nothing to say (Arlo 12-23); the crop points still show while one of them is the selection
    if (loop_whole() && !tb_is_crop(s_btn) && !s_grab && !(tp.drop_ticks > 0 && tp.drop_note[0])) return;
    // the loop AS IT PLAYS (what is highlighted above): scrub and Length move it
    // away from the crop points. With a crop point selected the crop itself is
    // shown, since that is what the encoder is about to move.
    uint32_t ri = tp.in_pt, ro = tp.out_pt;
    if (!tb_is_crop(s_btn)) tape_eff_window(&ri, &ro);
    char a[16], b2[16]; fmt_secs(ri, a, sizeof(a)); fmt_secs(ro, b2, sizeof(b2));
    bt = tape_grid_frames();                         // the grid that is drawn (the take's own beat when stamped)
    float beats = bt ? (float)(ro - ri) / (float)bt : 0;
    char seg[28]; int x = 6;
    _fg = (color_t){110, 112, 124}; TFT_print(tb_is_crop(s_btn) ? "CROP" : "LOOP", x, y); x += TFT_getStringWidth("LOOP") + 12;
    _fg = (s_btn == TB_IN) ? TFT_CYAN : (color_t){150, 150, 162};
    snprintf(seg, sizeof(seg), "IN %s", a);  TFT_print(seg, x, y); x += TFT_getStringWidth(seg) + 16;
    _fg = (s_btn == TB_OUT) ? TFT_CYAN : (color_t){150, 150, 162};
    snprintf(seg, sizeof(seg), "OUT %s", b2); TFT_print(seg, x, y); x += TFT_getStringWidth(seg) + 16;
    _fg = (s_btn == TB_WIN) ? TFT_CYAN : (color_t){110, 112, 124};
    snprintf(seg, sizeof(seg), "%.1f beats", beats); TFT_print(seg, x, y);
    // crop-drop confirmation, right-justified on the same row (the drop itself
    // changes nothing on screen, so this is the whole feedback channel)
    if (tp.drop_ticks > 0 && tp.drop_note[0]) {
        char d[20];
        bool bad = (tp.drop_spoiled || !tp.save_ok) && !tp.save_busy;   // recorded over mid-write, or the write failed
        snprintf(d, sizeof(d), tp.save_busy ? ">%s..." : bad ? "!%s" : ">%s", tp.drop_note);
        _fg = bad ? (color_t){235, 165, 60}             // amber = the file is a blend
                  : (color_t){120, 225, 150};           // green = it went to the card
        TFT_print(d, _width - 6 - TFT_getStringWidth(d), y);
    }
}

// The bottom area holds EITHER the status panel or the buttons. Every painter
// of that area goes through strip_swap() first, so whichever one runs after
// the selection moved clears the other's pixels (the encoder handler paints
// the buttons and the hint directly, not through redraw_strip).
static int s_strip_mode = -1;         // 1 = the status panel is up, 0 = the buttons, -1 = repaint everything
// CARD MODE'S BUTTON LINE (12-24, as Radio's): the record trigger's half says REC in red, and while a take runs
// the word is the take's length. The other trigger does nothing in this mode and its half is empty.
static void card_line(bool force)
{
    char len[12] = "";
    if (tp.recording) { const uint32_t sec = (uint32_t)(tp.pos / TP_RATE); snprintf(len, sizeof(len), "%u:%02u", (unsigned)(sec / 60), (unsigned)(sec % 60)); }
    const char *w = tp.recording ? len : "REC";
    const bool r1 = tp.tr_rec == 8;
    const btnline_t l = { .a = r1 ? w : "", .b = r1 ? "" : w, .r = "",
                          .ca = BTNLINE_REC, .cb = BTNLINE_REC, .cr = BTNLINE_PLAIN };
    btnline_draw(strip_y(), _height, &l, force);
}
static bool strip_idle(void) { return tp.rec_dest == TPD_TAPE && s_btn < TB_REV; }
static void draw_panel(bool force);
static bool strip_swap(void)
{
    int mode = strip_idle() ? 1 : 0;
    if (mode == s_strip_mode) return false;
    _bg = TFT_BLACK; CLEAR_RECT(0, 190, _width, 240 - 190);
    s_strip_mode = mode;
    return true;
}

// the button row: edit actions + FX slots. Static (no scroll), selected gets a
// filled highlight (no outline). Crop points are NOT here (selected in place).
static void draw_buttons(void)
{
    bool swapped = strip_swap();
    if (s_strip_mode == 1) { draw_panel(swapped); return; }   // the status panel has the area
    int fh = TFT_getfontheight();
    int y = strip_y();
    _bg = TFT_BLACK; CLEAR_RECT(0, y - 2, _width, fh * 2 + 8);
    if (tp.rec_dest == TPD_CARD) { card_line(true); return; }

    // TB_CLR slot repurposed 2026-07-20 (Arlo): Live gets the crop — Clear was
    // destructive + rarely wanted here; the full wipe stays on Setup > Clear Tape.
    //
    // TWO ROWS OF FOUR (Arlo 2026-07-25: "the rows are getting crowded... we can
    // use two rows for menu options and spread it out"). Same vertical space the
    // old label-over-value strip used, but each cell is ~75px instead of ~37, and
    // the grouping reads: row 1 = tape edits, row 2 = the FX chain.
    //
    // Each cell is ONE line. An FX slot shows its EFFECT NAME, which is self
    // explanatory, and falls back to "FX1/2/3" only when the slot is empty — so
    // the slot number appears exactly when the name would otherwise say "Off".
    static const char *const lab[] = { "Rev", "Norm", "Fade", "Crop", "FX1", "FX2", "FX3", "" };
    _bg = TFT_BLACK;
    bool stopped = tp_ui_stopped();
    const color_t C_SEL  = {255, 255, 255};
    const color_t C_DIM  = {78, 84, 98};
    const color_t C_DEAD = {45, 49, 60};
    int bw = W_W / STRIP_COLS;                // ~50 px per cell
    char tb[12];
    for (int r = 0; r < STRIP_ROWS; r++)
    for (int c = 0; c < STRIP_COLS; c++) {
        int b = strip_cell[r][c];
        if (b < 0) continue;                  // reserved, nothing here yet
        int si = b - TB_REV;
        int bx = W_X + c * bw;
        int by = y + 1 + r * (fh + 2);
        bool sel = (b == s_btn);              // highlight = bright text, no box
        const char *txt;
        if (b == TB_ROUTE) {                  // FX route: value only, no label
            txt = TPFX_NAMES[tp.fx_route];
            _fg = sel  ? C_SEL
                : tp.fx_route == TPFX_OFF  ? C_DEAD
                : tp.fx_route == TPFX_POST ? (color_t){150, 200, 120}   // live, tint it
                                           : C_DIM;
        } else if (b >= TB_FX1) {             // FX slot: the effect name IS the label
            const char *nm = fxrack_slot_name(&tp_rk, b - TB_FX1);
            bool off = (strcmp(nm, "Off") == 0);
            snprintf(tb, sizeof(tb), "%.9s", off ? lab[si] : nm);   // 9 chars fits a 75px cell
            txt = tb;
            _fg = sel ? C_SEL : off ? C_DEAD : (color_t){88, 118, 132};
        } else {                              // tape edit action
            // Rev/Norm/Fade mutate the buffer and can't fire while the transport
            // runs — draw them extra-dim so the row SHOWS what's live. Crop stays
            // available (read-only), which is what makes it findable mid-loop.
            bool dead = !stopped && b <= TB_FADE;
            txt = lab[si];
            _fg = dead ? C_DEAD : sel ? C_SEL : C_DIM;
        }
        TFT_print((char *)txt, bx + 3, by);
    }
}

// ---- STATUS PANEL (Arlo 12-17) ---------------------------------------------------
// The bottom of the page while the encoder is on the name or the loop points:
// what the two triggers will do, in big letters, and what each of the four
// knobs is set to. Scrolling on to the edit / FX buttons brings those back in
// its place. Every cell is cached and repainted only when its text changes, so
// a turning knob repaints one value, about six times a second.
#define SP_Y   190                      // top of the bottom area (below the crop readout)
#define SP_H   (240 - SP_Y)
#define SP_TRY 191                      // trigger row (big font)
#define SP_TRH 21
#define SP_KLY 230                      // knob labels (small font)
#define SP_KVY 213                      // knob values
#define SP_HY  240                      // (bottom of the knob values; the panel has no hint line since 12-23)
static char s_sp_txt[10][14];           // 0-1 trigger verbs, 2-5 knob labels, 6-9 knob values
static uint8_t s_sp_col[2];

static void sp_hz(char *b, size_t n, const char *pre, float hz)
{
    if (hz >= 1000.0f) snprintf(b, n, "%s %.1fk", pre, (double)(hz / 1000.0f));
    else               snprintf(b, n, "%s %d", pre, (int)(hz + 0.5f));
}
// a length in beats as a musician reads it: 2, 1/4, 3/16
static void sp_beats(char *b, size_t n, float r)
{
    if (r >= 0.99f) { snprintf(b, n, fabsf(r - roundf(r)) < 0.02f ? "%.0f b" : "%.2f b", (double)r); return; }
    float d = 1.0f / r, d3 = 3.0f / r;
    if (fabsf(d - roundf(d)) < 0.03f * d)        snprintf(b, n, "1/%d b", (int)roundf(d));
    else if (fabsf(d3 - roundf(d3)) < 0.03f * d3) snprintf(b, n, "3/%d b", (int)roundf(d3));
    else                                          snprintf(b, n, "%.3f b", (double)r);
}
// (returns whether the knob has been MOVED since it last lost its place: until
// then the value shown is the stored one, not where the knob points)
static bool sp_knob(int src, char *lab, char *val, size_t n)
{
    int d = -1;
    for (int k = 0; k < TPM_N && d < 0; k++)
        if (cvmtx_src(&tp.mtx, k) == src && tp.mtx.mode[k] == CVM_ABS) d = k;
    const bool beat = tp.sync && tp.tape_bf > 0.0f;
    snprintf(lab, n, "K%d", src + 1); snprintf(val, n, "-");
    switch (d) {
        case -1: break;
        case TPM_SPD: snprintf(lab, n, "SPEED"); snprintf(val, n, "x%.2f", (double)tp.spd_user); break;
        case TPM_WIN: {
            snprintf(lab, n, "SCRUB");
            uint32_t ein, eout; tape_eff_window(&ein, &eout);
            if (!tp.len) break;
            if (tp.mov_fr == 0 && ein == tp.in_pt) snprintf(val, n, "home");
            else if (beat) snprintf(val, n, "%.2f b", (double)((float)ein / tp.tape_bf));
            else           snprintf(val, n, "%.2fs", (double)((float)ein / TP_RATE));
            break;
        }
        case TPM_PMODE: snprintf(lab, n, "MODE"); snprintf(val, n, "%s", tape_pmode_name[tape_pmode_eff()]); break;
        case TPM_LEN:
            snprintf(lab, n, "LENGTH");
            if (!tp.len) break;
            if (tp.len_fr <= 0) snprintf(val, n, "full");
            else if (beat) sp_beats(val, n, (float)tp.len_fr / tp.tape_bf);
            else           snprintf(val, n, "%.2fs", (double)((float)tp.len_fr / TP_RATE));
            break;
        case TPM_CUT:
            snprintf(lab, n, "FILTER");
            {
                const float dz = 0.08f;
                float k = (tp.dj_k - 0.5f) * 2.0f;
                if (k > dz)       sp_hz(val, n, "HP", 20.0f * powf(400.0f, (k - dz) / (1.0f - dz)));
                else if (k < -dz) sp_hz(val, n, "LP", 16000.0f * powf(30.0f / 16000.0f, (-k - dz) / (1.0f - dz)));
                else              snprintf(val, n, "open");
            }
            break;
        default: {
            const char *l = tape_mtx_labels[d];
            int i = 0;
            for (; l[i] && l[i] != ' ' && i < 7; i++) lab[i] = (char)toupper((unsigned char)l[i]);
            lab[i] = 0;
            if (tp.mtx.live[d]) snprintf(val, n, "%d%%", (int)(tp.mtx.pos01[d] * 100.0f + 0.5f));
            break;
        }
    }
    return d >= 0 && tp.mtx.live[d];
}
static void draw_panel(bool force)
{
    static const color_t COL[] = { {150, 155, 172}, {40, 210, 95}, {240, 70, 55}, {235, 180, 50}, {35, 120, 255} };   // plain, play, record, waiting, stop (blue = stopped, Arlo 12-23)
    char t[10][14]; uint8_t col[2] = { 0, 0 };
    // what a press of each trigger does NOW
    const char *a, *b;
    if (tp.recording)      { a = "STOP"; col[0] = 4; b = tp.rec_extend ? "LOOP" : "DONE"; col[1] = tp.rec_extend ? 1 : 2;   // LOOP is green: it leads to playing (Arlo 12-23)
                             // pressed, and rolling on to the bar line it will end at
                             if (tp.rec_target_b > 0.0f || tp.rec_stop_target) { b = "TO BAR"; col[1] = 3; } }
    else if (tp.play_cue)  { a = "WAIT"; b = "DUB"; col[0] = 3; }
    else if (tp.playing)   { a = "STOP"; col[0] = 4; b = tp.ovr_mix ? "DUB +" : "DUB"; col[1] = 2; }
    else                   { a = tp.len ? "PLAY" : "-"; b = "REC"; col[0] = tp.len ? 1 : 0; col[1] = 2; }
    if (!tp.recording && tp.len && tp.play_trig == TPT_RETRIG) a = (tape_pmode_eff() & 1) ? "ONCE" : "RETRIG";
    if (!tp.recording && tp.len && tp.play_trig == TPT_GATE)   a = "GATE";
    if (col[0] == 4 && strcmp(a, "STOP")) col[0] = 1;     // (only the word STOP is blue)
    snprintf(t[0], 14, "%s", a); snprintf(t[1], 14, "%s", b);
    static uint8_t s_live[4]; uint8_t live[4];
    for (int k = 0; k < 4; k++) live[k] = sp_knob(4 + k, t[2 + k], t[6 + k], 14);

    _bg = TFT_BLACK;
    for (int c = 0; c < 2; c++) {
        if (!force && !strcmp(t[c], s_sp_txt[c]) && col[c] == s_sp_col[c]) continue;
        int x = 6 + c * 156;
        CLEAR_RECT(x, SP_TRY, 154, SP_TRH);
        // (no TR1 / TR2 labels, Arlo 12-23: left word = TR1, right word = TR2)
        TFT_setFont(DEJAVU18_FONT, NULL);
        _fg = COL[col[c]]; TFT_print(t[c], x + (154 - TFT_getStringWidth(t[c])) / 2, SP_TRY + 1);   // centred in its half of the screen
        s_sp_col[c] = col[c];
    }
    const int cw = (_width - 12) / 4;
    TFT_setFont(DEF_SMALL_FONT, NULL);
    for (int k = 0; k < 4; k++) {
        if (!force && !strcmp(t[2 + k], s_sp_txt[2 + k])) continue;
        CLEAR_RECT(6 + k * cw, SP_KLY, cw, 240 - SP_KLY);          // (the values sit ABOVE their labels, Arlo 12-23)
        _fg = (color_t){110, 114, 130}; TFT_print(t[2 + k], 6 + k * cw, SP_KLY);
    }
    TFT_setFont(DEFAULT_FONT, NULL);
    for (int k = 0; k < 4; k++) {
        if (!force && !strcmp(t[6 + k], s_sp_txt[6 + k]) && live[k] == s_live[k]) continue;
        CLEAR_RECT(6 + k * cw, SP_KVY, cw, SP_KLY - SP_KVY);
        // dim = the knob has not been moved yet, so this is not where it points
        _fg = live[k] ? (color_t){225, 228, 236} : (color_t){120, 124, 138}; TFT_print(t[6 + k], 6 + k * cw, SP_KVY);
        s_live[k] = live[k];
    }
    memcpy(s_sp_txt, t, sizeof(t));
}

// one-line hint for the selected element
static void draw_hint(void)
{
    if (strip_swap()) draw_buttons();   // (paints the panel instead when that is what is up)
    const bool idle = s_strip_mode == 1;
    if (idle) return;                   // the panel fills the area; its hint line went (Arlo 12-23)
    if (tp.rec_dest == TPD_CARD) return;    // the button line has the area (card_line)
    int y = strip_y() + (TFT_getfontheight() * 2 + 6);
    TFT_setFont(DEF_SMALL_FONT, NULL);
    _bg = TFT_BLACK; CLEAR_RECT(0, y, _width, TFT_getfontheight() + 2);
    bool stopped = tp_ui_stopped();
    const char *h = "";
    if (tp.rec_dest == TPD_CARD) h = "";
    else if (s_grab)             h = "turn: move the point    press: drop";
    else switch (s_btn) {
        case TB_NAME: h = stopped ? "press: load a sample" : "stop first"; break;
        case TB_IN:   h = "press: grab the IN point"; break;
        case TB_OUT:  h = "press: grab the OUT point"; break;
        case TB_WIN:  h = "press: grab & slide the window"; break;
        case TB_REV:  h = stopped ? "press: reverse the crop"   : "stop first"; break;
        case TB_NORM: h = stopped ? "press: normalize the crop" : "stop first"; break;
        case TB_FADE: h = stopped ? "press: fade crop edges"    : "stop first"; break;
        case TB_CLR:  h = tp.recording ? "recording"
                        : tp.save_busy ? "saving..."
                                       : "press: save the loop + crop to it"; break;
        case TB_FX1: case TB_FX2: case TB_FX3: h = "press: cycle FX   long: its page"; break;
        case TB_ROUTE:
            h = tp.fx_route == TPFX_POST ? "post: FX live, flips to pre on record"
              : tp.fx_route == TPFX_OFF  ? "off: FX chain bypassed"
                                         : "pre: FX printed to tape on record"; break;
    }
    _fg = (color_t){110, 110, 120};
    if (h[0]) TFT_print((char *)h, 6, y);
    // compact transport cue on the right (TR1 play/stop, TR2 record)
    char tr[32];
    { const int pt = tp.tr_play == 9 ? 2 : 1, rt = tp.tr_rec == 8 ? 1 : 2;
      if (tp.rec_dest == TPD_CARD)  snprintf(tr, sizeof(tr), "TR%d:rec", rt);
      else if (tp.recording)        snprintf(tr, sizeof(tr), "TR1/2:stop");
      else if (tp.playing)          snprintf(tr, sizeof(tr), "TR%d:stop TR%d:overdub", pt, rt);
      else if (tp.len)              snprintf(tr, sizeof(tr), "TR%d:play TR%d:new", pt, rt);
      else                          snprintf(tr, sizeof(tr), "TR%d:rec", rt); }
    _fg = (color_t){90, 95, 110};
    if (!idle) TFT_print(tr, _width - 6 - TFT_getStringWidth(tr), y);   // (the panel says it in big letters)
    TFT_setFont(DEFAULT_FONT, NULL);
}

static unsigned head_sig(void)          // state word + bpm/clock fields (colour too)
{
    return (tp.playing ? 1u : 0u) + (tp.recording ? 2u : 0u)
         + (tp.play_cue ? 1u << 20 : 0u) + (tp.locked_now ? 1u << 21 : 0u) + (tp.stereo ? 1u << 23 : 0u) + (tp.rec_clip ? 1u << 19 : 0u)
         + (unsigned)(tp.disp_bpm + 0.5f) * 8u + (tp.disp_clk ? 4u : 0u) + (tp.follow_now ? 1u << 22 : 0u) + ((unsigned)tp.rec_dest << 16)
         + (((unsigned)(tp.spd_user * 100.0f + 0.5f) & 0xFFu) << 24);   // the speed readout, to the 0.01 it prints
}
// position at 0.1 s resolution so the readout visibly counts while rolling
static unsigned pos_sig(void) { return (unsigned)((float)tp.pos * 10.0f / TP_RATE); }
static unsigned s_sig_pos = 0;
static unsigned crop_sig(void)
{
    uint32_t ein, eout; tape_eff_window(&ein, &eout);
    // (and the beat: the grid lines and the beats readout are drawn from it)
    return ein * 2654435761u ^ eout * 40503u ^ ((unsigned)s_btn << 3) ^ (s_grab ? 1u : 0u) ^ (tape_grid_frames() * 7919u);
}

static void redraw_strip(void) { draw_crop_readout(); draw_buttons(); draw_hint(); }

// Crop button: save the audible loop as a take, then crop the tape to it. The
// note names the file that was written and lives ~6 SLOW ticks (~6 s); the crop
// itself lands a moment later, when tape_drop_adopt_kick() sees the file closed.
// State only: each caller repaints its OWN page (this runs from the Live button
// AND the Setup row, so it must not draw Live geometry).
#define DROP_NOTE_TICKS 6
static bool s_drop_busy = false;        // last save_busy seen while a note is up
static void crop_drop(void)
{
    if (tape_save_crop() == 0) snprintf(tp.drop_note, sizeof(tp.drop_note), "%s", tp.save_id);
    else                       snprintf(tp.drop_note, sizeof(tp.drop_note), "%s",
                                       tp.recording ? "rec" : tp.save_busy ? "busy" : "--");
    tp.drop_ticks = DROP_NOTE_TICKS;
    s_drop_busy   = tp.save_busy;
}

static void main_full_redraw(void)
{
    TFT_resetclipwin();
    TFT_fillScreen(TFT_BLACK);
    _bg = TFT_BLACK; _fg = TFT_WHITE;
    s_skip_clear = true;                 // the screen is already black
    draw_header();  s_sig_head = head_sig(); s_sig_name = name_sig();
    s_strip_scope = false;               // (whatever the strip held went with the screen)
    draw_wave();                         // includes the crop highlight
    draw_playhead();
    draw_meter(true);
    s_strip_mode = -1;
    redraw_strip(); s_sig_crop = crop_sig();
    s_skip_clear = false;
}

// Every FAST tick: keep the strip in step with the tape. A full repaint only
// when the view or the transport state changed; otherwise a take being recorded
// gains the columns that arrived since the last tick, and an overdub repaints
// the stretch the head has just written.
static void wave_follow(void)
{
    static uint32_t ovr_from = UINT32_MAX;
    int st = tp.recording ? 2 : tp.playing ? 1 : 0;
    if (tp.rec_dest != TPD_TAPE) { s_last_state = st; return; }
    if (tp.len && tape_view_span() != tp.peak_span) {
        tape_rebuild_peaks(true);
        if (!scope_up()) draw_wave();                 // (a take growing under the scope: nothing to redraw, and it would blink)
        redraw_strip(); s_last_state = st;
    } else if (st != s_last_state) {                  // state changed -> recolour the waveform
        draw_wave(); redraw_strip(); s_last_state = st;
    } else if (tp.recording && tp.rec_extend && tp.len != s_wave_len) {
        uint32_t old = s_wave_len;
        tape_rebuild_peaks(false);
        int xa = frame_x(old) - 1, xb = frame_x(tp.len);
        if (xa < W_X) xa = W_X;
        if (!scope_up())                                             // (the peaks keep up either way; the strip may be the scope's)
        { wview_t v; wave_view(&v); for (int x = xa; x <= xb && x < W_X + W_W; x++) wave_col_v(x, &v); }
        s_wave_len = tp.len;
    }
    bool ovr = tp.recording && !tp.rec_extend && tp.len;
    if (ovr || ovr_from != UINT32_MAX) {
        uint32_t p = (uint32_t)tp.pos;
        if (ovr_from != UINT32_MAX && p > ovr_from) {
            tape_peaks_refresh(ovr_from, p);
            { wview_t v; wave_view(&v); for (int x = frame_x(ovr_from), xb = frame_x(p); x <= xb && x < W_X + W_W; x++) wave_col_v(x, &v); }
        }
        ovr_from = ovr ? p : UINT32_MAX;
    }
}

// ---- crop-point edit (only while a crop element is grabbed) --------------------
static void nudge(int dir)
{
    if (tp.len == 0) return;
    uint32_t bt = tape_grid_frames();
    const bool grid = bt >= 64;
    long step = grid ? (long)bt : (long)(tp.len / 200 + 1);
    long d = (long)dir * step;
    // switch on the element itself, not on its position in the enum — the scroll
    // order is a UI choice and has been reordered once already
    if (s_btn == TB_IN) {               // IN (grid re-anchors with it)
        long v = (long)tp.in_pt + d;
        v = v < 0 ? 0 : v;
        if (v > (long)tp.out_pt - 64) v = (long)tp.out_pt - 64;
        if (!grid) v = (long)tape_snap((uint32_t)(v < 0 ? 0 : v));
        tp.in_pt = (uint32_t)(v < 0 ? 0 : v);
    } else if (s_btn == TB_OUT) {       // OUT (snaps to the IN-anchored grid)
        long v = (long)tp.out_pt + d;
        if (v < (long)tp.in_pt + 64) v = (long)tp.in_pt + 64;
        if (v > (long)tp.len) v = (long)tp.len;
        v = (long)tape_snap((uint32_t)v);
        if (v <= (long)tp.in_pt) v = (long)tp.in_pt + 64;
        if (v > (long)tp.len) v = (long)tp.len;
        tp.out_pt = (uint32_t)v;
    } else {                            // WIN: slide both, width fixed
        long w = (long)tp.out_pt - (long)tp.in_pt;
        long i = (long)tp.in_pt + d;
        if (i < 0) i = 0;
        if (i + w > (long)tp.len) i = (long)tp.len - w;
        if (i < 0) i = 0;
        tp.in_pt = (uint32_t)i;
        tp.out_pt = (uint32_t)(i + w);
    }
    tp.cropped = true;                  // user shaped the crop -> auto-save marks it (TLP_)
}

static int tape_main_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    switch (event) {
        case EV_ENTERED_MENU:
            s_setup_return = -1;                   // (left a sub-page by long-press: Setup opens at its top again)
            if (tp.restore_pending) {              // reload last take (loop mode only)
                tp.restore_pending = false;
                if (tp.rec_dest == TPD_TAPE) tape_restore_last();
            }
            main_full_redraw();
            break;
        case EV_FWD:
        case EV_BWD: {
            int dir = (event == EV_FWD) ? +1 : -1;
            if (s_grab && tb_is_crop(s_btn)) nudge(dir);              // move the grabbed point
            else {
                // scroll the selection, SKIPPING the DESTRUCTIVE edit actions
                // (Rev/Norm/Fade) while rolling — they can't fire, so don't make
                // the user turn past dead buttons. Crop is NOT skipped: it is a
                // read-only drop and is meant to be pressed mid-loop.
                do { s_btn = (s_btn + dir + TB_N) % TB_N; }
                while (!tp_ui_stopped() && s_btn >= TB_REV && s_btn <= TB_FADE);
            }
            draw_header(); draw_wave(); redraw_strip(); s_sig_crop = crop_sig(); s_sig_name = name_sig();  // header = name-select highlight
            break;
        }
        case EV_SHORT_PRESS:
            if (s_grab) s_grab = false;                              // drop the crop point
            else if (tb_is_crop(s_btn)) s_grab = true;               // grab it
            // the name IS the load button — but tape_load() refuses unless the
            // transport is stopped, and its result was DISCARDED at the browser
            // callback, so loading while playing silently did nothing and dropped
            // you back with the old take (Arlo 2026-07-26: "tape may need a 'stop
            // first' on file load"). Guard it here, like the edit actions do.
            else if (s_btn == TB_NAME) { if (tp_ui_stopped()) return M_TAPE_LOAD; }
            else if (tb_is_fx(s_btn)) {                             // cycle this slot's effect IN PLACE
                fxrack_menu_adj(&tp_rk, s_btn - TB_FX1, -1, +1);    //   (params: long-press -> its page)
                tape_mtx_refresh_labels();                          // a knob routed to this slot is named after the effect
                // the WAVEFORM is unchanged by an effect swap: repaint the strip
                // only. draw_wave() is 300 columns of PSRAM shadow-FB writes and
                // starves the audio path — a redraw that clicks for no reason.
                redraw_strip(); draw_header_status();
                return 0;
            }
            // Crop = drop the audible loop to a new take. Read-only, so it fires
            // WHILE PLAYING too (that's the point); tape_save_crop refuses on its
            // own while recording.
            else if (s_btn == TB_ROUTE) {                           // pre > post > off
                tp.fx_route = (tp.fx_route + 1) % TPFX_N;
                redraw_strip();                                     // strip only (see above)
                return 0;
            }
            else if (s_btn == TB_CLR) crop_drop();
            else if (tp_ui_stopped()) switch (s_btn) {              // buffer edits: STOPPED only (enforce the "stop first" hint, don't just show it)
                case TB_REV:  tape_reverse(); break;
                case TB_NORM: tape_norm();    break;
                case TB_FADE: tape_fade();    break;
            }
            draw_header(); draw_wave(); redraw_strip(); s_sig_crop = crop_sig(); s_sig_name = name_sig();
            break;
        case EV_LONG_PRESS:
            if (s_grab) { s_grab = false; draw_wave(); redraw_strip(); break; }   // escape grab
            // on an FX cell: that slot's own page (it opened the top of Setup, three rows away from it)
            if (tb_is_fx(s_btn)) { s_cur_slot = s_btn - TB_FX1; s_setup_return = TR_FX1 + s_cur_slot; return M_TAPE_FX; }
            return M_TAPE_SETUP;
        case EV_TIMER_REPEATING_FAST: {
            // cheap + frequent: services (auto-save + card recorder must stay
            // responsive), the header/beat readout, and the playhead. The heavy
            // waveform redraws are gated to the SLOW tick below — rebuild_peaks +
            // a full-strip redraw and its PSRAM shadow-FB writes contend with the
            // audio path (screen is 2nd priority to audio here).
            tape_autosave_kick();
            tape_drop_adopt_kick();          // finish a crop once its file is closed
            tape_card_service();
            if (tp.rec_dest == TPD_CARD && s_strip_mode == 0) card_line(false);    // (the take's length counts up)
            ui_fast_tick_request(40);        // this page animates: ~25 frames a second while it is up
            if (s_wave_hold) s_wave_hold--;
            {   // the transport moving the loop is not the loop being worked on: a take ending (its window is
                // fitted a moment later) or play clearing the loop settings must not bring the waveform up
                static int8_t s_tr_was = -1;
                const int8_t trn = tp.recording ? 2 : tp.playing ? 1 : 0;
                if (trn == 2) s_wave_cool = 75;
                else if (trn != s_tr_was) { if (s_wave_cool < 8) s_wave_cool = 8; s_wave_hold = 0; }
                else if (s_wave_cool) s_wave_cool--;
                s_tr_was = trn;
                // THE KNOBS THEMSELVES bring the waveform up, the tick they move (Arlo 12-23: "a little faster").
                // Waiting for the loop to change cost up to a sixth of a second, more with Loop Change on the beat.
                static float s_kref[2] = {-1.0f, -1.0f};
                static const uint8_t kd[2] = {TPM_WIN, TPM_LEN};
                for (int k = 0; k < 2; k++) {
                    const float kp = tp.mtx.pos01[kd[k]];
                    if (s_kref[k] < 0.0f) s_kref[k] = kp;
                    else if (fabsf(kp - s_kref[k]) > 0.03f) {         // (0.012 until 12-23: a resting knob's jitter got there)
                        s_kref[k] = kp;
                        if (!s_wave_cool && tp.len && cvmtx_src(&tp.mtx, kd[k]) >= 0) s_wave_hold = WAVE_HOLD_TICKS;
                    }
                    else s_kref[k] += (kp - s_kref[k]) * 0.02f;        // slow drift is followed, so it never adds up to a move
                }
            }
            {   // the scope (see scope_up)
                static uint8_t s_scope_mode_was, s_scope_div, s_scope_col = 255;
                const bool up = scope_up();
                if (up != s_strip_scope) draw_wave();                       // the strip changes hands
                if (up && tp.scope_mode != s_scope_mode_was) scope_reset(&s_scope);
                s_scope_mode_was = tp.scope_mode;
                const uint8_t col = tp.recording ? 2 : tp.playing ? 1 : s_in_clip ? 3 : 0;
                if (up && col != s_scope_col) scope_recolor(&s_scope);      // same picture, new colour: nothing is blanked
                s_scope_col = col;
                const color_t sfg = col == 3 ? (color_t){250, 215, 40} : wave_lit(), sdim = {40, 44, 58};   // the waveform's own colours: blue, red, green; yellow = the input is clipping
                if (!up) ;
                else if (!tp.scope_mode) scope_draw(&s_scope, &tp.scope, W_X, w_y(), W_W, w_h(), sfg, sdim);
                else if (++s_scope_div & 1) scope_draw_stand(&s_scope, &tp.scope, W_X, w_y(), W_W, w_h(), sfg, sdim);   // every other tick: it can be the whole strip
            }
            wave_follow();
            unsigned hs = head_sig(), ps = pos_sig();
            if (hs != s_sig_head) {
                draw_header_status();                    // STATUS row only — repainting the
                s_sig_head = hs; s_sig_pos = ps;         //   name here is what made it flash
                if (tp.recording) draw_crop_readout();   // live elapsed/beats under the bar
            } else if (ps != s_sig_pos) {
                draw_status_fields(false, true);         // the position field only
                s_sig_pos = ps;
                if (tp.recording) draw_crop_readout();
            }
            unsigned ns = name_sig();                    // cheap; no TFT writes unless it moved
            if (ns != s_sig_name) { draw_header_name(); s_sig_name = ns; }
            // the loop highlight follows Length / Scrub about six times a second
            // (it waited for the slow tick, a second behind the knob)
            static uint8_t s_cdiv;
            if (++s_cdiv >= 4) {
                s_cdiv = 0;
                unsigned cs = crop_sig();
                if (cs != s_sig_crop) { if (!s_wave_cool) s_wave_hold = WAVE_HOLD_TICKS; draw_wave(); redraw_strip(); s_sig_crop = cs; }
                else if (strip_idle() != (s_strip_mode == 1)) { draw_buttons(); draw_hint(); }
                else if (s_strip_mode == 1) draw_panel(false);   // knob values and trigger hints follow along
            }
            draw_playhead();
            draw_meter(false);
            break;
        }
        case EV_TIMER_REPEATING_SLOW: {
            tape_autosave_kick();
            tape_drop_adopt_kick();          // finish a crop once its file is closed
            tape_card_service();
            if (tape_web_load_service()) { main_full_redraw(); break; }   // a web load landed: new take, new page
            // (record growth and the state recolour moved to the FAST tick: wave_follow)
            unsigned cs = crop_sig();
            if (cs != s_sig_crop) { draw_wave(); redraw_strip(); s_sig_crop = cs; }
            // expire the crop-drop note, repainting when the writer finishes so
            // ">TLP_0007..." loses its ellipsis the moment the file is closed
            if (tp.drop_ticks > 0) {
                bool sb = tp.save_busy;
                if (--tp.drop_ticks == 0 || sb != s_drop_busy) redraw_strip();
                s_drop_busy = sb;
            }
            draw_playhead();
            break;
        }
        default: break;
    }
    return 0;
}

// ---- Setup (shared framework) ------------------------------------------------
// Tape/transport params + edit actions live here; the FX rack lives on three
// slot rows (FX1/FX2 generic + FX3 reverb), each opening the shared dynamic
// per-slot sub-page (Effect select + its params). Keeps this list readable.
// The rows live in ONE table (ptab, as the Looper's do): label, kind, value
// string and what a press or turn does, side by side. They were four parallel
// things keyed by magic row numbers. The preset stays hand-written in tape.c
// (its values are floats and enums the table does not store).
// Not rows (12-19), each because it is somewhere better: Normalize, Reverse,
// Fade, Crop Loop, Load Sample and FX Route are on the Live page; Crop Beats is
// what the Length knob does; the scrub knob is fixed end to end.
//
// Tape Size and Channels wipe the tape: with a take on it the first press only
// asks, the second does it. Any other row, or leaving the page, withdraws it.
static int s_wipe_ask = -1;

static const char *const tp_feel_name[TPL_N] = { "slide", "repeat", "hop" };
// (the old fourth value, "one-shot", was "restart" + once: once is the Play Mode row now, and works with all three)
static const char *const tp_tr1_name[3] = { "start/stop", "restart", "hold" };
static int tp_tr1_now(void) { return tp.play_trig < 3 ? tp.play_trig : 0; }
static const char *stopped_or(const char *s) { return (!tp.playing && !tp.recording) ? s : "stop first"; }

// a row's value string / its adjust / its action. ADJ and ACT withdraw a
// pending "clears tape: again" first, which is what makes any other row cancel it.
#define VAL(name) static void v_##name(char *v, size_t n)
#define ADJ(name) static void a_##name##_do(int dir); \
                  static void a_##name(int dir) { s_wipe_ask = -1; a_##name##_do(dir); } \
                  static void a_##name##_do(int dir)
#define ACT(name) static int x_##name##_do(void); \
                  static int x_##name(void) { s_wipe_ask = -1; return x_##name##_do(); } \
                  static int x_##name##_do(void)

VAL(tr1)   { snprintf(v, n, "%s", tp_tr1_name[tp_tr1_now()]); }
ADJ(tr1)   { tp.play_trig = (int8_t)((tp_tr1_now() + (dir > 0 ? 1 : 2)) % 3); }
// PLAY MODE: what happens at the end of the window, and which way it is read. (TR1's "one-shot" is still there:
// it is "restart" with this row on once, as it always was underneath.) Shows the mode in force in brackets when a
// CV has moved it off the row's own value.
VAL(pmode) { const int b = (tp.play_rev ? 2 : 0) + (tp.play_oneshot ? 1 : 0), e = tape_pmode_eff();
             if (e != b) snprintf(v, n, "%s (%s)", tape_pmode_name[b], tape_pmode_name[e]); else snprintf(v, n, "%s", tape_pmode_name[b]); }
ADJ(pmode) { const int m = (((tp.play_rev ? 2 : 0) + (tp.play_oneshot ? 1 : 0)) + (dir > 0 ? 1 : 3)) % 4;
             tp.play_oneshot = (m & 1) != 0; tp.play_rev = (m & 2) != 0; }
VAL(feel)  { snprintf(v, n, "%s", tp_feel_name[tp.feel]); }
ADJ(feel)  { tape_set_feel((tp.feel + (dir > 0 ? 1 : TPL_N - 1)) % TPL_N); }
VAL(lock)  { snprintf(v, n, "%s", tp.sync ? "on" : "off"); }
ADJ(lock)  { (void)dir; tp.sync = !tp.sync; }
VAL(clksrc){ snprintf(v, n, "%s", clock_source_name(clock_core_src())); }     // core clock
ADJ(clksrc){ clock_ui_cycle_src(dir); }                                       // write-through to the core clock
VAL(bpm)   { snprintf(v, n, "%.0f", clock_core_int_bpm()); }                  // INT / fallback tempo
ADJ(bpm)   { clock_ui_adj_bpm((float)dir); }
VAL(lbeats){ int b = tape_loop_beats();
             if (!b) snprintf(v, n, "-");
             else snprintf(v, n, "%d%s %.1f", b, tp.stamp_src == TPST_GUESS ? " ~" : " =", (double)(TP_RATE * 60.0f / tp.tape_bf)); }
ADJ(lbeats){ int b = tape_loop_beats(); if (b || tp.len) tape_set_loop_beats(b ? b + dir : 4); }   // no stamp yet: start at 4
VAL(tempo) { if (tp.an_state == TPA_RUN) snprintf(v, n, "%d%%", tp.an_progress);
             else if (tp.an_state == TPA_FAIL) snprintf(v, n, "no beat found");
             else if (tp.an_state == TPA_DONE && tp.tape_bf > 0.0f) snprintf(v, n, "%.2f", (double)(TP_RATE * 60.0f / tp.tape_bf));
             else snprintf(v, n, "%s", tp.restore_id[0] ? "run >" : "-"); }
ACT(tempo) { tape_tempo_start(); return 0; }
VAL(fx1)   { snprintf(v, n, "%s >", fxrack_slot_name(&tp_rk, 0)); }
VAL(fx2)   { snprintf(v, n, "%s >", fxrack_slot_name(&tp_rk, 1)); }
VAL(fx3)   { snprintf(v, n, "%s >", fxrack_slot_name(&tp_rk, 2)); }
ACT(fx1)   { s_setup_return = TR_FX1; s_cur_slot = 0; return M_TAPE_FX; }
ACT(fx2)   { s_setup_return = TR_FX2; s_cur_slot = 1; return M_TAPE_FX; }
ACT(fx3)   { s_setup_return = TR_FX3; s_cur_slot = 2; return M_TAPE_FX; }     // reverb
VAL(reso)  { snprintf(v, n, "%.0f%%", tp.res01 * 100); }
ADJ(reso)  { tp.res01 = tp_clampf(tp.res01 + (float)dir * 0.05f, 0, 1); }
VAL(drive) { snprintf(v, n, "%.0f%%", tp.drive * 100); }
ADJ(drive) { tp.drive = tp_clampf(tp.drive + (float)dir * 0.05f, 0, 1); }
VAL(level) { snprintf(v, n, "%.0f%%", tp.level * 100); }
ADJ(level) { tp.level = tp_clampf(tp.level + (float)dir * 0.05f, 0, 1.2f); }
VAL(rsrc)  { snprintf(v, n, "%s", tp.rec_src == TPS_TAPE ? "tape (resample)" : "input"); }
ADJ(rsrc)  { (void)dir; tp.rec_src = tp.rec_src == TPS_INPUT ? TPS_TAPE : TPS_INPUT; }
VAL(mon)   { snprintf(v, n, "%s", tp.monitor ? "on" : "off"); }
ADJ(mon)   { (void)dir; tp.monitor = !tp.monitor; }
VAL(rmode) { snprintf(v, n, "%s", tp.rec_mode == TPR_MOMENTARY ? "hold" : "tap"); }
ADJ(rmode) { (void)dir; tp.rec_mode = tp.rec_mode == TPR_PUNCH ? TPR_MOMENTARY : TPR_PUNCH; }
VAL(rdest) { snprintf(v, n, "%s", tp.rec_dest == TPD_CARD ? "card (long takes)" : "tape"); }
ADJ(rdest) { (void)dir; if (!tp.recording && !tp.playing)   // switch dest only when stopped
                 tp.rec_dest = tp.rec_dest == TPD_TAPE ? TPD_CARD : TPD_TAPE; }
// OVERDUB (back 12-19, Arlo): recording over a take REPLACES it by default;
// "mix" adds the input to what is there, and Dub Keep is how much of the old
// layer each mix pass leaves (100 % = it all stays).
VAL(lview) { snprintf(v, n, "%s", tp.loop_view ? "scope" : "waveform"); }
ADJ(lview) { (void)dir; tp.loop_view = !tp.loop_view; }
VAL(scope) { snprintf(v, n, "%s", tp.scope_mode ? "standing" : "sweep"); }
ADJ(scope) { (void)dir; tp.scope_mode = !tp.scope_mode; }
VAL(ovr)   { snprintf(v, n, "%s", tp.ovr_mix ? "mix" : "replace"); }
ADJ(ovr)   { (void)dir; tp.ovr_mix = !tp.ovr_mix; }
VAL(keep)  { if (tp.ovr_mix) snprintf(v, n, "%d%%", (int)(tp.ovr_keep * 100.0f + 0.5f)); else snprintf(v, n, "- (mix only)"); }
ADJ(keep)  { static const float st[] = { 1.0f, 0.9f, 0.8f, 0.7f, 0.5f };   // 100 > 90 > 80 > 70 > 50 %
             int k = 0;
             for (int q = 0; q < 5; q++) if (fabsf(tp.ovr_keep - st[q]) < fabsf(tp.ovr_keep - st[k])) k = q;
             tp.ovr_keep = st[(k + (dir > 0 ? 1 : 4)) % 5]; }
VAL(cv)    { int on = 0;
             for (int d = 0; d < tp.mtx.n; d++) if (tp.mtx.src[d] >= 0) on++;
             if (on) snprintf(v, n, "%d on >", on); else snprintf(v, n, "edit >"); }
ACT(cv)    { s_setup_return = TR_CV; return M_TAPE_CV; }
VAL(tlen)  { if (s_wipe_ask == TR_TLEN) snprintf(v, n, "clears tape: again"); else snprintf(v, n, "%us", (unsigned)(tp.cap / TP_RATE)); }
static void a_tlen(int dir)
{
    if (tp.len && s_wipe_ask != TR_TLEN) { s_wipe_ask = TR_TLEN; return; }    // ask first
    s_wipe_ask = -1;
    tape_set_len_sel(tp.len_sel + dir < 0 ? TP_LEN_OPTS - 1 : (tp.len_sel + dir) % TP_LEN_OPTS);
}
VAL(chan)  { snprintf(v, n, "%s", s_wipe_ask == TR_CHAN ? "clears tape: again" : tp.stereo ? "stereo" : "mono"); }
static void a_chan(int dir)
{
    (void)dir;
    if (tp.len && s_wipe_ask != TR_CHAN) { s_wipe_ask = TR_CHAN; return; }
    s_wipe_ask = -1;
    tape_set_stereo(!tp.stereo);                       // refuses while the tape rolls
}
VAL(clear) { snprintf(v, n, "%s", stopped_or("wipe >")); }
ACT(clear) { tape_clear(); return 0; }

#define TS_MIX 1u                                       // row state: mix overdub is on
static uint16_t tape_rows_state(void) { return tp.ovr_mix ? TS_MIX : 0; }
#define T_TOG(lab, nm) { lab, NULL, PT_TOGGLE, .render = v_##nm, .adjust = a_##nm }
#define T_RNG(lab, nm) { lab, NULL, PT_RANGE,  .render = v_##nm, .adjust = a_##nm }
#define T_ACT(lab, nm) { lab, NULL, PT_ACTION, .render = v_##nm, .action = x_##nm }
static const pt_row_t tape_rows[TR_N] = {
    [TR_TR1]    = T_TOG("TR1 Mode", tr1),          // start/stop / restart / hold / one-shot
    [TR_PMODE]  = T_TOG("Play Mode", pmode),       // loop / once / rev loop / rev once (also a CV Matrix destination)
    [TR_FEEL]   = T_TOG("Loop Feel", feel),        // slide / repeat / hop: how scrub and Length behave on a take with a grid
    [TR_LOCK]   = T_TOG("Clock Lock", lock),       // a take follows the clock by speed, and a fresh take ends on a bar
    [TR_CLKSRC] = T_TOG("Clock In", clksrc),
    [TR_BPM]    = T_RNG("Internal BPM", bpm),
    [TR_LBEATS] = T_RNG("Tape Beats", lbeats),     // how many beats the tape holds (the stamp, by hand)
    [TR_TEMPO]  = T_ACT("Find Tempo", tempo),      // the Deck's tempo analysis on the loaded sample
    [TR_FX1]    = T_ACT("FX1", fx1),
    [TR_FX2]    = T_ACT("FX2", fx2),
    [TR_FX3]    = T_ACT("FX3 Reverb", fx3),
    [TR_RESO]   = T_RNG("Filter Reso", reso),
    [TR_DRIVE]  = T_RNG("Input Drive", drive),
    [TR_LEVEL]  = T_RNG("Output Level", level),
    [TR_RSRC]   = T_TOG("Record From", rsrc),
    [TR_MON]    = T_TOG("Input Monitor", mon),
    [TR_LVIEW]  = T_TOG("Loop View", lview),       // the strip while a loop plays: scope (the green trace) / waveform
    [TR_SCOPE]  = T_TOG("Input Scope", scope),     // what a stopped tape's strip shows of the input: sweep / standing
    [TR_RMODE]  = T_TOG("TR2 Mode", rmode),        // tap (press in, press out) / hold (records while held)
    [TR_RDEST]  = T_TOG("Record To", rdest),       // tape (the loop) / card (long takes)
    [TR_OVR]    = T_TOG("Overdub", ovr),           // replace (punch-in) / mix (adds to the tape)
    [TR_KEEP]   = { "Dub Keep", NULL, PT_TOGGLE, .when = TS_MIX, .render = v_keep, .adjust = a_keep },
    [TR_CV]     = T_ACT("CV Matrix", cv),
    [TR_TLEN]   = T_TOG("Tape Size", tlen),        // changing it clears the tape: asks first when there is a take
    [TR_CHAN]   = T_TOG("Channels", chan),         // mono / stereo (stereo halves the tape; changing it clears the tape, asks first)
    [TR_CLEAR]  = T_ACT("Clear Tape", clear),
};
static const ptab_t tape_tab = { .rows = tape_rows, .n_rows = TR_N, .state = tape_rows_state };

static setup_menu_t tape_setup = {
    .tab = &tape_tab,                    // the row count is the table's
    .title = "Tape Setup",
    .aff_label = "Machine", .aff_target = M_MORE,
    .live_target = M_TAPE_MAIN,
};

static int tape_setup_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    if (event == EV_ENTERED_MENU) s_wipe_ask = -1;
    if (event == EV_ENTERED_MENU && s_setup_return >= 0) {   // return from a slot sub-page
        int p = s_setup_return; s_setup_return = -1;
        setup_menu_enter_at(&tape_setup, p);
        return 0;
    }
    return setup_menu_event(&tape_setup, event);
}

// ---- FX slot editor: one slot at a time, rows driven by the shared fxrack ----
// Reached from the FX1/FX2/FX3 Setup rows; the rate effects (delay/flanger/
// tremolo) carry a Sync toggle + Div, and Tape feeds the grid BPM so they lock.
static setup_menu_t tape_fx;             // defined below
static setup_item_t s_tfx_items[FXRACK_MAXROWS];
static int8_t s_tfx_param[FXRACK_MAXROWS];
static int s_tfx_n;

static void tfx_rebuild(void)
{
    s_tfx_n = fxrack_menu_rows(&tp_rk, s_cur_slot, s_tfx_items, s_tfx_param);
    tape_fx.n = s_tfx_n;
    tape_fx.title = s_cur_slot == 0 ? "Tape FX1" : s_cur_slot == 1 ? "Tape FX2" : "Tape FX3";
    if (tape_fx.sel >= s_tfx_n) tape_fx.sel = s_tfx_n - 1;
    if (tape_fx.sel < 0) tape_fx.sel = 0;
}

static void tape_fx_val(int i, char *v, size_t n)
{
    if (i < 0 || i >= s_tfx_n) { v[0] = 0; return; }
    fxrack_menu_val(&tp_rk, s_cur_slot, s_tfx_param[i], v, n);
}

static void tape_fx_adj(int i, int dir)
{
    if (i < 0 || i >= s_tfx_n) return;
    int p = s_tfx_param[i];
    fxrack_menu_adj(&tp_rk, s_cur_slot, p, dir);
    if (p < 0) tfx_rebuild();            // effect changed -> param rows changed
}

static setup_menu_t tape_fx = {
    .items = s_tfx_items,
    .n = 0,                              // set by tfx_rebuild()
    .title = "Tape FX",                  // overwritten per-slot by tfx_rebuild()
    .aff_label = "Setup", .aff_target = M_TAPE_SETUP,
    .live_target = M_TAPE_MAIN,
    .render = tape_fx_val, .adjust = tape_fx_adj, .action = NULL,
};

static int tape_fx_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    if (event == EV_ENTERED_MENU) tfx_rebuild();   // dynamic row set for s_cur_slot
    return setup_menu_event(&tape_fx, event);
}

// ---- CV matrix page (the shared cvmtx widget drives everything) -----------------
static int tape_cv_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    if (event == EV_ENTERED_MENU)
        tape_mtx_refresh_labels();   // FX rows rename with the loaded effects
    return cvmtx_menu_event(&tp.mtx, event, "Tape CV Matrix",
                            M_TAPE_SETUP, M_TAPE_MAIN);
}

// ---- Load Sample (shared browser) ----------------------------------------------
static int tape_load_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    if (event == EV_ENTERED_MENU) {
        // open in Tape's home folder (Arlo 2026-07-25), same as Drums/Slicer do.
        // The old "don't force usr/TAPE, it starts empty" reasoning is stale —
        // takes and crops land there now. Every other folder is still one scroll
        // away, and an empty folder just clamps the cursor onto the folder rows.
        sample_browser_enter_dir(true, "Load to Tape", "", SAMPLE_DIR_TAPE);
        return 0;
    }
    int r = sample_browser_event(event);
    // back to where it was opened from: Setup's row, or Live (cancel always
    // went to the top of Setup)
    if (r == 1) { s_setup_return = -1; tape_load(sample_browser_selected()); return M_TAPE_MAIN; }
    if (r == 2) return M_TAPE_MAIN;
    return 0;
}

// ---- wiring ---------------------------------------------------------------------
static void tape_register_pages(void *menusys)
{
    menusys_t *_ms = (menusys_t *)menusys;
    menusys_new_item(_ms, M_TAPE_MAIN);  menusys_item_set_default_cb(_ms, M_TAPE_MAIN, tape_main_handler);
    menusys_new_item(_ms, M_TAPE_SETUP); menusys_item_set_default_cb(_ms, M_TAPE_SETUP, tape_setup_handler);
    menusys_new_item(_ms, M_TAPE_LOAD);  menusys_item_set_default_cb(_ms, M_TAPE_LOAD, tape_load_handler);
    menusys_new_item(_ms, M_TAPE_FX);    menusys_item_set_default_cb(_ms, M_TAPE_FX, tape_fx_handler);
    menusys_new_item(_ms, M_TAPE_CV);    menusys_item_set_default_cb(_ms, M_TAPE_CV, tape_cv_handler);
}

static int tape_main_event(int event, void *ev_data)
{
    (void)ev_data;
    tape_autosave_kick();   // machine-ambient: spawn a requested auto-save from any Tape page
    tape_card_service();    // machine-ambient: keep the card recorder armed from any Tape page
    tape_web_load_service();   // a web 'load to machine' from a non-Live Tape page
    if (event == EV_ENTERED_MENU || event == EV_TIMER_REPEATING_SLOW) {
        int fh = TFT_getfontheight();
        _bg = TFT_BLACK; TFT_fillRect(0, fh + 12, _width, 24, _bg);
        char s[64];
        snprintf(s, sizeof(s), "Tape: %s %.1fs/%us", tp.recording ? "REC" : tp.playing ? "PLAY" : "stop",
                 (float)tp.pos / TP_RATE, (unsigned)(tp.cap / TP_RATE));
        _fg = TFT_LIGHTGREY;
        TFT_print(s, 6, fh + 16);
    }
    return 0;
}

static const char *const tape_main_items[] = { "Tape", "Setup" };
static const int tape_main_targets[] = { M_TAPE_MAIN, M_TAPE_SETUP };

extern const httpd_uri_t tape_web_uris[];
// every slow tick on ANY Tape page (Setup, FX, CV, browser): the background
// services the Live page's own tick runs, plus the quiet-pause edit save
void tape_ambient(void)
{
    tape_autosave_kick();
    tape_drop_adopt_kick();
    tape_card_service();
    tape_web_load_service();
    tape_edit_save_tick();
}

const machine_ui_t tape_menu_ui = {
    .main_items = tape_main_items,
    .main_targets = tape_main_targets,
    .n_main = 2,
    .register_pages = tape_register_pages,
    .main_event = tape_main_event,
    .boot_target = M_TAPE_MAIN,
    .setup = &tape_setup,
    .ambient = tape_ambient,
    .web_uris = tape_web_uris,
    .n_web_uris = 1,
    .caps = MC_CLOCK | MC_MATRIX | MC_FX,
};
