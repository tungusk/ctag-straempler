#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "machine.h"
#include "cvmtx.h"
#include "bass303.h"
#include "tb3po.h"
#include "pad.h"

// "Acid" — two TB-303 voices (X0X's bass303) each playing a 16-step line that
// the TB-3PO generator writes from a seed. Runs on the core clock, on the
// clock's own bar position. No samples, no SD.

#define AC_VOICES 2
#define AC_STEPS  16
#define AC_POTS   12
enum { ACM_CUT = 0, ACM_RES, ACM_ENV, ACM_DEC, ACM_PER };      // matrix dests per voice
#define ACM_N (ACM_PER * AC_VOICES)
// a line's voice. 303M is the same 303 "modded": square wave, full accent, longer slide and accent decay.
// GLASS is the pad with its other voicing (pad.h: a two-sine FM pair a voice instead of two saws).
enum { AC_ENG_303 = 0, AC_ENG_PAD, AC_ENG_MOD, AC_ENG_GLASS, AC_ENG_N };
#define AC_IS_PAD(e) ((e) == AC_ENG_PAD || (e) == AC_ENG_GLASS)
enum { AC_PS_ROOT = 0, AC_PS_PROG, AC_PS_LINE, AC_PS_N };
extern const char *const ac_ps_names[AC_PS_N];
extern const char *const ac_eng_names[AC_ENG_N];

typedef struct {
    bass303_t *v[AC_VOICES];        // internal RAM
    bpart_t line[AC_VOICES];        // the steps + the generator's settings
    uint8_t pot[AC_VOICES][AC_POTS];      // base pot values (what Setup shows, what a preset stores)
    uint8_t applied[AC_VOICES][AC_POTS];  // what the voice was last given (audio task)
    bool    mute[AC_VOICES];
    uint8_t eng[AC_VOICES];         // the line's voice: AC_ENG_303 / AC_ENG_PAD (pad.h)
    uint8_t pseq[AC_VOICES];        // what a pad line plays: AC_PS_ROOT / AC_PS_PROG / AC_PS_LINE
    uint8_t drop[AC_VOICES];        // OFF-BEAT CHANCE: about half a 303 line's off-beat notes are "maybe" notes, left out this % of the time
    uint8_t host_fill, host_fill_var;   // a host asks the 303s for a fill in this bar: 1 = the last beat, 2 = the last half
    uint8_t pbars[AC_VOICES];       // AC_PS_PROG: bars a chord (1, 2, 4, 8)
    uint8_t penv[AC_VOICES][2];     // a pad voice's attack / release, 0..127 (preset "patk" / "prel")
    pad_t  *pad[AC_VOICES];         // one block per line; internal RAM unless acid_pad_psram says otherwise
    uint8_t swing;                  // 0..100, as Beats
    volatile uint8_t regen_quiet;   // a host asked for these new lines itself (Groove's arranger): no autosave for them
    bool lite;                      // the engine's light mode: no oversampling (a host short of CPU sets it)
    volatile bool run;
    volatile int  step;             // step last played (-1 = none)
    volatile uint8_t regen;         // bit v: write a new line for voice v (audio task does it between blocks)
    int64_t last_idx; bool have_idx;
    // a host's loop: see beats_priv.h
    uint8_t host_loop_n, host_loop_s0; int64_t host_loop_i0;
    int32_t host_idx_off;           // a host's "stays" loop release: whole steps added to the clock's 16th count (0 again at a start)
    uint8_t host_loop_mask;         // which lines the loop holds: bit 0 = A, bit 1 = B
    uint8_t host_loop_sub;          // with a ONE-step window: that step is re-fired this many times a step (2 = 1/32 .. 8 = 1/128), 0/1 = no
    uint8_t host_borrow;            // CV channels (bit n = CV n+1) the host has borrowed: knobs on them are held

    uint32_t pulse0; uint8_t rebar;  // a host's restart: the clock pulse that is step 0; the next step search starts the bar afresh (beats_priv.h)
    volatile uint32_t idx16;        // last_idx for readers outside the audio task (the 16th count, low bits)
    bool sounding[AC_VOICES]; bool prev_slide[AC_VOICES];
    int  off_in[AC_VOICES];         // frames until the gate falls (0 = none pending)
    int  step_frames;               // length of a 16th at the current tempo
    cvmtx_t mtx;
    int sel;                        // UI: selected voice
    float peak;
    bool host_gain_on; float host_gain[2];   // a host mixes the two lines itself (linear gain a line)
    bool host_no_oth;               // a host with a matrix of its own on the jacks: the "Oth" entries (CV1-4 on the other line) are off
    bool host_tr2_off;              // a host has TR2 for something else right now
    void (*host_pat_adj)(int dir);  // a host with patterns: the header tag is a cursor stop, turn = this
    char host_tag[12];              // shown in the Live header ("P3")
    bool silent;                    // a host switched the part off: every line rests, nothing renders
    uint8_t host_mute;              // bit per line a host rests right now (Groove's arranger); not saved
    int8_t host_tr[2];              // ...and one per line (Groove: CV1 / CV2 at 1 V/oct)
    int8_t host_dens[2];            // a host's push on a line's note density, -100..+100: below 0 notes drop out, above 0 rests play the root
    int8_t host_transpose;          // a host's CV transpose, semitones, both lines (lands on the next note)
    int8_t ext_off[AC_VOICES][4];   // a host's CV offsets onto Cutoff / Reso / EnvMod / Decay, in pot units
    volatile uint32_t focus_seq;    // bumped when one of this machine's pages is entered (a host reads it)
    void (*host_strip)(void *cells);        // a host may relabel knob-strip cells (kstrip_cell_t[KSTRIP_N]); Groove: K6 / K7 while its loop is on
    void (*host_line)(int y, bool force);   // a host's own status line under the lanes (Groove: what TR1 / TR2 do right now)
    int long_target;                // menu id a long press on Live opens (0 = Setup); a host may repoint it
} acid_state_t;

extern acid_state_t ac;
extern const char *const ac_mtx_labels[ACM_N];
void ac_engine_block(float *mix, const machine_io_t *io, bool tr1, bool knobs);   // for a host machine
void ac_pad_chord(int v, int pos, int n[3]);   // a pad line's chord `pos`, MIDI notes
int  ac_pad_pos(int v, int *at, int *of);     // the chord playing (0..3) and how far through it, in 16ths
// A host's density push on line v (ac.host_dens): the gate step `step` has under it. Which steps go first (or
// come in first) is fixed by the line's seed; the one stays until the very end. Engine and screen both use it.
static inline int ac_dens_gate(int v, int step, int gate)
{
    const int dn = ac.host_dens[v];
    if (!dn) return gate;
    const int p = (int)((((ac.line[v].gen.seed ^ ((uint32_t)step * 0x85EBCA6Bu)) * 2246822519u) >> 16) % 100u);
    if (dn < 0 && gate != G_REST && p < -dn && (step || dn <= -95)) return G_REST;
    if (dn > 0 && gate == G_REST && p < dn) return G_NOTE;
    return gate;
}
void ac_new_line(int v);            // new seed -> new line (UI side: queued for the audio task)
extern uint8_t acid_pad_psram;
