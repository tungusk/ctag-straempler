#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include "clock.h"
#include "svf.h"
#include "sampfile.h"
#include "cvmtx.h"
#include "sample_ram.h"   // SAMPLE_ID_LEN

// Dual-deck — a clock-locked track BLENDER, not a DJ rig (the design reframe:
// manual beatmatching is what eats controls; here both decks phase-lock to the
// SAME conditioned clock, so they are beatmatched by construction and the
// performer's verbs shrink to fit the panel):
//
//   TR1 = FOCUSED deck transport: tap = quantized start/restart (next BAR),
//        hold = quantized stop  (unified TR grammar, convergence era)
//   TR2 = FOCUSED deck LOOP: press = toggle (beat-true), hold = momentary
//   NOTE the trade: trigs address the focused deck (encoder picks), so a
//   sequencer can't independently gate both decks — grammar consistency won
//   knob6/CV6 = master DJ filter on the summed mix (the deck's LP/HP sweep) —
//               the sweep lives on CV6 in every machine; consistency wins
//   knob7/CV7 = equal-power crossfade A<->B (takeover fade auto-moves it on a
//               deck start; moving the knob past a deadband grabs it back)
//   encoder   = focus (turn) / track browser for the focused deck (press) /
//               Setup (long)
//
// Each deck is a dk-style streaming voice: PSRAM ring, ONE shared reader task
// owning all SD I/O, per-deck PLL against the shared clockin_t. A stopped deck
// PARKS AT ITS CUE (grid downbeat) with the ring pre-filled, so a quantized
// start is a flag flip — zero SD wait on the bar boundary.
// Tempo truth comes from the track's sidecar stamp (deck-analyzed or sampler3
// clock-stamped takes); there is NO analysis engine in this machine. An
// unstamped track shows "no grid" and free-runs at unity.

#define DD_RATE        44100
#define DD_RING_FRAMES (DD_RATE * 6)          // 6 s stereo PSRAM ring x2 (~2.1 MB)
#define DD_LOW_WATER   (DD_RATE / 3)
#define DD_NAME_LEN    SAMPLE_ID_LEN  // was 24; see SAMPLE_ID_LEN (sample_ram.h) — one definition for pool ids
#define DD_WF_W        120                    // waveform columns per deck
enum { DD_LAY_V = 0, DD_LAY_H = 1 };   // stacked single-decks / side-by-side panels
enum { DD_KNOB_CTX = 0, DD_KNOB_FIXED = 1 };   // contextual knobs / the explicit matrix

// CV matrix destinations (2026-09-12), replacing the bespoke CV Map. DoubleDecker
// is the one machine in this rework that CANNOT simply demultiplex: it has SIX
// performable jobs and the panel has FOUR knobs, so an arbiter has to stay. What
// changes is that the arbitration is now visible and assignable like every other
// machine's, instead of a private page with its own storage keys.
//
// CONTEXTUAL knob mode is the FIRST prototype's workaround — with only K6 and K7
// alive it forced every job onto those two, derived from focus and loop status.
// It is now expressed as cvmtx_override(), so the user's map survives underneath
// and switching back to fixed restores it. On the second prototype fixed mode is
// the better default and contextual is the legacy option.
enum { DDM_FILT = 0, DDM_XFADE, DDM_LWIN_A, DDM_LLEN_A, DDM_LWIN_B, DDM_LLEN_B, DDM_N };
extern const char *const dd_mtx_labels[DDM_N];
extern const char *const dd_mtx_labels1[4];
// dest index for deck i's window / length
// ONE-DECK mode ("Deck") uses the first four slots, and slot 1 is its SPEED knob
#define DDM_SPEED DDM_XFADE
#define DDM_N1    4
#define DDM_LWIN(i) (((i) & 1) ? DDM_LWIN_B : DDM_LWIN_A)
#define DDM_LLEN(i) (((i) & 1) ? DDM_LLEN_B : DDM_LLEN_A)

typedef struct {
    // streaming — PLAYBACK-ORDER frame space (the deck's 2026-07-13 loop
    // rework, transplanted). wpos/rpos are monotonic PLAYBACK counters, not
    // file frames: the READER owns the playback->file mapping, so a loop is a
    // MAPPING (not a cursor wrap) and its length is bounded by the TRACK, not
    // by the ring.
    //
    //   file_frame(p) = loop_active ? loop_start + ((p - map_p0) % loop_len_fr)
    //                               : map_f0 + (p - map_p0)
    //
    // Ring slot is p % DD_RING_FRAMES, so counters are NEVER rebased — every
    // transition rewrites the MAPPING instead.
    int16_t *ring;                 // PSRAM, DD_RING_FRAMES * 2
    volatile uint32_t wpos;
    volatile uint32_t rpos_i;
    uint32_t rpos_q;               // fraction of a frame, 32-bit fixed point
    volatile uint32_t file_frames;
    volatile bool playing;
    volatile bool loading;         // reader (re)filling after seek/track change
    volatile uint32_t seek_to;     // seek protocol: requesters set flags only,
    volatile bool seek_req;        // the READER applies them (deck lesson)
    volatile bool track_req;
    sampfile_t sf;                 // container descriptor (reader-owned)
    char pending[DD_NAME_LEN];
    char track[DD_NAME_LEN];       // loaded track id ("" = none)
    volatile uint32_t map_p0, map_f0;   // mapping origin (playback / file)
    volatile uint32_t ui_fpos;     // published FILE position of the play cursor
    volatile uint32_t ui_lstart, ui_llen;   // the window the UI should DRAW
                                            // (pending one if a move is scheduled)

    // grid + sync (sidecar stamp; no analysis in this machine)
    volatile float track_bpm;      // 0 = unstamped -> free-run "no grid"
    volatile uint32_t grid_offset;
    volatile uint32_t cue;         // the player's cue point, file frames on a beat (sidecar "cue"); 0 = the first downbeat
    float bpm_raw;                 // sidecar/analysis bpm before feel
    volatile float feel;           // per-TRACK x0.5 / x1 / x2 (sidecar "feel")

    // quantized transport: armed ops fire on the next bar boundary
    volatile bool arm_start;       // start/restart from the cue
    volatile bool arm_stop;        // stop + re-park at the cue

    // TRACK LOOP as a streamed window (deck parity): the reader wraps its own
    // reads at the last WHOLE BEAT instead of seeking to the cue at EOF. The
    // old EOF seek muted, re-buffered and RESET the PLL every pass — the deck's
    // "it re-detects tempo at the beginning of every cycle".
    volatile uint32_t tl_start;    // = grid_offset
    volatile uint32_t tl_len;      // whole beats of track (0 = disabled)

    // per-deck KO-II LOOP — STREAMED (deck rework, transplanted): TR2 press =
    // toggle on the FOCUSED deck (unified TR grammar). Engage anchors on the
    // grid beat AT OR BEFORE the cursor and only rewrites the MAPPING; the
    // READER wraps its own file reads at the window end and crossfades the
    // seam, so the window can be ANY length (1/4 .. 256 beats) — the ring
    // stopped being the ceiling. Release = rebase to linear, no duck.
    volatile bool loop_active;
    volatile uint32_t loop_start;  // window start (FILE frames)
    volatile uint32_t loop_len_fr; // window length (frames) — any length
    volatile int  loop_beats;      // display, in QUARTER-beats
    // a window move/resize is SCHEDULED at the reader's frontier: buffered audio
    // plays out, the reader starts the new window, the cursor commits on arrival.
    // Truncating the read-ahead instead starved the ring — and a starve freezes
    // the cursor while the clock runs on, which is a PHASE SLIP, not a dropout.
    volatile uint32_t rm_start, rm_len, rm_p0, rm_at;   // rm_at 0 = none
    uint32_t engage_ff;            // file frame the loop was engaged at
    volatile bool snap;            // step onto the beat when a seek's refill is done
    uint32_t loop_anchor;          // playback count at which the window START played at engage
    volatile uint32_t loop_adv;    // frames played since (the catch-up release)

    // PLL (deck math, per deck, against the shared clock)
    volatile float phase_offset;   // the LOCK POINT — moved by the both-trig
                                   // RESYNC gesture so a re-anchor STICKS
    volatile float sync_slew;      // frames left to shift via a capped rate bend
                                   // (no seek, no dropout); 0 = idle
    volatile bool resync_armed;    // gesture armed (UI)
    float phase_int;
    volatile float phase_err;      // UI display
    float rate_sm;
    volatile float rate;           // UI display
    float out_gain;                // declick ramp

    // waveform thumbnail (reader builds one column per idle pass)
    uint8_t wf[DD_WF_W];
    volatile int wf_state;         // 0 none, 1 building, 2 valid
    int wf_col;

    volatile uint32_t dbg_starve;
} dd_deck_t;

typedef struct {
    dd_deck_t d[2];
    volatile int focus;            // encoder lane focus (0 = A, 1 = B)
    volatile uint8_t tr_held;      // bit 0 / 1: TR1 / TR2 has been down ~0.15 s (the button line shows the hold's job)
    // ONE ENGINE, TWO MACHINES (merge 2026-12-19): "Deck" runs it with one
    // deck, "DoubleDecker" with two. One-deck mode has no fader, so that knob
    // is SPEED, and the encoder scrubs/nudges instead of picking a deck.
    // ONE MACHINE (12-24): the deck can GROW A SECOND. B's source is empty, a track or the line input; with
    // anything on B there are two decks and a fader. The UI task asks (dualdeck_set_b), the audio task makes
    // the change at the top of a block, after pulling the fader to A so B never arrives or leaves at level.
    volatile int ndecks;           // 1 or 2: written by the audio task only
    volatile int bsrc;             // DD_B_*: what is on B now
    volatile int b_req;            // a change waiting: DD_B_* + 1, 0 = none
    volatile int in_pk;            // line input on B: peak since the screen last looked (0..32767)
    volatile bool in_mute;         // line input on B: muted with TR1 while it is the selected deck
    float in_gain;                 // its gain, slewed (audio task)
    volatile bool xf_home;         // a new track went onto deck 2: the fader goes to deck 1 and waits there
    volatile bool sync;            // follow the clock (off = free speed, one deck)
    volatile bool tloop;           // the track wraps at its last whole beat
    volatile bool auto_an;         // analyse an unstamped track on load
    volatile bool loop_freeze;     // loop release: stay (true) / catch up (false)
    volatile int  pitch_cv;        // one-deck speed knob, 0..4095
    volatile float speed_mult;     // x0.5 / x1 / x2 while synced (UI)
    // for the screen (written by the audio task once a block)
    volatile int16_t ui_cv[8];     // the eight inputs, median-filtered
    volatile unsigned ui_live;     // bit0 filter, bit1 speed/fader, then window+length per deck (bits 2..5)
    volatile int8_t ui_len_idx[2]; // loop-length rung per deck
    volatile uint32_t rd_stack_min;// reader task: least free stack seen (bytes)
    volatile int  an_last;         // last analysis: 0 none, 1 done, 2 failed
    volatile float an_bpm;         // ... and what it found

    // shared conditioned clock (the whole point of this machine)
    // clock: the CORE clock (clock_core(), clock.h) — source / ppq are
    // module-wide settings; the Setup rows write through
    volatile uint32_t pulses;      // accepted pulses since lock (bar phase ref)

    // crossfade: knob6 manual + takeover automation. xf 0 = full A, 1 = full B.
    volatile int xf_cv;            // raw knob (UI display)
    float xf;                      // effective position (smoothed)
    float auto_target;             // takeover fade destination
    volatile bool auto_active;     // an auto-fade is in flight
    float auto_step;               // per-block xf increment while auto-fading
    int   xf_ref;                  // manual-grab latch: knob position at auto
                                   // start; move past DD_XF_GRAB counts = grab
    int   grab_run;                // consecutive moved blocks — a real hand
                                   // move persists, a WiFi ADC spike doesn't
    volatile bool manual;          // knob is live (grabbed / no auto pending)
    volatile int fade_beats;       // Setup: 0 = cut, else 1/4/8 beats

    volatile int loop_len_beats;   // Setup ladder, in QUARTER-beats (dd_loop_q);
                                   // per-deck length freezes at engage
    volatile int layout;           // DD_LAY_V (stacked decks) / DD_LAY_H (panels)

    // CV MATRIX (Arlo: "selectable cv for the functions assignable in each deck.
    // sub menu like the drums"). Every performable function names its own CV
    // channel, and the two loops get their OWN pair per deck — so with the loops
    // on free channels both decks can be worked at once, instead of the trigs'
    // focused-deck compromise. Defaults reproduce the old fixed wiring exactly:
    // filter on CV6, fader on CV7, and both loops BORROWING those same two.
    // The borrow is not special-cased any more: it simply IS what happens when a
    // loop shares a channel with the filter or the fader — the sharing knob goes
    // to the loop while it is engaged and comes back by pass-through pickup.
    // CONTEXTUAL KNOBS ("solo mode", Arlo). Two good knobs, four control sets to
    // reach (filter, fader, and a loop window+length PER DECK) — any FIXED map
    // starves something. So by default CV6/CV7 address the FOCUSED deck, and its
    // LOOP STATUS picks which pair:
    //
    //     focused deck not looping ->  CV6 = filter      CV7 = crossfader
    //     focused deck LOOPING     ->  CV6 = loop window CV7 = loop length
    //
    // Turning the encoder swings the pair to the other deck. The knob whose meaning
    // changes must never step the sound: a knob TAKING OVER a loop param is dead
    // until it MOVES (grab-then-track), and a knob RETURNING to filter/fader is live
    // instantly while the ENGINE catches up to it (never pass-through pickup — that
    // is what left Arlo with a dead crossfader).
    //
    // FADER LOCK is the escape hatch: with both decks looping, no focus position
    // exposes the crossfader. Locked, CV7 stays the fader in every context and the
    // loop LENGTH falls back to its matrix channel.
    volatile int knob_mode;        // DD_KNOB_CTX / DD_KNOB_FIXED
    volatile bool fader_lock;      // CV7 is ALWAYS the fader
    // assignable CV matrix (destinations above). TWO of them, because the jobs differ: with one deck slot 1
    // is the speed knob, with two it is the fader. mx points at the one in force; both are saved.
    cvmtx_t mtx1, mtx2;
    cvmtx_t *volatile mx;

    // per-deck DJ filter: CV6 sweeps the FOCUSED deck's filter; each deck filters
    // its own signal before the crossfade sum. [0]=deck A, [1]=deck B.
    volatile int filt_cv[2];
    float flt_f[2];
    volatile int flt_mode[2];      // 0 off, 1 LP, 2 HP (UI)
    svf_t flt_l[2], flt_r[2];

    // auto-BPM analysis (shared engine, util/bpm_analysis) so an UNSTAMPED track
    // can be looped. One run at a time (shared SD bus + the ~208 KB envelope);
    // kicked when a track loads STOPPED + unstamped, paused whenever EITHER deck
    // touches the SD bus. an_pending queues decks behind a running one.
    volatile int  an_deck;         // deck being analysed, -1 = none
    volatile int  an_pending;      // BITMASK of decks queued (bit 0 = A), 0 = none
    volatile int  an_progress;     // 0..100
    volatile bool an_running;
    char          an_track[DD_NAME_LEN];   // snapshot of the analysed track id
} dd_state_t;

extern dd_state_t dd;
// RAW pulses-per-beat: the mult/div setting. This is what the DETECTOR gets
// (clockin_set_ppb) — its sanity gates scale from it, and feeding the octave
// fold back in here creates a relock loop (fold -> gates move -> lock drops ->
// fold resets -> ...; bench-caught on the deck).
#define DD_PPB_RAW() (clock_core_ppb())
// EFFECTIVE: the setting x the detector's octave fold. TEMPO MATH uses this —
// mixing the two puts the rate target (and so the beat) in the wrong place.
#define DD_PPB_EFF() (clockin_ppb_eff(clock_core()))
// loop-length ladder in QUARTER-beats (the deck's, verbatim): 1/4 .. 256 beats
enum { DD_B_NONE = 0, DD_B_LINE = 1, DD_B_TRACK = 2 };
bool dualdeck_set_b(int src);                    // UI task; false = no memory for B's buffer
#define DD_LOOP_STEPS 11
extern const int dd_loop_q[DD_LOOP_STEPS];
void dd_fmt_beats(int q, char *out, int n);   // 1 -> "1/4", 2 -> "1/2", 4 -> "1"

// UI-side (SD-touching; UI/background tasks only)
int  dualdeck_load_track(int deck, const char *name);
bool dualdeck_cue_toggle(int deck);   // set the cue at the playhead, or clear it when already there; true = set
// audio-task-safe transport arms (engine fires them on the bar)
void dualdeck_arm_start(int deck);
void dualdeck_arm_stop(int deck);
void dualdeck_loop_toggle(int deck);   // TR2 grammar; safe from UI too
void dualdeck_resync(int deck);
void dualdeck_seek_beats(int deck, int beats);   // scrub on the grid
void dualdeck_set_feel(int deck, float f);       // x0.5/1/2 + sidecar (UI task)
void dualdeck_stamp_save(int deck);              // hand-set BPM / grid -> sidecar (UI task)
void dualdeck_analyze(int deck);                 // manual re-analysis, stopped deck only
#define DD_NUDGE_STEP 0.01f   // phase nudge per detent (~1.25 ms at 4 PPQN, 120 bpm)        // BOTH-TRIG gesture: the beat lands NOW
