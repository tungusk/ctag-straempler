#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "drum808.h"

// "Beats" — a synthesized drum machine: X0X's TR-808 engine (x0x/) under a
// 16-step sequencer that runs on the core clock. No samples, no SD.
// The engine (audio task) owns the kit's DSP state; the UI writes the pattern
// and queues pot changes (drum808_set must run between render blocks).

#define BT_STEPS 16

typedef struct {
    drum808_t *kit;                 // internal RAM (the audio task reads it per sample)
    uint16_t on[D8_NUM];            // step bits, bit 0 = step 1
    uint16_t acc[D8_NUM];           // accented steps (a subset of on)
    volatile bool run;              // sequencer running (TR1 toggles)
    volatile int  step;             // the step last played, for the screen (-1 = none yet)
    int64_t  last_idx;              // the 16th-note index last fired
    bool     have_idx;
    int      level;                 // output 0..127 (100 = the engine's own level)
    // UI -> audio: pots the UI changed (bit = pot index), applied a few per
    // block by the audio task (drum808_set must run between render blocks)
    volatile uint16_t pot_dirty[D8_NUM + 1];
    // UI state
    int cur_track, cur_step;        // grid cursor
    int edit_track;                 // Setup: the track whose pots the rows show
    float peak;                     // output peak before the clipper (diagnostic)
} beats_state_t;

extern beats_state_t bt;
extern const char *const bt_track_names[D8_NUM];
void bt_set(int track, int idx, int val);     // set a pot (UI side; the audio task applies it)
int  bt_get(int track, int idx);
