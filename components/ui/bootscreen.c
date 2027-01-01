// The boot page (since 12-23 always, the card's bootlogo.bmp no longer replaces it): the name in the big
// font, then boot-log lines in the fixed 8x12 font, left-aligned like a BIOS,
// and a quip at the bottom. The display fonts stop at ASCII, so the umlaut is
// two squares drawn over the A.
#include <string.h>
#include <stdio.h>
#include "tft.h"
#include "tftspi.h"
#include "bootscreen.h"

#define MARGIN 6
#define ROW    12                                   // SMALL_FONT is 8x12, fixed

// every line is centred (Arlo 12-20); `pad` leaves room after it (the cursor). Returns where the text ended.
static int cj(const char *t, int y, int pad)
{
    const int w = TFT_getStringWidth((char *)t);
    int x = (_width - w - pad) / 2;
    if (x < 0) x = 0;
    TFT_print((char *)t, x, y);
    return x + w;
}

// THE NAME, scaled up: the display library has no text scaling, so the 24-point font's glyphs are read here
// and drawn `k` times their size as runs of filled rectangles. (Font layout: tft.c getCharPtr.)
extern uint8_t tft_Dejavu24[];
typedef struct { int yoff, w, h, xoff, adv; const uint8_t *bits; } hglyph_t;
static bool hero_glyph(char ch, hglyph_t *g)
{
    const uint8_t *f = tft_Dejavu24; int p = 4;
    for (;;) {
        const uint8_t code = f[p];
        if (code == 0xFF) return false;
        const int yoff = f[p + 1], w = f[p + 2], h = f[p + 3], xo = f[p + 4], xd = f[p + 5];
        p += 6;
        if (code == (uint8_t)ch) {
            g->yoff = yoff; g->w = w; g->h = h; g->xoff = xo < 0x80 ? xo : -(0xFF - xo);
            g->adv = (w > xd ? w : xd) + 1; g->bits = f + p;
            return true;
        }
        if (w) p += ((w * h - 1) / 8) + 1;
    }
}
// BOLD (Arlo 12-22): every font pixel is drawn HERO_B pixels larger to the right and down, which thickens the
// strokes, and the letters stand HERO_TR further apart so they do not close up.
#define HERO_B  2
#define HERO_TR 1
static int hero_width(const char *t, int k)
{
    int w = 0; hglyph_t g;
    for (; *t; t++) if (hero_glyph(*t, &g)) w += g.adv * k + HERO_TR;
    return w - k - HERO_TR + HERO_B;
}
// draws t with its left edge at x; *ax = the centre of the letter at index `mark` (the A, for its dots)
static void hero_draw(const char *t, int x, int y, int k, int mark, int *ax)
{
    hglyph_t g;
    for (int i = 0; t[i]; i++) {
        if (!hero_glyph(t[i], &g)) continue;
        if (i == mark && ax) *ax = x + (g.xoff + g.w / 2) * k + k / 2 + HERO_B / 2;
        for (int r = 0; r < g.h; r++) {
            int run = -1;
            for (int c = 0; c <= g.w; c++) {
                const int bit = r * g.w + c;
                const bool on = c < g.w && (g.bits[bit >> 3] & (0x80 >> (bit & 7)));
                if (on && run < 0) run = c;
                if (!on && run >= 0) {
                    TFT_fillRect(x + (g.xoff + run) * k, y + (g.yoff + r) * k, (c - run) * k + HERO_B, k + HERO_B, _fg);
                    run = -1;
                }
            }
        }
        x += g.adv * k + HERO_TR;
    }
}

static int s_next_y = -1;      // where the next log line goes (bootscreen_more)
void ui_wave_draw(int x0, int y0);

// every line of text under the name is this blue (12-31; the tag was white and the log grey before). Pure
// 0,255,0 reads as yellow on this panel, which is why it is not the UI's green.
#define BOOT_TEXT ((color_t){35, 120, 255})

void bootscreen_draw(const char *version, const char *const *lines, int n){
    TFT_fillScreen(TFT_BLACK);
    ui_wave_draw((_width - 88) / 2, (_height - 33) / 2);       // first, so it is back at once (see wy below)
    _bg = TFT_BLACK;
    font_transparent = 0;

    // the name, twice the font's size if that fits the screen, centred, with its two dots over the A
    _fg = (color_t){16, 150, 72};                   // a deeper green than the UI's (cyan until 12-23, red for an hour; Arlo)
    const char *name = "STRAMPLER";
    int k = 2;
    if (hero_width(name, k) > _width - 8) k = 1;        // (bold, it is 312 of the 320: 4 a side)
    const int fh = 24 * k;
    // THE WAVE DOES NOT MOVE (Arlo 12-23): it is where the restart mark has it, the middle of the screen, and the
    // page is laid out around it, the name over it and the log under it. Every line has its own row from the
    // start, so the card's lines arriving later move nothing either.
    const int wy = (_height - 33) / 2;
    int y = wy - fh - 12, cx = _width / 2;
    hero_draw(name, (_width - hero_width(name, k)) / 2, y, k, 3, &cx);
    {   hglyph_t g; int top = y;
        if (hero_glyph('A', &g)) top = y + g.yoff * k;          // the top of the capitals
        const int d = fh / 7 + HERO_B;
        TFT_fillRect(cx - d - d / 2 - 1, top - d - 3, d, d, _fg);
        TFT_fillRect(cx + d / 2 + 1,     top - d - 3, d, d, _fg);
    }

    // the wave from the front panel, under the name, exactly where ui_wait_mark draws it
    y = wy + 33 + 8;

    // the log: version tag (the first word of version.txt), then the caller's lines
    TFT_setFont(SMALL_FONT, NULL);
    char tag[48];
    snprintf(tag, sizeof tag, "%s", version ? version : "");
    char *sp = strchr(tag, ' ');
    if (sp) *sp = 0;
    _fg = BOOT_TEXT;
    cj(tag, y, 0); y += ROW;
    for (int i = 0; i < n && y < _height - 3 * ROW; i++, y += ROW)
        cj(lines[i], y, 0);
    s_next_y = y;

    // the quip, with the cursor a verbose boot leaves blinking
    _fg = BOOT_TEXT;
    y = _height - 2 * ROW - MARGIN;
    cj("wrover, wanderer, nomad, vagabond,", y, 0); y += ROW;
    {   const int xe = cj("call me what you will", y, 10);
        TFT_fillRect(xe + 3, y + 2, 7, ROW - 3, _fg); }
}

// more log lines under the ones already there (the card's, once it is mounted)
void bootscreen_more(const char *const *lines, int n)
{
    if (s_next_y < 0) return;
    int y = s_next_y;
    _bg = TFT_BLACK; font_transparent = 0;
    TFT_setFont(SMALL_FONT, NULL);
    _fg = BOOT_TEXT;
    for (int i = 0; i < n && y < _height - 3 * ROW; i++, y += ROW)
        cj(lines[i], y, 0);
    s_next_y = y;
    TFT_setFont(DEFAULT_FONT, NULL);
}
