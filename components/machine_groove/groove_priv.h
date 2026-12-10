#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "cvmtx.h"

enum { GV_F_DRUMS = 0, GV_F_ACID, GV_F_MIX };
enum { GVM_DRUMS = 0, GVM_ACID, GVM_MASTER, GVM_N };       // the mixer's three faders

typedef struct {
    volatile bool up;               // both engines started
    uint32_t seen_bt, seen_ac, seen_mix;   // focus counters, last seen (audio task)
    volatile uint32_t mix_seq;      // bumped when the Mix page is entered
    int focus;                      // GV_F_*: who has the four knobs
    uint8_t level[GVM_N];           // 100 = unity (square law, as X0X's mixer)
    cvmtx_t mtx;                    // K5..K7 on the three faders while the Mix page has the knobs
    int settle;                     // blocks before a knob may pick a fader up
    volatile float peak;            // mix peak after the master, before the limiter (1.0 = full scale); UI clears
    volatile int stack_free;        // audio task stack high-water mark, bytes (diagnostic)
    volatile uint32_t t_us[4];      // smoothed cost: mixer knobs / drums / 303 / out+rack (diagnostic)
    volatile uint32_t blocks;       // process() calls since start (diagnostic: 1378.1/s when on time)
    bool lite_auto;                 // Groove picks the 303's light mode itself (drive on / two lines)
    int sel;                        // Mix page: the fader the encoder turns
} groove_state_t;

extern groove_state_t gv;
