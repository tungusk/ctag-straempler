# Deck

**Tempo-syncing track player that can grow a second deck.** Streams long
tracks from SD and locks their beat to the module clock. Deck starts as one
deck; put a second track or the line input on deck 2 and a crossfader
appears between the two. (Two decks used to be a separate machine,
DoubleDecker.)

![Deck live](img/deck-live.png)
![Deck setup](img/deck-setup.png)

## Features

- **Beat-level lock**: varispeed playback follows the clock and the track's
  beat is held on the clock's beat. Deck 1 can be set free (Sync off); deck 2
  always follows the clock.
- **Deck 2** is `none`, `track` or `line input`, chosen in Setup or from the
  Live header, also while deck 1 plays. Any change first pulls the fader to
  deck 1, and it waits there until the fader knob is brought to it. Loading a
  new track onto deck 2 does the same. Leaving `track` stops deck 2.
- **Line input on deck 2** passes through deck 2's filter and the fader like
  a track. It has no transport or loop; TR1 mutes it.
- **Crossfader** with an equal-power curve, and a **DJ filter per deck**
  (noon = off, left = low-pass, right = high-pass) ahead of the fader.
- **Quantized transport**: with a locked clock, starts and stops land on the
  next bar. With no clock they happen at once.
- **Tempo and beat-grid analysis**, kept in the track's sidecar. With Auto
  BPM on, a track with no tempo is analyzed when it is loaded. Analysis runs
  on stopped decks only, one at a time.
- **Loop** per deck: 1/4 to 256 beats in doublings, anchored on the beat at
  or before the playhead, with a momentary loop on a held TR2.
- **Cue**: one per track, kept in its sidecar. Starts, restarts and stops go
  to the cue, and the track loop wraps from it. With no cue set it is the
  first downbeat.
- **Resync**: hold TR1 + TR2 together and let go on the beat; the track
  slides to the nearest beat and the lock point moves with it.
- **Feel** (x0.5 / x1 / x2, saved with the track) for a tempo found at half
  or double; BPM and Grid Nudge correct the grid by hand.
- **Takeover** (two decks, off by default): the fader moves to a deck when
  it starts, as a cut or over 1, 4 or 8 beats. Moving the fader knob takes
  it back.

## Live page

- **Header**: four chips (`SYNC` / `FREE`, the selected deck's feel, `CUE`,
  and `2 OFF` / `2 TRK` / `2 LINE`), and the clock tempo at the right, green
  when locked.
- **One deck**: track name, a state line (`PLAY` / `ARM` / `STOP` or
  `LOOP n`, track BPM, length; `no grid` with no tempo, `analyzing n%`
  during analysis), and the transport bar: grey waveform, white playhead,
  border blue when stopped, amber while waiting for the bar, green when
  playing. While looping the box shrinks to frame the loop window. A notch
  at the top and bottom of the bar marks the cue, white when set, grey on
  the first downbeat.
- **Sync-lag meter** (one deck) under the bar: centre = on the clock, ticks
  every 5 ms out to ±15 ms, marker to the right = late; green inside 2 ms,
  amber outside. Blank unless the deck is playing, synced and locked.
- **Two decks**, stacked (default): deck 1 above and deck 2 mirrored below,
  the fader a thin line between them. The selected deck wears its number on
  a white plate and a white line through its waveform. Side by side draws
  two tiles, the selected one in a white frame. The line input shows
  `Line In`, `LIVE` or `MUTED`, and a level bar in place of the waveform.
- **TR1 / TR2 button line** for the selected deck, with a status word at
  the right (`LOCK`, `NO CLOCK`, `FREE`, and `HALF` / `DOUBLE` with one
  deck). One deck and the side-by-side layout also show the **K5–K8 knob
  strip**: each knob's job and value, with a white tick where a knob has not
  caught its value yet.

## Controls

| Control | Function |
|---|---|
| TR1 | Selected deck: tap = start on the bar (restart if playing), hold = stop on the bar. On the line input: mute on / off |
| TR2 | Selected deck: press = loop on / off, hold = momentary loop. Nothing on the line input |
| TR1 + TR2 held | Resync the selected deck on release |
| Knob 5 | One deck: speed. Two decks: crossfader |
| Knob 6 | Loop window |
| Knob 7 | Loop length |
| Knob 8 | DJ filter of the selected deck |
| Encoder turn | Walk deck 1, deck 2, then the four chips. With a deck grabbed: phase nudge when it follows a locked clock, otherwise a one-bar scrub |
| Encoder press | On a chip: change it (`CUE` sets the cue on the beat nearest the playhead, or clears it when the playhead is on it). On a deck: grab it, press again to let go. An empty deck, or a single stopped deck, opens the track browser |
| Encoder long | Setup |

The button line reads `START` / `RESTART` for TR1 (`STARTS ON BAR`,
`STOPS ON BAR` while it waits) and `LOOP n` for TR2, on an amber plate while
the loop is on. TR2 shows `NO GRID` when the track has no tempo (a loop
needs one) and `FINDING n%` during analysis. A loop can only be engaged
while playing; a restart, a stop or a scrub leaves it.

The knob jobs are the CV Matrix defaults. Speed, synced: x0.5 below a
quarter turn, x2 above three quarters, x1 between. Sync off: 0.5x to 2x with
a flat spot at noon. With two decks and Sync off, deck 1 keeps the speed the
knob last gave it. The loop pair only acts while a loop is engaged, and both
decks share it on the selected deck; give deck 2 its own channels in the
matrix and both loops answer at once. The filter and speed knobs wait until
they cross the current value. Matrix destinations: DJ filter, Speed, Loop
Window, Loop Length with one deck; DJ filter, Crossfade, Loop Win A, Loop
Len A, Loop Win B, Loop Len B with two. Each set keeps its own assignments.

## Setup

Track, Deck 2 (none / track / line input), Track 2, Sync, Clock Src, Clock
(PPQ), Loop Len (the same value as the loop length knob; default 4 beats),
Loop Release (catches up: leaving a loop jumps to where the track would have
been; stays: it plays on from the loop), Track Loop (on: the track wraps at
its last whole beat; off: it stops at the end), Feel, Feel 2, BPM, Grid
Nudge (2 ms steps, within one beat), Analyze (stopped deck only), Auto BPM,
Takeover (off / cut / 1, 4 or 8 beats), Layout (stacked / side by side),
Knobs (fixed / contextual), Fader Lock, CV Matrix.

Track 2 and Feel 2 appear when deck 2 is a track; Takeover, Layout, Knobs
and Fader Lock when deck 2 is anything but none. Sync is deck 1's. BPM, Grid
Nudge and Analyze act on the selected deck. Deck 2 reads `no memory` if a
second track deck cannot be given its buffer. Clock Src and Clock edit the
module-wide clock.

Knobs = contextual overrides the matrix with a two-knob scheme: K6 is the
filter and K7 the crossfader, and while the selected deck loops they become
loop window and loop length. With Fader Lock on, K7 stays the crossfader.

The web file browser can load a track onto deck 1 or deck 2; loading onto
deck 2 brings the second deck up.
