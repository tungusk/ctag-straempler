#pragma once
#include <stdint.h>
#include <stdbool.h>

typedef struct {
    volatile bool up;               // both engines started
    uint32_t seen_bt, seen_ac;      // the engines' focus counters, last seen (audio task)
    bool focus_acid;                // the knobs are on the line (else the drums)
    uint8_t acid_level;             // the line's level in the mix, 100 = unity (square law)
} groove_state_t;

extern groove_state_t gv;
