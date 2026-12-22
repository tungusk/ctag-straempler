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

typedef struct {
    char  label[8];      // "" = this knob does nothing here (cell drawn empty)
    char  val[10];
    float v01;           // the parameter, 0..1
    float knob01;        // the physical knob, 0..1
    bool  live;          // the knob has picked the parameter up
    bool  has_mod;       // something is moving the parameter away from v01 (a CV, a host's wander):
    float mod01;         // ...where it is right now, 0..1; drawn as a thin line under the bar, from v01 to here
} kstrip_cell_t;

// the optional second row: CV1..CV4, one line of small text and a thin level line. Asking for it
// (kstrip_two_rows) tightens the knob row so both fit in the same KSTRIP_H.
typedef struct {
    char  label[8];      // "" = nothing patched to do here (drawn as the bare jack name, dim)
    char  val[8];
    float v01;           // the voltage or what it sets, 0..1
} kstrip_cv_t;

typedef struct {
    bool     two;
    unsigned sig2[KSTRIP_N];
    float    lastv2[KSTRIP_N];
    int64_t  touch2_us[KSTRIP_N];
    unsigned sig[KSTRIP_N];
    float    lastv[KSTRIP_N];
    int64_t  touch_us[KSTRIP_N];
    bool     lit[KSTRIP_N];
} kstrip_t;

void kstrip_reset(kstrip_t *st);     // on page entry: everything repaints, nothing lit
void kstrip_two_rows(kstrip_t *st, bool on);    // after kstrip_reset
void kstrip_draw_cv(kstrip_t *st, int y, const kstrip_cv_t cells[KSTRIP_N], color_t accent);   // same y as kstrip_draw
void kstrip_draw(kstrip_t *st, int y, const kstrip_cell_t cells[KSTRIP_N], color_t accent);
