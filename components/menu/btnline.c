#include <string.h>
#include "btnline.h"
#include "knobstrip.h"

const color_t BTNLINE_PLAIN = {150, 155, 172}, BTNLINE_PLAY = {40, 210, 95},
              BTNLINE_REC = {240, 70, 55}, BTNLINE_WAIT = {235, 180, 50};

static unsigned hash_s(unsigned sig, const char *q) { for (; q && *q; q++) sig = (sig ^ (unsigned char)*q) * 16777619u; return sig * 31u + 7u; }
static unsigned hash_c(unsigned sig, color_t c) { return (sig ^ (unsigned)(c.r | (c.g << 8) | (c.b << 16))) * 16777619u; }

void btnline_draw(int y, int bottom, const btnline_t *l, bool force)
{
    static unsigned s_sig; static int s_y = -1, s_bottom = -1;
    const char *r = l->r ? l->r : "";
    unsigned sig = 2166136261u + (l->badge_a ? 977u : 0u) + (l->badge_b ? 1954u : 0u);
    sig = hash_s(sig, l->a); sig = hash_s(sig, l->b); sig = hash_s(sig, r);
    sig = hash_c(sig, l->ca); sig = hash_c(sig, l->cb); sig = hash_c(sig, l->cr);
    if (!force && sig == s_sig && y == s_y && bottom == s_bottom) return;
    s_sig = sig; s_y = y; s_bottom = bottom;
    const color_t fg0 = _fg, bg0 = _bg;
    // the big font, moved up if it has to be; only a line with no room at all (a screen's last rows) goes small
    int big = bottom - y < 14 ? DEF_SMALL_FONT : DEJAVU18_FONT;
    TFT_setFont(big, NULL);
    const int fh = TFT_getfontheight();
    if (y + fh > bottom) y = bottom - fh;                         // never into what is under it
    _bg = TFT_BLACK; TFT_fillRect(0, y - 1, _width, bottom - (y - 1), TFT_BLACK);
    int rw = 0;
    if (r[0]) {                                                   // the status word: small, at the right end
        TFT_setFont(DEF_SMALL_FONT, NULL);
        rw = TFT_getStringWidth((char *)r) + 8;
        _fg = l->cr; TFT_print((char *)r, _width - 4 - (rw - 8), y + (fh - TFT_getfontheight()) / 2);
    }
    for (int c = 0; c < 2; c++) {
        const char *txt = c ? l->b : l->a;
        const color_t col = c ? l->cb : l->ca;
        const bool badge = c ? l->badge_b : l->badge_a;
        const int x0 = c * (_width / 2), wmax = _width / 2 - (c ? rw : 0);
        TFT_setFont(DEF_SMALL_FONT, NULL);
        const int lw = TFT_getStringWidth("TR1") + 5, lh = TFT_getfontheight();
        int font = big;
        TFT_setFont(font, NULL);
        if (font == DEJAVU18_FONT && lw + TFT_getStringWidth((char *)txt) > wmax - 6) { font = UBUNTU16_FONT; TFT_setFont(font, NULL); }
        const int tw = TFT_getStringWidth((char *)txt), th = TFT_getfontheight();
        int x = x0 + (wmax - (lw + tw)) / 2; if (x < x0 + 2) x = x0 + 2;
        const int ty = y + (fh - th) / 2;
        if (badge) TFT_fillRect(x + lw - 4, ty - 1, tw + 8, th + 1, col);
        _bg = badge ? col : TFT_BLACK; _fg = badge ? TFT_BLACK : col;
        TFT_print((char *)txt, x + lw, ty);
        _bg = TFT_BLACK;
        TFT_setFont(DEF_SMALL_FONT, NULL);
        _fg = (color_t){110, 114, 130}; TFT_print(c ? "TR2" : "TR1", x, y + fh - lh - (fh > lh ? 2 : 0));
    }
    TFT_setFont(DEFAULT_FONT, NULL);
    _fg = fg0; _bg = bg0;
}

void btnline_over_strip(int strip_y, const btnline_t *l, bool force)
{
    static unsigned s_seen;
    if (kstrip_paint_seq != s_seen) { s_seen = kstrip_paint_seq; force = true; }
    btnline_draw(strip_y - 20 + BTNLINE_INTO, strip_y + BTNLINE_INTO, l, force);
}
