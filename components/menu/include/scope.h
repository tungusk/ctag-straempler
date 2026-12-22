#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "tft.h"

// scope — a small oscilloscope a machine can put in any rectangle of its page (Arlo 12-21: "something like a
// scope machine, maybe a routine that can be loaded in different machines"; first use: Tape, stopped, showing
// that the input is live).
//
// Two halves. THE TAP lives with the machine and is fed from its audio code, a sample at a time: it keeps the
// lowest and highest sample of every SCOPE_DEC frames in a short ring (a few compares a sample, no memory
// beyond this struct). THE VIEW belongs to the page: scope_draw(), called from its fast tick, sweeps left to
// right like a heart monitor, painting only the columns that arrived since the last call, in one transfer.
// The height scales itself in steps of two so a quiet input still shows.
#define SCOPE_N   128          // columns the tap remembers (a power of two)
#define SCOPE_DEC 220          // frames a column: 200 columns a second at 44.1 k
#define SCOPE_CW  2            // pixels a column

typedef struct {
    volatile uint32_t w;       // columns finished so far
    int8_t  mn[SCOPE_N], mx[SCOPE_N];
    int16_t a_mn, a_mx;
    uint16_t cnt;
} scope_tap_t;

static inline void scope_put(scope_tap_t *t, int16_t s)
{
    if (s < t->a_mn) t->a_mn = s;
    if (s > t->a_mx) t->a_mx = s;
    if (++t->cnt >= SCOPE_DEC) {
        const uint32_t i = t->w & (SCOPE_N - 1);
        t->mn[i] = (int8_t)(t->a_mn >> 8); t->mx[i] = (int8_t)(t->a_mx >> 8);
        t->a_mn = 32767; t->a_mx = -32768; t->cnt = 0;
        t->w = t->w + 1;
    }
}

typedef struct {
    uint32_t r;                // tap columns drawn so far
    int16_t  col;              // where the sweep is, in columns from the left
    uint8_t  gain;             // 1, 2, 4, 8, 16
    int8_t   pk;               // the largest excursion this sweep
    bool     fresh;            // nothing drawn yet: paint the whole rectangle first
} scope_view_t;

void scope_reset(scope_view_t *v);          // page entry, or the rectangle was painted over
// one tick's worth of the sweep. fg = the trace, dim = the centre line. Returns false if a buffer could not be had.
bool scope_draw(scope_view_t *v, const scope_tap_t *t, int x, int y, int w, int h, color_t fg, color_t dim);
