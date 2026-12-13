#pragma once
#include <stdint.h>

// PAD — a string-machine voice that can stand in for a 303 line in Acid/Groove.
// Six voices of two detuned band-limited saws, slow attack/release, one
// lowpass, and a three-tap ensemble chorus (two LFOs, 120 degrees apart: the
// Solina trick). It takes the same note_on / note_off the 303 gets, so a 303
// line plays it unchanged: every note takes the next free voice and rings out
// on its release, so a moving line stacks up into a chord in the line's scale.
// The four knobs: Cutoff, Reso, then MOTION (a slow sweep of the cutoff: deeper and faster as it turns up)
// and SPREAD (how far apart the two saws of a voice are tuned; on Glass, how fast the tone turns).
// Attack and release are settings of the line (pad_set_env), not knobs (Arlo 12-13: the knobs should work
// on the sound of the long droning notes).
// Original code (no vendored source). Mono. ~35 us a 32-frame block.

#define PAD_VOICES 6
#define PAD_DL 1024                 // ensemble delay line, frames (23 ms)

typedef struct {
    uint32_t ph[PAD_VOICES][2], inc[PAD_VOICES][2];
    float rinc[PAD_VOICES][2];      // 1 / inc, for the saw's edge correction
    float env[PAD_VOICES], tgt[PAD_VOICES];
    float lvl[PAD_VOICES];          // > 0: the note has let go but is still swelling to this level; it fades from there
    int8_t note[PAD_VOICES];
    int held;                       // voice of the note being held, -1 none
    uint8_t chord;                  // bit per voice: held as part of a chord (pad_chord)
    float atk, rel;                 // envelope coefficients per frame
    float a1, a2, a3, kq, ic1, ic2; // lowpass (trapezoidal SVF)
    uint8_t pot[4];
    uint8_t atk_v, rel_v;           // attack / release, 0..127 (pad_set_env)
    uint32_t mph;                   // MOTION's LFO phase
    uint8_t wave;                   // 0 = two detuned saws a voice (strings); 1 = GLASS: a sine bent by a sine an octave up
    float dl[PAD_DL];
    uint32_t w, lfo_slow, lfo_fast;
    float tap[3];                   // where each tap ended the last block, frames
    int idle;                       // frames of silence going in; past the delay line = nothing to render
} pad_t;

void pad_init(pad_t *p);
void pad_note_on(pad_t *p, int note, int accent, int slide);
void pad_note_off(pad_t *p);
// hold these notes (up to 3) until the next chord or note_off: the last chord's
// voices fade on the release while the new ones swell; a note in both just stays
void pad_chord(pad_t *p, const int *notes, int n, int accent);
void pad_all_off(pad_t *p);
void pad_silence(pad_t *p);                         // everything to rest at once: voices, filter, ensemble line (the host has faded it out)
void pad_set(pad_t *p, int which, int value);       // 0 cutoff, 1 reso, 2 motion, 3 spread; 0..127
void pad_set_env(pad_t *p, int attack, int release); // 0..127 each: 2 ms .. 1.5 s, 30 ms .. 6 s
void pad_motion(pad_t *p, int n);                   // once a block, before pad_render: moves the cutoff
void pad_render(pad_t *p, float *out, int n);
const char *pad_pot_name(int which);
