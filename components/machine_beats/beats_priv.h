#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "machine.h"
#include "drum808.h"
#include "drum909.h"
#include "cvmtx.h"
#include "reverb.h"
#include "fxdelay.h"
#include "overdrive.h"
#include "flanger.h"
#include "tremolo.h"
#include "fxrack.h"

// "Beats" — a synthesized drum machine: X0X's TR-808 and TR-909 engines (x0x/)
// under a 16-step sequencer that runs on the core clock. No SD. Each kit keeps
// its own pattern and its own pots; one kit sounds at a time.
// The engine (audio task) owns the kits' DSP state; the UI writes the pattern
// and flags pot changes (the engines' set calls must run between render blocks).

#define BT_STEPS  16
#define BT_KITS   2
#define BT_TRACKS 11                // both kits: 11 tracks; index 11 = the kit's own pots
#define BT_POTS   12
enum { BT_808 = 0, BT_909 };

#define BT_MODS 6
typedef struct {
    drum808_t *k808;                // internal RAM (the audio task reads them per sample)
    drum909_t *k909;
    volatile int kit;               // the kit that sounds and that the screens show
    uint16_t on[BT_KITS][BT_TRACKS];  // step bits, bit 0 = step 1
    uint16_t acc[BT_KITS][BT_TRACKS]; // accented steps (a subset of on)
    uint8_t level[BT_KITS];         // output level per kit, 100 = unity (square law, as X0X's mixer)
    uint8_t swing;                  // 0..100: 0 = straight, 100 = the off 16ths half a step late (X0X's scale)
    volatile bool run;              // sequencer running (TR1 toggles)
    volatile int  step;             // the step last played, for the screen (-1 = none yet)
    int64_t  last_idx;              // the 16th-note index last fired
    bool     have_idx;
    // UI -> audio: pots the UI changed (bit = pot index), applied a few per block
    volatile uint16_t pot_dirty[BT_KITS][BT_TRACKS + 1];
    // K5..K8 = the first four pots of the track the cursor is on, through the
    // shared matrix (CATCH takeover: a knob picks a pot up when it crosses it)
    cvmtx_t mtx;
    int knob_settle;                // blocks left before a knob may pick anything up
    int knob_key;                   // kit/track the knobs were last armed for (audio task)
    // the shared FX rack on the kit's output (FX1, FX2, FX3 = reverb)
    reverb_t rv; fxdelay_t dly; overdrive_t od; flanger_t flg; tremolo_t trem;
    fxfilter_t filt, band;
    int8_t fx_slot[FX_NSLOT_GEN];
    // UI state
    int cur_track, cur_step;        // grid cursor; cur_step -1 = on the track's name (turn = change track)
    int edit_track;                 // Setup: the track whose pots the rows show
    float peak;                     // output peak before the clipper (diagnostic)
    // --- for a host machine (Groove) ---
    bool silent;                    // part switched off: no hits, and no render once the tails are out
    int tail;                       // blocks rendered since `silent` (audio task)
    struct { int8_t trk, pot; float off; } mod[BT_MODS];   // CV offsets onto pots: trk < 0 = unused, off -1..+1
    int8_t swing_off;               // added to swing (CV), result clamped 0..100
    volatile uint8_t kick_seq;      // bumped when the BD fires; kick_vel = its velocity (a host's pump key)
    float kick_vel;
    void (*host_pat_adj)(int dir);  // a host with patterns: the header tag is a cursor stop, turn = this
    void (*host_beat_adj)(int dir); // a host with a beat bank: a second header tag, turn = this
    char host_beat[14];             // its text ("House", "Random")
    // LOAD SHEDDING (a host that knows the block budget sets it): rows are thinned
    // by tier when the drums would run the audio loop late. 0 none, 1 cymbals and
    // percussion, 2 + toms, 3 + open hat and rim shot. BD SD CP CH always play.
    uint8_t host_fill, host_fill_var;   // a host asks for a fill in this bar: 1 = the last beat, 2 = the last half; which of the fills
    void (*host_step)(int step, long idx);   // a host hears every step as it fires (step -1 = this one is cut)
    uint8_t host_noseq;             // a host plays something else in place of the kit: the grid fires nothing (fills still do)
    // TR1 AS RESTART (12-12, Arlo: "i need a way to reset the pattern ... tr1 for play stop should probably
    // retrig"): with host_retrig set, a TR1 press starts the pattern, or restarts it, ON THE ONE (the clock
    // pulse nearest the press becomes step 0), and holding TR1 half a second stops it.
    uint8_t host_retrig, rebar;     // rebar: the next step search starts a bar afresh
    uint32_t pulse0, retrig_seq;    // the clock pulse that is step 0; counts restarts (a host's other engines follow)
    uint8_t host_build;             // a host's SNARE BUILD over this bar: bars in the build << 4 | this bar (1..); 0 = none. Quarters, then 8ths, then 16ths, getting louder
    // A HOST'S LOOP (Groove, 12-19): the pattern is read from a window of host_loop_n steps starting at step
    // host_loop_s0, counted from 16th index host_loop_i0. The clock's own step carries on underneath (the host's
    // bar count, arranger and screen positions are untouched), so letting go lands where the song has got to.
    uint8_t host_loop_n, host_loop_s0; int64_t host_loop_i0;
    int32_t host_idx_off;           // a host's "stays" loop release: whole steps added to the clock's 16th count (0 again at a start)
    uint8_t host_loop_sub;          // with a ONE-step window: that step is re-fired this many times a step (2 = 1/32 .. 8 = 1/128), 0/1 = no
    uint8_t host_borrow;            // CV channels (bit n = CV n+1) the host has borrowed: knobs on them are held
    volatile int8_t play_step;      // the pattern step last PLAYED (= step unless a loop is on), for the grid cursor
    uint8_t host_cut_from;          // a host's ANTI-FILL: from this step (1..15) to the bar line the drums say nothing; 0 = no cut
    uint16_t host_skip;             // bit per track a host leaves out right now (Groove's arranger: the bar before a change)
    volatile uint8_t shed;
    volatile uint8_t host_shed;         // a host short of time RIGHT NOW asks for tiers to be left out, fills included (Groove's fast guard)
    uint8_t hdr_stop;               // UI: which header tag the cursor is on (0 = pattern, 1 = beat)
    bool cur_hdr, pat_edit;         // UI: cursor on the header tag / turning changes the pattern
    char host_tag[12];              // shown after the kit name in the Live header ("P3")
    volatile uint32_t redraw_seq;   // a host changed the pattern under the page: repaint the grid
    volatile uint32_t focus_seq;    // bumped when one of this machine's pages is entered (a host reads it)
    void (*host_strip)(void *cells);        // a host may relabel knob-strip cells (kstrip_cell_t[KSTRIP_N]); Groove: K6 / K7 while its loop is on
    void (*host_line)(int y, bool force);   // a host's own status line under the grid (Groove: what TR1 / TR2 do right now)
    int long_target;                // menu id a long press on Live opens (0 = Setup); a host may repoint it
} beats_state_t;

extern beats_state_t bt;
extern fxrack_t bt_rk;
#define BT_SWING_EFF() ({ int _s = (int)bt.swing + bt.swing_off; _s < 0 ? 0 : _s > 100 ? 100 : _s; })
bool bt_find_pot(int kit, const char *trk, const char *pot, int *t, int *i);
void bt_engine_block(float *l, float *r, const machine_io_t *io, bool tr1, bool knobs);   // for a host machine
void bt_out_block(const float *l, const float *r, int32_t out[MACHINE_BLOCK]);
const char *bt_kit_name(int kit);
const char *bt_track_name(int kit, int track);
extern const uint8_t bt_tier[2][BT_TRACKS];   // load-shedding tier of each track (0 = always plays)
const x0x_param_t *bt_param(int kit, int track, int idx);
void bt_set(int kit, int track, int idx, int val);   // set a pot (UI side; the audio task applies it)
int  bt_get(int kit, int track, int idx);
