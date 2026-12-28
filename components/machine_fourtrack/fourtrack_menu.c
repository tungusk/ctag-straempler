// Four-track card recorder — the page. A tape deck up top (two reels that turn with the transport, the pack
// moving from the left reel to the right as the song goes by, a counter between them), four track lanes with
// a level meter each, then the TR1 / TR2 line and the knob strip as on every machine.
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <esp_http_server.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "menusys.h"
#include "menu_types.h"
#include "menutft.h"
#include "ui_events.h"
#include "tft.h"
#include "tftspi.h"
#include "machine.h"
#include "audio.h"
#include "cvmtx.h"
#include "setup_menu.h"
#include "knobstrip.h"
#include "btnline.h"
#include "fourtrack_priv.h"

static const color_t C_BG = {0, 0, 0}, C_DECK = {22, 24, 30}, C_PACK = {96, 70, 44}, C_HUB = {205, 205, 200},
                     C_DIM = {70, 74, 90}, C_TXT = {150, 155, 172}, C_EXT = {58, 76, 120}, C_EXTM = {48, 50, 60},
                     C_REC = {240, 70, 55}, C_PLAY = {40, 210, 95}, C_WAIT = {235, 180, 50}, C_STOP = {35, 120, 255};

// ---- geometry ----
#define DK_Y   2
#define DK_H   64
#define RL_R   27                    // reel: the flange
#define RL_HUB 9
#define RL_LX  38
#define RL_RX  (_width - 38)
#define RL_CY  (DK_Y + 30)
#define LN_Y   69                    // lanes
#define LN_H   27
#define LN_X   26
#define LN_W   222
#define BAR_H  20                    // the tape inside a lane
#define VU_X   254
#define VU_W   62
#define STRIP_Y (_height - KSTRIP_H)

static int  s_item;                  // 0..3 a track, 4 = LOOP, 5 = the counter (press: the encoder winds the tape by bars)
static bool s_wind;
static kstrip_t s_strip;
static uint32_t s_view;              // frames across the lanes
static uint32_t s_view0;             // the frame at their left edge (a loop fills the lanes: it is all the tape does)
static unsigned s_fsig[FT_TRACKS];
static uint16_t s_col[FT_TRACKS][LN_W];      // what each column of each lane shows (0xFFFF = draw it)
static int  s_vu[FT_TRACKS], s_vuf[FT_TRACKS];
static unsigned s_mini[FT_TRACKS];
static int  s_pack[2] = {-1, -1};
static float s_ang[2];
static bool s_spk[2];
static unsigned s_hsig, s_dsig;

static uint32_t view_len(void)
{
    if (ft.loop_on && ft.loop_b > ft.loop_a + 1000) return ft.loop_b - ft.loop_a;
    uint32_t v = fourtrack_song_len();
    if (ft.pos > v) v = ft.pos;
    const uint32_t min = (uint32_t)(ft.bar_frames > 1000.0f ? ft.bar_frames * 8.0f : FT_RATE * 16.0f);
    if (v < min) v = min;
    return v + v / 16;               // a little room at the right
}
static int fx(uint32_t f) { if (f < s_view0) return 0; const uint64_t x = (uint64_t)(f - s_view0) * LN_W / (s_view ? s_view : 1); return (int)(x >= LN_W ? LN_W - 1 : x); }

// ---- the deck: two reels, the tape between them past a head, the counter ----
static const color_t C_FLG = {58, 62, 74}, C_SPK = {44, 44, 52};
static void spokes(int i, float a, color_t c)
{
    const int cx = i ? RL_RX : RL_LX;
    for (int k = 0; k < 3; k++) {
        const float t = a + (float)k * 2.0943951f;
        const int x0 = cx + (int)lroundf(3.0f * cosf(t)), y0 = RL_CY + (int)lroundf(3.0f * sinf(t));
        const int x1 = cx + (int)lroundf((RL_HUB - 1) * cosf(t)), y1 = RL_CY + (int)lroundf((RL_HUB - 1) * sinf(t));
        TFT_drawLine(x0, y0, x1, y1, c);
    }
}
static void reel(int i, int pack)
{
    const int cx = i ? RL_RX : RL_LX;
    TFT_fillCircle(cx, RL_CY, RL_R, C_FLG);                 // the flange
    TFT_fillCircle(cx, RL_CY, pack, C_PACK);                // the tape wound on it
    TFT_drawCircle(cx, RL_CY, pack, (color_t){140, 104, 66});
    TFT_drawCircle(cx, RL_CY, RL_R, C_DIM);
    TFT_fillCircle(cx, RL_CY, RL_HUB, C_HUB);
    TFT_fillCircle(cx, RL_CY, 2, C_BG);
    s_spk[i] = false;
}
static void deck_tape(bool force)
{
    // the tape runs from the bottom of one reel to the other, under the head in the middle
    const bool rec = ft.rec_on, play = ft.playing;
    const unsigned sig = (rec ? 2u : 0u) + (play ? 1u : 0u) + (ft.rec_wait ? 4u : 0u);
    if (!force && sig == s_dsig) return;
    s_dsig = sig;
    const int y = DK_Y + DK_H - 5, hx = _width / 2;
    TFT_drawFastHLine(RL_LX, y, RL_RX - RL_LX, C_PACK);
    TFT_fillRect(RL_LX - 2, y - 2, 5, 5, C_FLG); TFT_fillRect(RL_RX - 2, y - 2, 5, 5, C_FLG);       // guide posts
    TFT_fillRoundRect(hx - 9, y - 3, 18, 7, 2, rec ? C_REC : ft.rec_wait ? C_WAIT : play ? C_PLAY : C_STOP);
}
static void deck_reels(bool force)
{
    // the pack: all on the left at the start, all on the right at the end of what is in view
    float t = s_view ? (float)ft.pos / (float)s_view : 0.0f; if (t > 1) t = 1;
    const int lo = RL_HUB + 3, span = RL_R - 2 - lo;
    const int pl = lo + (int)lroundf(sqrtf(1.0f - t) * (float)span), pr = lo + (int)lroundf(sqrtf(t) * (float)span);
    if (force || pl != s_pack[0]) { reel(0, pl); s_pack[0] = pl; }
    if (force || pr != s_pack[1]) { reel(1, pr); s_pack[1] = pr; }
    const float a = (float)ft.pos / (float)FT_RATE * 4.2f;         // two thirds of a turn a second
    for (int i = 0; i < 2; i++) {
        if (s_spk[i] && fabsf(a - s_ang[i]) < 0.02f) continue;
        if (s_spk[i]) spokes(i, s_ang[i], C_HUB);
        spokes(i, a, C_SPK);
        s_ang[i] = a; s_spk[i] = true;
    }
}
static void deck_text(bool force)
{
    const uint32_t pos = ft.pos;
    const unsigned ds = (unsigned)((uint64_t)pos * 10 / FT_RATE);
    const float bar = ft.bar_frames;
    const int barn = bar > 1000.0f ? (int)((float)pos / bar) + 1 : 0;
    const int beat = bar > 1000.0f ? (int)(fmodf((float)pos, bar) / (bar * 0.25f)) + 1 : 0;
    const unsigned sig = ds * 131u + (unsigned)ft.song * 7u + (ft.loop_on ? 3u : 0u) + (unsigned)ft.bars * 17u + (unsigned)s_item * 5u + (s_wind ? 9001u : 0u) + (unsigned)ft.la_bar * 257u
                       + (unsigned)(bar / 16.0f) * 1021u + (ft.locked && ft.sync ? 11u : 0u) + (unsigned)(barn * 4 + beat) * 4099u + (unsigned)ft.src * 37u + (ft.mix ? 41u : 0u) + (unsigned)ft.speed * 53u + (unsigned)(ft.pitch + 12) * 59u;
    if (!force && sig == s_hsig) return;
    s_hsig = sig;
    const int x0 = RL_LX + RL_R + 4, x1 = RL_RX - RL_R - 4, w = x1 - x0;
    _bg = C_DECK; TFT_fillRect(x0, DK_Y + 2, w, DK_H - 10, C_DECK);
    char s[384];
    TFT_setFont(DEJAVU24_FONT, NULL);
    snprintf(s, sizeof(s), "%u:%02u.%u", ds / 600, ds / 10 % 60, ds % 10);
    { const int tw = TFT_getStringWidth(s), tx = x0 + (w - tw) / 2;
      _fg = s_wind ? C_PLAY : TFT_WHITE; TFT_print(s, tx, DK_Y + 3);
      if (s_item == 5) TFT_fillRect(tx, DK_Y + 26, tw, 2, s_wind ? C_PLAY : TFT_WHITE); }
    TFT_setFont(DEF_SMALL_FONT, NULL);
    const float bpm = bar > 1000.0f ? 4.0f * 60.0f * FT_RATE / bar : 0.0f;
    char sp[12] = "";
    if (ft.pitch) snprintf(sp, sizeof(sp), " %+d%%", ft.pitch);
    snprintf(s, sizeof(s), "S%02d  %d.%d  %.1f%s%s%s", ft.song, barn, beat, bpm, ft.locked && ft.sync ? " CLK" : "", ft.speed == 0 ? " x1/2" : ft.speed == 2 ? " x2" : "", sp);
    _fg = C_TXT; TFT_print(s, x0 + (w - TFT_getStringWidth(s)) / 2, DK_Y + 29);
    static const char *const srcn[] = { "IN L", "IN R", "IN L+R", "BOUNCE", "STEREO" };
    char lp[24];
    if (ft.loop_on || s_item == 4) snprintf(lp, sizeof(lp), "LOOP %d+%d", ft.la_bar + 1, ft.bars); else snprintf(lp, sizeof(lp), "LOOP OFF");
    snprintf(s, sizeof(s), "%s %s", srcn[ft.src % FT_SRC_N], ft.mix ? "MIX" : "REPL");
    const int lw = TFT_getStringWidth(lp) + 8, sw = TFT_getStringWidth(s), tot = lw + 8 + sw, bx = x0 + (w - tot) / 2, by = DK_Y + 42;
    const int fh = TFT_getfontheight();
    if (s_item == 4) { TFT_fillRect(bx, by - 2, lw, fh + 3, TFT_WHITE); _bg = TFT_WHITE; _fg = TFT_BLACK; }
    else { _bg = C_DECK; _fg = ft.loop_on ? TFT_WHITE : C_DIM; TFT_drawRect(bx, by - 2, lw, fh + 3, ft.loop_on ? TFT_WHITE : C_DIM); }
    TFT_print(lp, bx + 4, by);
    _bg = C_DECK; _fg = ft.src == FT_SRC_TRACKS ? C_WAIT : C_DIM; TFT_print(s, bx + lw + 8, by);
    TFT_setFont(DEFAULT_FONT, NULL);
    _bg = C_BG;
}

// ---- the lanes: each column of each track is a small state, drawn when it changes ----
static uint16_t col_want(int k, int x, int hx, int la, int lb)
{
    const ft_track_t *t = &ft.tr[k];
    uint16_t v = 0;
    const uint32_t f0 = s_view0 + (uint32_t)((uint64_t)x * s_view / LN_W), f1 = s_view0 + (uint32_t)((uint64_t)(x + 1) * s_view / LN_W);
    if (t->len && f0 < t->len) {
        v |= 0x20;                                          // there is tape here
        int pk = 0;
        if (t->pk) {
            uint32_t b0 = f0 >> FT_PKSH, b1 = (f1 - 1) >> FT_PKSH;
            if (b1 >= FT_PKN) b1 = FT_PKN - 1;
            const uint32_t step = (b1 - b0) / 8 + 1;        // (a long song: a few buckets of each column, not all of them)
            for (uint32_t b = b0; b <= b1; b += step) if (t->pk[b] > pk) pk = t->pk[b];
        }
        if (pk > 1) {                                       // 42 dB over half the bar's height
            const float db = 20.0f * log10f((float)(pk - 1) / 255.0f);
            int h = (int)((db + 42.0f) / 42.0f * (BAR_H / 2)); if (h < 1) h = 1; if (h > BAR_H / 2) h = BAR_H / 2;
            v |= (uint16_t)h;
        }
    }
    if (t->mute) v |= 0x40;
    if (ft.loop_on && x >= la && x <= lb) v |= 0x80;        // inside the loop
    if (ft.loop_on && (x == la || x == lb)) v |= 0x100;
    if (x == hx) v |= 0x200;
    if (k == (ft.sel & 3)) v |= 0x400;
    if (ft_is_rec(k)) v |= 0x800;
    return v;
}
static void col_draw(int k, int x, uint16_t v)
{
    const int y = LN_Y + k * LN_H + (LN_H - BAR_H) / 2, X = LN_X + x;
    if (v & 0x200) { TFT_drawFastVLine(X, y, BAR_H, (v & 0x800) ? C_REC : TFT_WHITE); return; }
    if (v & 0x100) { TFT_drawFastVLine(X, y, BAR_H, (color_t){235, 180, 50}); return; }
    const color_t bg = (v & 0x80) ? (color_t){30, 28, 16} : (v & 0x20) ? (color_t){14, 18, 30} : C_BG;
    const int h = v & 0x1F;
    if (!h) { TFT_drawFastVLine(X, y, BAR_H, bg); if (v & 0x20) TFT_drawPixel(X, y + BAR_H / 2, (v & 0x40) ? C_EXTM : C_EXT, 1); return; }
    const color_t wc = (v & 0x40) ? (color_t){66, 68, 80} : (v & 0x400) ? (color_t){214, 224, 244} : (color_t){104, 128, 190};
    const int top = y + BAR_H / 2 - h;
    if (top > y) TFT_drawFastVLine(X, y, top - y, bg);
    TFT_drawFastVLine(X, top, 2 * h, wc);
    if (top + 2 * h < y + BAR_H) TFT_drawFastVLine(X, top + 2 * h, y + BAR_H - top - 2 * h, bg);
}
static void lane_frame(int k)
{
    const ft_track_t *t = &ft.tr[k];
    const int y = LN_Y + k * LN_H, by = y + (LN_H - BAR_H) / 2;
    const bool rec = ft_is_rec(k), wait = ft_is_wait(k);
    char n[4]; snprintf(n, sizeof(n), "%d", k + 1);
    TFT_setFont(DEJAVU18_FONT, NULL);
    const bool sel = (ft.sel & 3) == k;      // the track under the knobs; its plate dims while the encoder is on LOOP or the counter
    const color_t plate = s_item < 4 ? TFT_WHITE : (color_t){120, 124, 138};
    TFT_fillRect(1, y + 3, 21, LN_H - 6, sel ? plate : rec ? C_REC : C_BG);
    _bg = sel ? plate : rec ? C_REC : C_BG; _fg = sel ? TFT_BLACK : rec ? TFT_WHITE : t->mute ? C_DIM : C_TXT;
    TFT_print(n, 1 + (21 - TFT_getStringWidth(n)) / 2, y + (LN_H - TFT_getfontheight()) / 2);
    TFT_setFont(DEFAULT_FONT, NULL); _bg = C_BG;
    const color_t fc = rec ? C_REC : wait ? C_WAIT : sel ? C_TXT : (color_t){44, 48, 60};
    TFT_drawRect(LN_X - 2, by - 2, LN_W + 4, BAR_H + 4, fc);
    TFT_drawRect(LN_X - 1, by - 1, LN_W + 2, BAR_H + 2, rec ? C_REC : C_BG);
}
static void lanes_update(bool force)
{
    const uint32_t v = view_len();
    const uint32_t v0 = ft.loop_on && ft.loop_b > ft.loop_a + 1000 ? ft.loop_a : 0;
    if (v > s_view || v < s_view - s_view / 3 || !s_view || v0 != s_view0) { s_view = v; s_view0 = v0; force = true; }
    if (force) memset(s_col, 0xFF, sizeof(s_col));
    const int hx = fx(ft.pos), la = fx(ft.loop_a), lb = fx(ft.loop_b ? ft.loop_b - 1 : 0);
    int budget = force ? 4 * LN_W : 160;                    // columns a frame: the bus is shared with the sound's memory
    static int s_x0;
    for (int k = 0; k < FT_TRACKS; k++) {
        const unsigned fs = ((ft.sel & 3) == k ? (s_item < 4 ? 1u : 16u) : 0u) + (ft_is_rec(k) ? 2u : 0u) + (ft_is_wait(k) ? 4u : 0u) + (ft.tr[k].mute ? 8u : 0u);
        if (force || fs != s_fsig[k]) { lane_frame(k); s_fsig[k] = fs; }
    }
    for (int i = 0; i < LN_W && budget > 0; i++) {
        const int x = (s_x0 + i) % LN_W;
        for (int k = 0; k < FT_TRACKS; k++) {
            const uint16_t w = col_want(k, x, hx, la, lb);
            if (w != s_col[k][x]) { col_draw(k, x, w); s_col[k][x] = w; budget--; }
        }
        if (budget <= 0) s_x0 = x + 1;
    }
    // the playhead never waits for the budget
    for (int k = 0; k < FT_TRACKS; k++) { const uint16_t w = col_want(k, hx, hx, la, lb); if (w != s_col[k][hx]) { col_draw(k, hx, w); s_col[k][hx] = w; } }

    // meters: the peak falls a little each frame; the recording track shows what is coming in
    for (int k = 0; k < FT_TRACKS; k++) {
        int pkv = ft.vu[k]; ft.vu[k] = 0;
        const bool rec = (ft_is_rec(k)) || (ft_is_wait(k));
        // stopped: the selected track's meter shows what is at the input, for setting a level before the take
        const bool ready = !rec && !ft.playing && k == (ft.sel & 3) && ft.src != FT_SRC_TRACKS;
        if ((rec || ready) && ft.src != FT_SRC_TRACKS) pkv = ft.vu_in;
        if (pkv > s_vuf[k]) s_vuf[k] = pkv; else s_vuf[k] -= s_vuf[k] / 5 + 40;
        if (s_vuf[k] < 0) s_vuf[k] = 0;
        int px = 0;                                         // 48 dB over the bar
        if (s_vuf[k] > 130) { const float db = 20.0f * log10f((float)s_vuf[k] / 32768.0f); px = (int)((db + 48.0f) / 48.0f * VU_W); if (px < 0) px = 0; if (px > VU_W) px = VU_W; }
        const int key = px + (rec ? 1000 : ready ? 2000 : 0);
        if (!force && key == s_vu[k]) continue;
        const int y = LN_Y + k * LN_H + 5, h = 8;
        const int hot = VU_W * 42 / 48;                     // the last 6 dB
        if (px > 0) TFT_fillRect(VU_X, y, px < hot ? px : hot, h, rec ? C_REC : ready ? C_WAIT : C_PLAY);      // (a width of 0 draws one column)
        if (px > hot) TFT_fillRect(VU_X + hot, y, px - hot, h, C_WAIT);
        if (px < VU_W) TFT_fillRect(VU_X + px, y, VU_W - px, h, (color_t){26, 28, 36});
        s_vu[k] = key;
    }
    ft.vu_in = 0;
    // under each meter, the strip at a glance: level as a bar, pan as a dot on its line, send and tone as marks
    for (int k = 0; k < FT_TRACKS; k++) {
        const ft_track_t *t = &ft.tr[k];
        const unsigned sg = 1u + t->level + ((unsigned)t->pan << 8) + ((unsigned)t->send << 16) + ((unsigned)t->tone << 24) + (t->mute ? 0x55u : 0u);
        if (!force && sg == s_mini[k]) continue;
        s_mini[k] = sg;
        const int y = LN_Y + k * LN_H + 15;
        const color_t on = t->mute ? C_DIM : C_TXT, dim = (color_t){40, 44, 56};
        TFT_fillRect(VU_X, y, VU_W, 8, C_BG);
        TFT_drawFastHLine(VU_X, y + 1, VU_W, dim);                                   // level
        if (t->level * VU_W / 255 > 0) TFT_fillRect(VU_X, y, t->level * VU_W / 255, 3, on);
        TFT_drawFastHLine(VU_X, y + 6, 28, dim);                                     // pan: a dot on a line
        TFT_fillRect(VU_X + t->pan * 26 / 255, y + 5, 3, 3, on);
        TFT_drawFastHLine(VU_X + 34, y + 6, 12, dim);                                // send
        if (t->send > 2) TFT_fillRect(VU_X + 34, y + 5, 1 + t->send * 11 / 255, 3, (color_t){235, 180, 50});
        TFT_drawFastHLine(VU_X + 50, y + 6, 12, dim);                                // tone: a mark left (low-pass) or right (high-pass) of centre
        if (t->tone < 126) TFT_fillRect(VU_X + 50 + t->tone * 6 / 126, y + 5, 6 - t->tone * 6 / 126, 3, on);
        else if (t->tone > 130) TFT_fillRect(VU_X + 56, y + 5, 1 + (t->tone - 130) * 5 / 125, 3, on);
        else TFT_drawPixel(VU_X + 56, y + 6, on, 1);
    }
}

static void bottom_update(bool force)
{
    kstrip_cell_t c[KSTRIP_N];
    memset(c, 0, sizeof(c));
    const int tn = (ft.sel & 3) + 1;
    const ft_track_t *t = &ft.tr[ft.sel & 3];
    for (int k = 0; k < KSTRIP_N; k++) {
        int d = -1;
        for (int j = 0; j < FTM_N; j++) if (cvmtx_src(&ft.mtx, j) == 4 + k) { d = j; break; }
        if (d < 0) continue;
        c[k].knob01 = ft.mtx.pos01[d]; c[k].live = ft.mtx.live[d];
        if (ft.focus_loop) {         // the knobs are on the loop
            if (d == FTM_PAN) { snprintf(c[k].label, sizeof(c[k].label), "Lp Bar"); KSTRIP_VAL(c[k].val, "%d", ft.la_bar + 1);
                                const int nb = (int)((float)fourtrack_song_len() / (ft.bar_frames > 1.0f ? ft.bar_frames : 1.0f) + 0.999f) - 1;
                                c[k].v01 = nb > 0 ? (float)ft.la_bar / (float)nb : 0.0f; if (c[k].v01 > 1) c[k].v01 = 1; }
            else if (d == FTM_SEND) { snprintf(c[k].label, sizeof(c[k].label), "Lp Len"); KSTRIP_VAL(c[k].val, "%d bar", ft.bars);
                                      int q = 0; for (int i = 0; i < 6; i++) if ((1 << i) == ft.bars) q = i;
                                      c[k].v01 = (float)q / 5.0f; }
            continue;
        }
        switch (d) {
            case FTM_LEVEL: snprintf(c[k].label, sizeof(c[k].label), "Level %d", tn); KSTRIP_VAL(c[k].val, "%d", t->level * 100 / 200); c[k].v01 = (float)t->level / 255.0f; break;
            case FTM_PAN:   snprintf(c[k].label, sizeof(c[k].label), "Pan %d", tn);
                            if (t->pan >= 126 && t->pan <= 130) KSTRIP_VAL(c[k].val, "C"); else KSTRIP_VAL(c[k].val, "%c%d", t->pan < 128 ? 'L' : 'R', abs((int)t->pan - 128) * 100 / 127);
                            c[k].v01 = (float)t->pan / 255.0f; break;
            case FTM_SEND:  snprintf(c[k].label, sizeof(c[k].label), "Send %d", tn); KSTRIP_VAL(c[k].val, "%d", t->send * 100 / 255); c[k].v01 = (float)t->send / 255.0f; break;
            default:        snprintf(c[k].label, sizeof(c[k].label), "Tone %d", tn);
                            if (t->tone >= 126 && t->tone <= 130) KSTRIP_VAL(c[k].val, "flat");
                            else if (t->tone < 126) KSTRIP_VAL(c[k].val, "LP %d", (126 - t->tone) * 100 / 126); else KSTRIP_VAL(c[k].val, "HP %d", (t->tone - 130) * 100 / 125);
                            c[k].v01 = (float)t->tone / 255.0f; break;
        }
    }
    const bool again = kstrip_draw(&s_strip, STRIP_Y, c, C_PLAY);
    char b[16];
    const bool out_soon = ft.rec_on && (ft.rec_out_arm || ft.rec_out);
    const int bt = ft.rec_on ? ft.rec_trk : (ft.rec_wait ? ft.rec_src : ft.src) == FT_SRC_ST ? (ft.sel & 2) : (ft.sel & 3);
    const char *bw = ft.rec_on ? (out_soon ? "OUT" : "REC") : ft.rec_wait ? "WAIT" : ft.src == FT_SRC_TRACKS ? "BOUNCE" : "RECORD";
    if (ft.rec_on ? ft.rec_pair : ft.src == FT_SRC_ST) snprintf(b, sizeof(b), "%s %d+%d", ft.rec_on || ft.rec_wait ? bw : "REC", (bt & 3) + 1, (bt & 3) + 2);
    else snprintf(b, sizeof(b), "%s %d", bw, (bt & 3) + 1);
    const btnline_t l = { .a = ft.arm_play ? "WAIT" : ft.playing ? "STOP" : "PLAY", .b = b,
                          .r = ft.mixdown ? "MIXDOWN" : ft.count > 0 ? "COUNT" : ft.loading ? "LOADING" : ft.tr[ft.sel & 3].bad ? "BAD FILE" : ft.io_err ? "CARD ERR" : ft.rec_drop ? "DROPPED" : ft.sync ? (ft.locked ? "CLOCK" : "NO CLOCK") : "FREE",
                          .ca = ft.arm_play ? C_WAIT : ft.playing ? C_PLAY : BTNLINE_PLAIN,
                          .cb = ft.rec_on ? C_REC : ft.rec_wait ? C_WAIT : BTNLINE_PLAIN, .badge_b = ft.rec_on,
                          .cr = ft.mixdown ? C_REC : (ft.loading || ft.count > 0) ? C_WAIT : (ft.io_err || ft.rec_drop) ? C_REC : BTNLINE_PLAIN };
    btnline_over_strip(STRIP_Y, &l, force || again);
    _bg = C_BG;
}

static void full_redraw(void)
{
    TFT_resetclipwin();
    TFT_fillScreen(C_BG);
    TFT_fillRoundRect(2, DK_Y, _width - 4, DK_H, 6, C_DECK);
    TFT_drawRoundRect(2, DK_Y, _width - 4, DK_H, 6, C_DIM);
    s_view = view_len(); s_view0 = ft.loop_on && ft.loop_b > ft.loop_a + 1000 ? ft.loop_a : 0; s_pack[0] = s_pack[1] = -1;
    deck_tape(true); deck_reels(true); deck_text(true);
    lanes_update(true);
    kstrip_reset(&s_strip);
    bottom_update(true);
}

static int live_handler(int it_id, int event, void *ev_data)
{
    (void)it_id; (void)ev_data;
    static uint32_t s_gen;
    switch (event) {
        case EV_ENTERED_MENU: s_wind = false; s_item = ft.focus_loop ? 4 : (ft.sel & 3); s_gen = ft.song_gen; full_redraw(); break;
        case EV_TIMER_REPEATING_SLOW:
        case EV_TIMER_REPEATING_FAST:
            s_gen = ft.song_gen;
            if (s_item < 4 && s_item != (ft.sel & 3)) s_item = ft.sel & 3;      // the track was picked from elsewhere (the web page)
            deck_tape(false); deck_reels(false); deck_text(false); lanes_update(false); bottom_update(false);
            if (event == EV_TIMER_REPEATING_SLOW) {
                char d[64];
                snprintf(d, sizeof(d), "%c%c%c p%lu L%lu/%lu/%lu/%lu S%lu D%lu E%lu",
                         ft.playing ? 'P' : 's', ft.rec_on ? 'R' : ft.rec_wait ? 'w' : '-', ft.loop_on ? 'L' : '-', (unsigned long)ft.pos,
                         (unsigned long)ft.tr[0].len, (unsigned long)ft.tr[1].len, (unsigned long)ft.tr[2].len, (unsigned long)ft.tr[3].len,
                         (unsigned long)ft.dbg_starve, (unsigned long)ft.rec_drop, (unsigned long)ft.io_err);
                audio_status_set_voices("fourtrack", d);
            }
            break;
        case EV_FWD: case EV_BWD:
            if (s_wind) {            // wind the tape a bar at a time
                const float bar = ft.bar_frames > 1000.0f ? ft.bar_frames : (float)FT_RATE * 2.0f;
                int b = (int)((float)ft.pos / bar + 0.5f) + (event == EV_FWD ? 1 : -1); if (b < 0) b = 0;
                ft.seek_want = (uint32_t)((float)b * bar + 0.5f); ft.cmd_seek = 1;
                break;
            }
            s_item = (s_item + (event == EV_FWD ? 1 : 5)) % 6;
            if (s_item < 4 && !ft.rec_on && !ft.rec_wait) ft.sel = s_item;
            ft.focus_loop = s_item == 4;
            lanes_update(false); deck_text(false); bottom_update(false);
            break;
        case EV_SHORT_PRESS:
            if (s_item == 5) { s_wind = !s_wind; deck_text(false); }
            else if (s_item == 4) ft.cmd_loop = 1;
            else { ft.tr[s_item].mute = !ft.tr[s_item].mute; machine_state_dirty(); }
            break;
        case EV_LONG_PRESS: return M_FOURTRACK_SETUP;
        default: break;
    }
    return 0;
}

// ---- Setup ----
static const setup_item_t ft_setup_items[] = {
    {"Song",       ST_RANGE},
    {"Record",     ST_TOGGLE},    // the source: IN L / IN R / IN L+R / Bounce (the other tracks as they sound)
    {"Rec Mode",   ST_TOGGLE},    // Replace / Mix (add to what is on the track)
    {"Loop Bars",  ST_TOGGLE},
    {"First Take", ST_TOGGLE},    // Loops: the first take of an empty song, punched out, becomes the loop. Runs on: the tape just carries on
    {"TR2 Mode",   ST_TOGGLE},    // tap: each press punches in or out (hold = loop). hold: records while the gate is high
    {"Sync",       ST_TOGGLE},    // with a clock: play, punch and loop on the beat; the bar comes from the clock
    {"Tempo",      ST_RANGE},     // the song's tempo when no clock gives one
    {"Monitor",    ST_TOGGLE},
    {"Echo",       ST_TOGGLE},    // the send bus: echo time in beats
    {"Echo Fdbk",  ST_RANGE},
    {"Echo Level", ST_RANGE},
    {"Reverb",     ST_TOGGLE},
    {"Rev Level",  ST_RANGE},
    {"Tape Speed", ST_TOGGLE},    // Half / Normal / Double: it plays AND records at that speed, as a tape does
    {"Pitch",      ST_RANGE},     // fine speed, -12..+12 %
    {"Click",      ST_TOGGLE},    // the metronome: Off / Record / Always
    {"Count-In",   ST_TOGGLE},    // one bar of clicks before a record from a stop
    {"Mixdown",    ST_ACTION},    // the whole song to a stereo take in usr/REC
    {"Clear Track",ST_ACTION},
    {"Undo Take",  ST_ACTION},    // put back what the last take replaced
};
static void ft_setup_val(int i, char *v, size_t n)
{
    static const char *const srcn[] = { "Input L", "Input R", "Input L+R", "Bounce", "Stereo pair" };
    switch (i) {
        case 0: snprintf(v, n, "%02d", ft.song); break;
        case 1: snprintf(v, n, "%s", srcn[ft.src % FT_SRC_N]); break;
        case 2: snprintf(v, n, "%s", ft.mix ? "Mix" : "Replace"); break;
        case 3: snprintf(v, n, "%d", ft.bars); break;
        case 4: snprintf(v, n, "%s", ft.autoloop ? "Loops" : "Runs on"); break;
        case 5: snprintf(v, n, "%s", ft.tr2_hold ? "hold" : "tap"); break;
        case 6: snprintf(v, n, "%s", ft.sync ? "ON" : "OFF"); break;
        case 7: snprintf(v, n, "%d", ft.bpm10 / 10); break;
        case 8: snprintf(v, n, "%s", ft.monitor ? "ON" : "OFF"); break;
        case 9: snprintf(v, n, "%s", fourtrack_echo_names[ft.echo % FT_NECHO]); break;
        case 10: snprintf(v, n, "%d%%", ft.echo_fb); break;
        case 11: snprintf(v, n, "%d%%", ft.echo_lv); break;
        case 12: snprintf(v, n, "%s", ft.rv_mode == RV_OFF ? "Off" : reverb_mode_name(ft.rv_mode)); break;
        case 13: snprintf(v, n, "%d%%", ft.rv_lv); break;
        case 14: snprintf(v, n, "%s", ft.speed == 0 ? "Half" : ft.speed == 2 ? "Double" : "Normal"); break;
        case 15: if (ft.pitch) snprintf(v, n, "%+d%%", ft.pitch); else snprintf(v, n, "0%%"); break;
        case 16: snprintf(v, n, "%s", ft.click == 0 ? "Off" : ft.click == 1 ? "Record" : "Always"); break;
        case 17: snprintf(v, n, "%s", ft.countin ? "1 bar" : "Off"); break;
        case 18: snprintf(v, n, "%s", ft.mixdown ? "running" : "to usr/REC"); break;
        case 19: snprintf(v, n, "track %d", ft.sel + 1); break;
        case 20: snprintf(v, n, "%s", ft.undo_ok ? "ready" : "-"); break;
        default: v[0] = 0; break;
    }
}
static int stepc(int v, int d, int lo, int hi) { v += d; return v < lo ? lo : v > hi ? hi : v; }
static void ft_setup_adj(int i, int dir)
{
    const int d = dir > 0 ? 1 : -1;
    switch (i) {
        case 0: { int s = ft.song + d; if (s < 1) s = 99; if (s > 99) s = 1; ft.song = s; ft.song_req = true; break; }
        case 1: ft.src = (uint8_t)((ft.src + (d > 0 ? 1 : FT_SRC_N - 1)) % FT_SRC_N); break;
        case 2: ft.mix = !ft.mix; break;
        case 3: { static const uint8_t bt[] = {1, 2, 4, 8, 16, 32}; int k = 2;
                  for (int q = 0; q < 6; q++) if (bt[q] == ft.bars) k = q;
                  ft.bars = bt[(k + (d > 0 ? 1 : 5)) % 6]; if (ft.loop_on) ft.cmd_loop = 2; break; }
        case 4: ft.autoloop = !ft.autoloop; break;
        case 5: ft.tr2_hold = !ft.tr2_hold; break;
        case 6: ft.sync = !ft.sync; break;
        case 7: ft.bpm10 = (uint16_t)stepc(ft.bpm10, d * 10, 400, 2400); if (ft.loop_on) ft.cmd_loop = 2; break;
        case 8: ft.monitor = !ft.monitor; break;
        case 9: ft.echo = (uint8_t)((ft.echo + (d > 0 ? 1 : FT_NECHO - 1)) % FT_NECHO); break;
        case 10: ft.echo_fb = (uint8_t)stepc(ft.echo_fb, d * 5, 0, 90); break;
        case 11: ft.echo_lv = (uint8_t)stepc(ft.echo_lv, d * 5, 0, 100); break;
        case 12: fourtrack_set_reverb((ft.rv_mode + (d > 0 ? 1 : RV_N_MODES - 1)) % RV_N_MODES, ft.rv_lv); break;
        case 13: fourtrack_set_reverb(ft.rv_mode, stepc(ft.rv_lv, d * 5, 0, 100)); break;
        case 14: ft.speed = (uint8_t)stepc(ft.speed, d, 0, 2); break;
        case 15: ft.pitch = (int8_t)stepc(ft.pitch, d, -12, 12); break;
        case 16: ft.click = (uint8_t)((ft.click + (d > 0 ? 1 : 2)) % 3); break;
        case 17: ft.countin = !ft.countin; break;
        default: break;
    }
}
static int ft_setup_action(int i)
{
    if (i == 18) {                   // the core opens the take's file here; the audio task starts and ends it
        if (!ft.mixdown && fourtrack_song_len() && audio_bounce_arm()) ft.mixdown = 1;
        return M_FOURTRACK_LIVE;
    }
    if (i == 19) { ft.clear_trk = ft.sel; ft.clear_req = true; return M_FOURTRACK_LIVE; }
    if (i == 20) { ft.undo_req = true; return M_FOURTRACK_LIVE; }
    return 0;
}
static setup_menu_t ft_setup = {
    .items = ft_setup_items, .n = 21, .title = "4Track Setup", .aff_label = "Machine", .aff_target = M_MORE,
    .live_target = M_FOURTRACK_LIVE, .render = ft_setup_val, .adjust = ft_setup_adj, .action = ft_setup_action,
};
static int setup_handler(int it_id, int event, void *ev_data) { (void)it_id; (void)ev_data; return setup_menu_event(&ft_setup, event); }

static void register_pages(void *menusys)
{
    menusys_t *ms = (menusys_t *)menusys;
    menusys_new_item(ms, M_FOURTRACK_LIVE);  menusys_item_set_default_cb(ms, M_FOURTRACK_LIVE, live_handler);
    menusys_new_item(ms, M_FOURTRACK_SETUP); menusys_item_set_default_cb(ms, M_FOURTRACK_SETUP, setup_handler);
}
static int main_event(int event, void *ev_data) { (void)event; (void)ev_data; return 0; }
static const char *const main_items[] = {"Live", "Setup"};
static const int main_targets[] = {M_FOURTRACK_LIVE, M_FOURTRACK_SETUP};

const machine_ui_t fourtrack_menu_ui = {
    .main_items = main_items, .main_targets = main_targets, .n_main = 2,
    .register_pages = register_pages, .main_event = main_event,
    .boot_target = M_FOURTRACK_LIVE, .setup = &ft_setup,
};
