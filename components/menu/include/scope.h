#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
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
// THE STANDING TRACE (Arlo 12-22: "can we have one where the waveform stands"): the tap also takes
// snapshots that each START ON A RISING ZERO CROSSING, so a steady tone is drawn in the same place every time,
// like a triggered oscilloscope. It times the crossings and thins the samples so that about two cycles fill
// the snapshot; with nothing to trigger on it free-runs. scope_draw_stand() paints the latest one.
#define SCOPE_CAP   150        // points in a snapshot
#define SCOPE_TRIG  400        // the input must dip below minus this before a crossing counts
#define SCOPE_FREE  8820       // frames without a crossing before it runs free (0.2 s)

typedef struct {
    volatile uint32_t w;       // columns finished so far
    int8_t  mn[SCOPE_N], mx[SCOPE_N];
    int16_t a_mn, a_mx;
    uint16_t cnt;
    int16_t cap[2][SCOPE_CAP];          // [cap_cur] is the finished snapshot, the other one is being filled
    volatile uint8_t  cap_cur;
    volatile uint32_t cap_seq;          // snapshots finished so far
    uint16_t c_i;
    uint8_t  c_dec, c_dcnt;             // one sample kept of every c_dec
    bool     c_on, c_armed;
    uint32_t c_since;                   // frames since the last crossing
    int32_t  c_per;                     // the cycle, in frames, smoothed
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
    if (t->c_on && ++t->c_dcnt >= t->c_dec) {
        t->c_dcnt = 0;
        t->cap[t->cap_cur ^ 1][t->c_i] = s;
        if (++t->c_i >= SCOPE_CAP) { t->c_on = false; t->cap_cur ^= 1; t->cap_seq = t->cap_seq + 1; }
    }
    t->c_since++;
    if (s < -SCOPE_TRIG) t->c_armed = true;
    bool go = false;
    if (t->c_armed && s >= 0) {
        t->c_armed = false;
        t->c_per += ((int32_t)t->c_since - t->c_per) / 4;
        t->c_since = 0;
        go = true;
    } else if (t->c_since > SCOPE_FREE) {
        t->c_since = 0;
        go = true;
    }
    if (go && !t->c_on) {
        int d = (2 * t->c_per + SCOPE_CAP - 1) / SCOPE_CAP;
        t->c_dec = (uint8_t)(d < 1 ? 1 : d > 40 ? 40 : d);
        t->c_dcnt = t->c_dec;           // (the crossing sample itself is the first point)
        t->c_i = 0; t->c_on = true;
    }
}

typedef struct {
    uint32_t r;                // tap columns drawn so far
    int16_t  col;              // where the sweep is, in columns from the left
    uint8_t  gain;             // 1, 2, 4, 8, 16
    int8_t   pk;               // the largest excursion this sweep
    bool     fresh;            // nothing drawn yet: paint the whole rectangle first
    bool     fixed;            // set by the page and left alone by scope_reset: no fitting, full scale is the full height
    uint32_t seq;              // (standing) the snapshot on the screen
    uint8_t  sgain;            // (standing) 1..64
    uint8_t  ylo[SCOPE_CAP], yhi[SCOPE_CAP];   // (standing) what each column shows, to send only what changed
} scope_view_t;

// the trace's colour changed: the standing trace is repainted on its next draw, with nothing blanked in between
static inline void scope_recolor(scope_view_t *v) { memset(v->ylo, 255, sizeof(v->ylo)); memset(v->yhi, 255, sizeof(v->yhi)); v->seq--; }
void scope_reset(scope_view_t *v);          // page entry, or the rectangle was painted over
// one tick's worth of the sweep. fg = the trace, dim = the centre line. Returns false if a buffer could not be had.
bool scope_draw(scope_view_t *v, const scope_tap_t *t, int x, int y, int w, int h, color_t fg, color_t dim);
// the standing trace instead: paints the latest snapshot if there is a new one (h up to 255)
bool scope_draw_stand(scope_view_t *v, const scope_tap_t *t, int x, int y, int w, int h, color_t fg, color_t dim);
