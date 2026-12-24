#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "svf.h"
#include "cvmtx.h"
#include "fxrack.h"     // brings reverb/fxdelay/overdrive/flanger/tremolo/fxfilter
#include "sample_ram.h"   // SAMPLE_ID_LEN

// Drum sampler — four one-shot pads, each a mono PSRAM buffer, triggered from the
// CV inputs. (A pad can carry a second, choking layer, which is what the old
// 8-pad mode was really for — see dr_pad_t.layered.) Two trigger modes:
//   Direct    — CV1..CVn each fire their own pad via a Schmitt edge detector
//               (fire >= 75 % after having re-armed below 40 %; a channel that
//               never drops below the arm level — e.g. a jack pinned high —
//               simply never fires).
//   CV-select — the two clean gates TRIG1/TRIG2 are the triggers; each fires
//               the pad its selector CV points at (CV quantized to 0..n-1),
//               so a CV + gate addresses/sequences the pads.
// Engine (audio task) owns pos/playing/armed; the UI writes params.

#define DR_RATE       44100
#define DR_MAX_FRAMES (DR_RATE * 2)   // 2 s mono per pad (~176 KB PSRAM each)
#define DR_PADS       4      // four pads, full stop: a layered pad already
                                    // carries two sounds, which is what 8 was for
#define DR_WF_W       48              // waveform thumbnail columns (pad cell)
// Schmitt thresholds are RELATIVE to a per-source floor tracker: the CV
// channels idle at wildly different levels (1V/oct ~21 %, bipolar ~50 %, a
// broken jack pinned high), so absolute thresholds leave some inputs unable
// to re-arm. The tracker follows dips instantly and drifts up slowly.
// Sensitivity is a setting because some knob channels (5/8 on this unit)
// attenuate patched CV to ~half, shrinking the usable swing.
// 0=Low, 1=Med, 2=High → fire deltas {1500, 1100, 700}, arm {600, 450, 300}

// A pad holds TWO layers that share ONE voice: triggering either interrupts the
// other. That is the open/closed hi-hat, and it is the intended replacement for
// 8-pad mode — 4 cells carrying 8 sounds and 8 triggers. Optional (dr.layers_on);
// with it off the machine behaves exactly as it did before layers existed.
//
// Per-layer: the buffer, its trigger CV, and its OWN Schmitt state — the two
// layers watch different CV channels with different idle floors, so a shared
// detector would cross-arm. Everything performable (level/pan/decay/cw/retrig) is
// per PAD, not per layer: knob6/knob7 perform the pad, and a knob that meant a
// different thing depending on which layer last fired would be unplayable. A pad
// is a channel strip with two sounds in it.
#define DR_LAYERS    2
#define DR_SRC_NONE  (-1)
#define DR_SRC_TR1   8         // a layer's trigger may be a TR button/jack too (12-23): 8 = TR1, 9 = TR2, the input map's numbers
#define DR_SRC_TR2   9

// the retrigger fade. Same-layer keeps the original ~0.7 ms (a hit restarting
// itself); a CROSS-layer choke is slower — 0.7 ms reads as a gate click, ~3 ms
// reads as one sound cutting another off.
#define DR_RETRIG_STEP 8
#define DR_CHOKE_STEP  2

typedef struct {
    int16_t *buf;                 // PSRAM mono, DR_MAX_FRAMES; NULL = not allocated
    volatile uint32_t len;        // frames loaded (0 = empty; zeroed during load)
    volatile int trig_src;        // Direct mode: CV that fires THIS layer;
                                  // DR_SRC_NONE = nothing does
    bool armed;                   // Schmitt state, engine only — PER LAYER
    int  base;                    // tracked floor of this layer's CV source
    bool dip_seen;                // a lower reading seen ONCE. The floor used to follow
                                  // any dip instantly, so a lone ADC outlier collapsed it
                                  // and the next block FIRED THE PAD. A dip must persist
                                  // two blocks to be believed (drum.c).
    char sample[SAMPLE_ID_LEN];              // loaded library sample id ("" = empty)
    // waveform thumbnail for the pad cell, built from the RAM buffer at load
    // (no SD pass needed — the whole sample is already in PSRAM). Peak per
    // column, 0..255, same scale the sampler uses.
    uint8_t wf[DR_WF_W];
    bool    wf_valid;
} dr_layer_t;

typedef struct {
    dr_layer_t ly[DR_LAYERS];
    volatile bool layered;        // THIS pad has a B layer that chokes its A. Per
                                  // pad, not global (Arlo): a kit is usually one
                                  // hi-hat pair and three plain one-shots.
    // ---- ONE voice, shared by both layers: this is what makes the choke ----
    volatile uint32_t pos;        // play cursor (frames)
    volatile bool playing;
    volatile uint8_t cur;         // the layer the voice is currently READING
    volatile bool enabled;
    // level is UNITY at 255 and goes up to DR_LEVEL_MAX: past unity the pad is
    // driven into the soft clipper (knob6 at 12 o'clock = 100 %, clockwise from
    // there = overdrive). Old presets stored 0..255, which still means 0..100 %.
    volatile uint16_t level;
    volatile uint8_t pan;         // 0..255, 128 = centre (linear pan)
    volatile uint8_t rv_send;     // 0..255 REVERB SEND (0 = dry, the default:
                                  // a kick belongs out of the tank)
    volatile uint16_t decay_ms;   // linear decay envelope; 0 = play full sample
    // knob7 is neutral at noon: counter-clockwise chokes the decay, clockwise
    // drives ONE of these two, per pad (DR_CW_ATTACK / DR_CW_START)
    volatile uint8_t cw_mode;
    volatile uint16_t attack_ms;  // fade-in over the hit; 0 = the plain declick
    volatile uint8_t start_off;   // head skipped, /255 of the sample; 0 = the top
    volatile uint16_t loop_ms;    // stutter loop length; 0 = play straight through
    volatile uint8_t loop_reps;   // cap the stutter at N repeats; 0 = run out the
                                  // sample's length, DR_REPS_INF = never stop.
                                  // THIS is the retrig control: "4 reps of a 60 ms
                                  // loop" is a fill, INF is a held drone
    // PITCH (2026-07-20): per-pad chromatic repitch, -12..+12 semitones. The
    // read cursor is fractional (pos + pos_fr, Q12 step from a semitone LUT,
    // linear interp) so the buffer plays at 2^(semi/12) rate. Envelopes,
    // decay, and the stutter loop all live in SAMPLE frames, so pitching
    // down stretches everything tape-style — that is the intended feel.
    // Per PAD (both layers), like every other performable value.
    volatile int8_t pitch_semi;   // -12..+12, 0 = native (the BASE)
    // PITCH CV (Arlo 2026-07-20): an assignable per-pad CV source ADDS to the
    // base, quantized to semitones. Two modes:
    //   +/-    bipolar around mid-scale (2048 = native, rails = +/-12) — for
    //          a +/-5V mod source (ch3; ch4's jack is dead). The 1V/oct
    //          jacks idle ~21% up and read as a standing offset here.
    //   V/oct  semitones above the channel's TRACKED idle floor (~49 ADC
    //          counts/semi, this unit's measured scale), 0..+12 — root at
    //          0V, play the pad up the keyboard. Unpatched = native.
    volatile int8_t pitch_src;    // -1 none / 0..7 = CV1..8
    volatile int8_t pitch_mode;   // DR_PCV_BI / DR_PCV_VOCT
    volatile int8_t pitch_cv;     // engine-computed semitone offset this block
    int pitch_floor;              // engine: tracked idle floor for V/oct mode
    uint32_t pos_fr;              // engine only: Q12 fraction under pos
    volatile uint8_t vel;         // velocity of the current hit, 0..255
    volatile bool hit;            // set on trigger, cleared by the UI (pad flash)
    volatile uint8_t hit_layer;   // which layer fired it (the dot's shape)
    // declick (engine only): samples rarely start/end at zero crossings, so a
    // short attack ramp + tail ramp frame the one-shot, and a retrigger fades
    // the playing voice out before restarting instead of jumping. With layers,
    // "retrig" means: fade whatever is sounding, THEN start next_layer — which
    // may be the other buffer entirely.
    bool retrig;                  // fade-out-then-(re)start in progress
    int  fade;                    // fade level, 256..0
    int  fade_step;               // DR_RETRIG_STEP or DR_CHOKE_STEP
    uint8_t vel_next;             // velocity for the queued (re)start
    uint8_t next_layer;           // layer for the queued (re)start
    // per-pad FX ROUTING (Arlo 2026-07-20): the pad mixes into the FX bus
    // (through the rack's FX1/FX2 generic slots) or the dry bus. ONE shared
    // chain — per-pad full inserts would multiply the PSRAM slabs. Defaults
    // ON so a legacy preset whose master delay migrates into FX1 still hears
    // it on every pad; with both slots Off the bus is skipped entirely.
    volatile bool fx_on;
} dr_pad_t;

// CV matrix destinations (2026-09-12). Drums was the plainest two-knob multiplexer
// left: CV6 and CV7 were hard-wired, and the SAME pair meant either the selected
// pad's level+decay or the master filter's cutoff+resonance, arbitrated by whether
// the encoder happened to be sitting on the filter box. That was the first
// prototype, where K6 and K7 were the only working knobs. The second has four, so
// the filter takes K5/K8 and the arbitration is gone — pads and filter are live at
// the same time.
//
// Level and decay KEEP K6/K7: they are what this machine is played with, and both
// are neutral at noon (unity level, untouched sample) the way Arlo wants the
// middle pair.
//   CV5 filter   CV6 pad level   CV7 pad decay   CV8 resonance
enum { DRM_LEVEL = 0, DRM_DECAY, DRM_FILT, DRM_RESO, DRM_N };
extern const char *const dr_mtx_labels[DRM_N];

#define DR_MOD_MOVE     100       // ~2.5 % of range: past CV noise, under a nudge.
                                  // Still the PAD step size — see drum.c for why
                                  // the pads stay stepped while the filter tracks.

#define DR_LEVEL_UNITY  255       // knob6 at 12 o'clock: the sample, unchanged
#define DR_LEVEL_MAX    1023      // fully clockwise: 4x into the soft clipper

// what knob7 CLOCKWISE of noon drives, chosen per pad on the Pads page
#define DR_CW_LOOP      0         // stutter: loop the head, shorter the further CW
#define DR_CW_ATTACK    1         // fade the hit in, up to DR_ATTACK_MAX
#define DR_CW_START     2         // skip into the sample, up to DR_START_MAX/255
#define DR_CW_NONE      3         // clockwise does NOTHING: knob7 is a decay-only
                                  // control, and half its travel is a safe zone
#define DR_PCV_BI       0         // pitch CV mode: bipolar +/- around mid-scale
#define DR_PCV_VOCT     1         // pitch CV mode: 1V/oct above the tracked floor
#define DR_PCV_CTS_SEMI 49        // this unit's measured 1V/oct scale (ADC counts)

#define DR_CW_PITCH     4         // tune DOWN: noon = native, full CW = -12 semi
                                  // (the classic drum move; UP is on the Pads row).
                                  // APPENDED so old presets' cw values keep meaning
#define DR_CW_MODES     5
#define DR_ATTACK_MAX   400       // ms at full clockwise
#define DR_START_MAX    192       // /255 of the sample: 75 % in, still leaves a tail
// the loop: just past noon it's a long roll, hard right it's a buzz. The pad
// still plays for as long as the sample WOULD have — the loop repeats inside
// that window rather than droning on, so a one-shot stays a one-shot.
#define DR_LOOP_MAX_MS  400
#define DR_LOOP_MIN_MS  8
#define DR_REPS_INF     255       // loop until the pad is retriggered — a drone

// MASTER FILTER — a fifth thing the encoder can select in Live (a box in the
// menu bar, not a grid cell). knob6 = the deck's DJ sweep (centre bypass, left
// = LP down, right = HP up), knob7 = resonance, which the deck doesn't have.
// Runs on the mixed output of every pad.
#define DR_FLT_FMAX   1.0f        // Chamberlin stability ceiling. LOWER than the
                                  // deck's 1.2: the deck can push that hard only
                                  // because its damping is nailed at 0.9 — with a
                                  // resonance knob, 1.2 self-oscillates.
#define DR_Q_CLEAN    2.0f        // damping: HIGHER is cleaner (q is 1/resonance)
#define DR_Q_SQUELCH  0.10f

typedef struct {
    dr_pad_t pad[DR_PADS];
    volatile int sel_pad;         // pad the encoder/CV6/CV7 are aimed at
    char kit[12];                 // the KIT this state was saved as or loaded from ("" = unsaved); shown as the page's title
    volatile bool sel_filter;     // ...unless the encoder is on the FILTER box.
                                  // A separate flag, NOT a sel_pad sentinel:
                                  // dr.pad[dr.sel_pad] is indexed all over, and
                                  // sel_pad == n_pads would index pad[8].
    volatile bool cv_select;      // false = Direct, true = TRIG1/2 + selector CV
    volatile bool velocity;       // Direct mode: scale hit by CV level at fire time
    volatile bool cv_mod;         // CV6/CV7 perform the selected pad
    volatile int sens;            // trigger sensitivity 0..2 (see thresholds above)
    volatile int sel_src[2];      // selector CV channel per trig (CV-select mode)
    uint8_t prev_trig;            // gate edge state (seed 0x03 = idle high)

    // --- master filter ---
    volatile bool flt_box;        // Setup: does the box exist at all
    volatile bool flt_on;         // encoder click on the box
    volatile int  flt_cv;         // last ACCEPTED sweep knob (knob6), UI reads
    volatile int  flt_res_cv;     // last ACCEPTED resonance knob (knob7), UI reads
    volatile int  flt_mode;       // 0 bypass / 1 LP / 2 HP  (engine writes, UI reads)
                                  // (knob pickup is the matrix's now: the sweep is
                                  // dead until the knob MOVES, then tracks
                                  // CONTINUOUSLY — a DJ sweep has to be smooth,
                                  // unlike the pads' stepped take-over below)
    float flt_f, flt_q;           // slewed coefficient + damping (engine only)
    svf_t flt_l, flt_r;           // engine only
    svf_t snd_l, snd_r;           // the same filter on the reverb SEND bus (POST tap)

    // master REVERB (shared util/reverb.h): sits AFTER the filter on the
    // summed mix. Slab is LAZY (an OFF reverb costs no PSRAM). It is the
    // rack's FX3 slot for menu/persistence, but its PROCESS path stays the
    // SEND bus below — the rack's insert reverb stage is skipped
    // (fxrack_process_gen_i32).
    reverb_t rv;
    // the reverb is a SEND bus, not an insert (Arlo, ear test: "we don't want
    // to send a big kick drum through the reverb"). Each pad decides how much
    // of itself goes in (rv_send 0..255); the master Rev Return row is the
    // return level. Dry always passes at full level.
    volatile bool rv_post;        // Send Tap: false = PRE-filter (the tail
                                  // blooms through a closed filter — the DJ
                                  // sweep), true = POST-filter (the tank sits
                                  // in the filter's shadow, channel-strip
                                  // style). Flip while playing; the tank state
                                  // is continuous either way.
    // --- shared FX rack (FX1/FX2 generic slots; dr_rk is the pointer-view) ---
    // Runs on the FX BUS: only pads with fx_on mix through it (one shared
    // chain, not per-pad inserts — slab economics). Lazy slabs as everywhere.
    fxdelay_t   dly;
    overdrive_t od;
    flanger_t   flg;
    tremolo_t   trem;
    fxfilter_t  filt, band;
    int8_t      fx_slot[FX_NSLOT_GEN];

    cvmtx_t mtx;                  // assignable CV matrix (destinations above)
    // where the pad knobs last APPLIED a value. The matrix owns take-over now;
    // this is only the DR_MOD_MOVE step deadband sitting on top of it.
    int  knob_last[2];        // -1 = nothing applied since the last re-arm
} dr_state_t;

extern dr_state_t dr;
extern fxrack_t dr_rk;            // pointer-view over dr's FX instances (drum.c)

// UI-side helpers (drum.c); do SD I/O — call from the UI task only
int  drum_load_layer(int pad, int ly, const char *name);
void drum_clear_layer(int pad, int ly);
// KIT FILES (12-23): the whole machine state (pads and their samples, routing, FX) as usr/kits/KIT_NNN.jsn
int  drum_kit_save(char *id_out, size_t n);
int  drum_kit_load(const char *id);
int  drum_kit_list(char ids[][12], int max);
int  drum_load_pad(int pad, const char *name);   // = layer A
void drum_clear_pad(int pad);
