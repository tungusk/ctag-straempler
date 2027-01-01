#include "machine.h"
#include "machine_sampler3.h"
#include "machine_looper.h"
#include "machine_fourtrack.h"
#include "machine_slicer.h"
#include "machine_granular.h"
#include "machine_glitch.h"
#include "machine_drumsampler.h"
#include "machine_freesound.h"
#include "machine_dualdeck.h"
#include "machine_tracker.h"
#include "machine_radio.h"
#include "machine_synth.h"
#include "machine_instsampler.h"
#include "machine_tape.h"
#include "machine_editor.h"
#include "machine_beats.h"
#include "machine_acid.h"
#include "machine_groove.h"

// NOTE: the legacy "Sampler2" fork (s2_machine_sampler, components/machine_sampler2)
// was pulled from the build 2026-07-18 — sampler3 ("Sampler") has the hardware
// verdict. The code stays in the repo but machine_sampler2 is now in
// EXCLUDE_COMPONENTS (top-level CMakeLists.txt) so it no longer compiles or
// links. Re-add it here + drop it from EXCLUDE_COMPONENTS to bring it back.

// Machines shipped in this firmware, in selector order. This file is the ONLY
// place outside a machine's own component that may name a machine symbol —
// remove a line here and that machine's code drops out of the build entirely.

extern const machine_t machine_stub;   // main/machine_stub.c

const machine_t *const machine_registry[] = {
    &machine_sampler3,       // "Sampler" — the deck-architecture rebuild
    // Looper is HIDDEN (12-23, Arlo: "we can return to it later"). The component still compiles; to bring it
    // back add `&machine_looper,` here.
    &machine_slicer,
    &machine_fourtrack,      // "4Track" — four mono tracks on the card (12-27)
    // Granular and Glitch left the roster 2026-12-23 (Arlo: Tape's work overlaps them; "keep them in the repo
    // but remove them from prod for now"). Their components still compile; to bring one back, add
    // `&machine_granular,` / `&machine_glitch,` here.
    &machine_drumsampler,
    &machine_deck,         // "Deck": one deck that can grow a second, a track or the line input (DoubleDecker folded in 12-24)
    &machine_tracker,
    &machine_freesound,
    &machine_radio,        // "Radio" — icecast/shoutcast MP3 streamer
    // Synth and Keys MERGED 2026-12-23 into machine_instsampler, which now carries the name "Synth": a patch
    // chooses its source (a sample with zones, loop and auto-tune, or the VA / FM / wavetable oscillators) and
    // has two envelopes. The old machine_synth component stays in the repo and still compiles, but it must not
    // be listed here beside this one: both are called "Synth".
    &machine_instsampler,  // "Synth" — one voice, source per patch
    &machine_tape,         // "Tape" — single-track tape recorder/editor (big-wave UI, FX-in-path)
    &machine_editor,       // "Editor" — offline file->file sample ops
    // Beats and Acid left the roster 2026-12-10: Groove hosts both engines and
    // their pages, with a per-part on/off. Their components stay (Groove links
    // them, and each is still a complete machine_t): to bring one back as its
    // own machine, add `&machine_beats,` / `&machine_acid,` here.
    // GROOVE IS IN THE REV 3 IMAGE ONLY (12-31). It needs its per-block code in fast memory (hot_attr.h), and that
    // room exists only when the old chips' PSRAM cache workaround is off. On the all-chips image it ran late in
    // its fullest bars, so that image leaves it out of the roster (the code still compiles there).
#ifndef CONFIG_SPIRAM_CACHE_WORKAROUND
    &machine_groove,       // "Groove" — drum kit (808/909) + two 303 lines (X0X engines)
#endif
    &machine_stub,
    NULL,
};
