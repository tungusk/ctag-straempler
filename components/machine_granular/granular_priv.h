#pragma once
#include "cvmtx.h"
#include <stdint.h>
#include <stdbool.h>
#include "sample_ram.h"   // SAMPLE_ID_LEN

// M4 granular — a grain cloud over a MONO PSRAM sample. A fixed pool of grains,
// each a raised-cosine-windowed, linear-interpolated read from a position in
// the sample, panned per-grain for stereo. Engine (audio task) owns the grain
// pool; the UI task writes params/commands and reads for display.

#define GR_RATE       44100
#define GR_MAX_SECS   12
#define GR_MAX_FRAMES (GR_RATE * GR_MAX_SECS)   // mono samples cap
#define GR_GRAINS     16                        // grain pool size
#define GR_PEAKS      300

typedef struct {
    bool   active;
    uint32_t pi; float pf;   // read position = pi + pf (not a double: software on this CPU, x16 grains a sample)
    float  inc;        // pitch increment (samples per output sample)
    float  wphase;     // window phase 0..256 (indexes the Hann LUT)
    float  wstep;      // window advance per sample
    float  panL, panR;
} grain_t;

typedef struct {
    int16_t *buf;                 // MONO PSRAM, GR_MAX_FRAMES samples
    volatile uint32_t len;        // samples loaded
    volatile bool loading;
    char sample[SAMPLE_ID_LEN];

    // params (UI writes, engine reads)
    volatile int  position;       // 0..4095 cloud position (CV6)
    volatile int  pitch_cv;       // 0..4095 (CV7)
    volatile int  grain_ms;       // 10..500 grain length
    volatile int  density;        // grains/sec
    volatile int  spray;          // 0..100 position jitter %
    volatile int  spread;         // 0..100 pan spread %
    volatile int  level;          // 0..255 (CV1 jack)
    cvmtx_t mtx;                  // assignable CV matrix (destinations below)
    volatile bool freeze;         // hold the cloud position

    // engine state
    grain_t  grains[GR_GRAINS];
    float    spawn_phase;
    uint32_t rng;
    double   base_pos;            // current cloud read position (samples)
    volatile int active_count;    // grains currently sounding (display)

    // waveform display
    volatile int peak_n;
    uint8_t peaks[GR_PEAKS];
} gr_state_t;

extern gr_state_t gr;

// CV matrix destinations (2026-09-12). Position and pitch were nailed to CV6/CV7
// — the first prototype's only working knobs — and the level to the CV1 jack.
// GRAIN SIZE and DENSITY are new to the knobs: they were menu-only because there
// was nowhere to put them, and on a granular they are the two things you most
// want to move by hand. Take-over is new too, so a stored value survives until
// its control is actually moved.
enum { GRM_POS = 0, GRM_PITCH, GRM_GRAIN, GRM_DENSITY, GRM_LEVEL, GRM_N };
extern const char *const gr_mtx_labels[GRM_N];

int  granular_load(const char *name);
int  granular_list_samples(char out[][SAMPLE_ID_LEN], int max);
