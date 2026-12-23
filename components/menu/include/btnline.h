#pragma once
#include <stdbool.h>
#include "tft.h"

// btnline — the TR1 / TR2 line of a machine's Live page: what a press of each button does RIGHT NOW, in the
// colour of what is going on, plus one small status word at the right end. A small "TR1" / "TR2" label with the
// hint big beside it, the pair centred in its half of the screen (Tape's cells; Groove 12-20, the decks 12-21).
// The machine says what the text is; the widget fits it and repaints only when something changed.
typedef struct {
    const char *a, *b, *r;      // TR1 hint, TR2 hint, the status word ("" or NULL = none)
    color_t ca, cb, cr;
    bool badge_a, badge_b;      // that hint is ON: black text on its own colour
} btnline_t;

extern const color_t BTNLINE_PLAIN, BTNLINE_PLAY, BTNLINE_REC, BTNLINE_WAIT;

// y = top of the line, bottom = the first row that is not the line's (the knob strip's top, or the screen's
// end). The band from y-1 to bottom is the line's to clear. Given under 14 rows it is drawn in the small font.
void btnline_draw(int y, int bottom, const btnline_t *l, bool force);

// Where the line sits over a knob strip whose top is at strip_y (Arlo 12-21/22: hard against the strip, then
// "reduce line spacing even a little more"): its last BTNLINE_INTO rows are the strip's own empty top rows.
// A strip cell that repaints wipes those rows, so pass kstrip_draw()'s result on as force.
#define BTNLINE_INTO 3
static inline void btnline_over_strip(int strip_y, const btnline_t *l, bool force) { btnline_draw(strip_y - 20 + BTNLINE_INTO, strip_y + BTNLINE_INTO, l, force); }
#define BTNLINE_TOP(strip_y) ((strip_y) - 20 + BTNLINE_INTO - 1)      // the first row the line clears
