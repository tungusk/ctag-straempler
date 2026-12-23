#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "tft.h"

// knobstrip — the four panel knobs (K5..K8, left to right) as four cells along
// the bottom of a machine's Live page: what each knob is on right now, its
// value, and a bar. A machine fills four cells and calls kstrip_draw() from
// its page's timer events; only the cells that changed are repainted.
//
// The bar is the PARAMETER. While a knob has not picked its parameter up yet
// (the cvmtx CATCH rule: it must cross the value first) a white tick shows
// where the knob physically sits, so you can see which way to turn. A cell
// whose value just moved lights up for a moment.
#define KSTRIP_N 4
#define KSTRIP_H 40

// a cell's value text, cut to fit (and quiet under -Werror=format-truncation, which a bare snprintf into val is not)
#define KSTRIP_VAL(dst, ...) do { char t_[40]; snprintf(t_, sizeof(t_), __VA_ARGS__); snprintf(dst, sizeof(dst), "%.*s", (int)sizeof(dst) - 1, t_); } while (0)

typedef struct {
    char  label[8];      // "" = this knob does nothing here (cell drawn empty)
    char  val[10];
    float v01;           // the parameter, 0..1
    float knob01;        // the physical knob, 0..1
    bool  live;          // the knob has picked the parameter up
    bool  has_mod;       // something is moving the parameter away from v01 (a CV, a host's wander):
    float mod01;         // ...where it is right now, 0..1; drawn as a thin line under the bar, from v01 to here
    uint8_t focus;       // the encoder is on this cell: 1 = picked (name pale yellow), 2 = being edited (name green)
} kstrip_cell_t;

typedef struct {
    unsigned sig[KSTRIP_N];
    float    lastv[KSTRIP_N];
    int64_t  touch_us[KSTRIP_N];
    bool     lit[KSTRIP_N];
} kstrip_t;

void kstrip_reset(kstrip_t *st);     // on page entry: everything repaints, nothing lit
extern unsigned kstrip_paint_seq;      // goes up whenever any strip repaints a cell (btnline_over_strip follows it)
// returns true when any cell was repainted (a button line drawn a few rows into the strip's empty top must follow)
bool kstrip_draw(kstrip_t *st, int y, const kstrip_cell_t cells[KSTRIP_N], color_t accent);
