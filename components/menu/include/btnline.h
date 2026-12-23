#pragma once
#include <stdbool.h>
#include "tft.h"

// btnline — the TR1 / TR2 line of a machine's Live page: what a press of each button does RIGHT NOW, in the
// colour of what is going on, plus one small status word at the right end. Each hint is the word alone, big,
// centred in its half of the screen (no "TR1" / "TR2" label since 12-23, as on Tape). The word STOP is always blue.
// The machine says what the text is; the widget fits it and repaints only when something changed.
typedef struct {
    const char *a, *b, *r;      // TR1 hint, TR2 hint, the status word ("" or NULL = none)
    color_t ca, cb, cr;
    bool badge_a, badge_b;      // that hint is ON: black text on its own colour
} btnline_t;

extern const color_t BTNLINE_PLAIN, BTNLINE_PLAY, BTNLINE_REC, BTNLINE_WAIT, BTNLINE_STOP;

// y = top of the line, bottom = the first row that is not the line's (the knob strip's top, or the screen's
// end). The band from y-1 to bottom is the line's to clear. Given under 14 rows it is drawn in the small font.
void btnline_draw(int y, int bottom, const btnline_t *l, bool force);

// The line over a knob strip whose top is at strip_y (Arlo 12-21/22: hard against the strip, then "reduce line
// spacing even a little more"): its last BTNLINE_INTO rows are the strip's own empty top rows. A strip cell that
// repaints wipes those rows, so this redraws whenever the strip has painted since (kstrip_paint_seq): draw the
// strip first, then the line.
#define BTNLINE_INTO 3
void btnline_over_strip(int strip_y, const btnline_t *l, bool force);
