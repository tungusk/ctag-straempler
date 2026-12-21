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
