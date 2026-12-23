# DoubleDecker

**Two synced decks and a crossfader.** Both decks lock their beat to the
same clock; the crossfader blends them with equal power, and a DJ filter
sweeps the selected deck — a two-turntable rig in 18HP. It is the same
engine as Deck, run with two decks.

![DoubleDecker live](img/dualdeck-live.png)
![DoubleDecker setup](img/dualdeck-setup.png)

## Features

- Two independent streamed decks, each locked at beat level to the module
  clock (see Deck). Both are always synced; there is no free-running mode.
- **Auto-BPM**: loading a track with no tempo analyzes it in the background
  (stopped decks only, one at a time) so both decks can loop.
- **Per-deck DJ filter** (LP↔HP sweep, noon = bypass), before the fader.
- **Loops** per deck (ladder of doublings, 1/4 to 256 beats), anchored on
  the beat, with a momentary loop.
- **Quantized transport**: with a locked clock, starts and stops land on the
  next bar. With no clock they happen at once.
- **Both-trig resync gesture** on the selected deck.
- **Feel** per deck (x0.5 / x1 / x2, saved with the track) for a tempo
  found at half or double.
- **Takeover**: optionally move the crossfader to a deck when it starts
  (off by default). Moving the fader knob takes it back.
- Layouts: stacked (default) or side by side. The selected deck wears its
  number on a white plate (stacked) or a white frame (side by side), and a
  thin white line through its waveform.
- A **TR1 / TR2 button line** at the bottom says what each button does to
  the selected deck right now, with LOCK / NO CLOCK at the right. The side
  by side layout also has the **K5–K8 knob strip** (job, value, and a tick
  where a knob has not caught its value); the stacked layout has no room
  for it and keeps a small button line.

## Controls

| Control | Function |
|---|---|
| TR1 | Selected deck: tap = start on the bar (restart if playing), hold = stop on the bar |
| TR2 | Selected deck: press = loop on/off, hold = momentary loop |
| TR1 + TR2 held | Resync the selected deck on release |
| Encoder turn | Switch the selection between deck 1 and deck 2 |
| Encoder press | Load a track into the selected deck (not while it plays) |
| Encoder long | Live ↔ Setup |

The button line reads START / RESTART for TR1 (STARTS ON BAR, STOPS ON BAR
while it waits) and LOOP n for TR2, on an amber plate while the loop is on;
NO GRID means the track has no tempo yet, FINDING n% that it is being
analyzed.

Knob defaults (CV Matrix, Knobs = fixed): K5 crossfade, K6 loop window,
K7 loop length, K8 DJ filter. Both decks share the loop pair and the filter
knob, and they drive the selected deck; give deck 2 its own loop channels
in the matrix and both loops answer at once. The loop pair only acts while
that deck's loop is on.

Knobs = contextual is the older two-knob scheme and overrides the matrix:
K6 is the filter and K7 the crossfader, and while the selected deck loops
they become loop window and loop length. With Fader Lock on, K7 stays the
crossfader.

## Setup

Clock Src, Clock (PPQ), Takeover (off / cut / 1, 4 or 8 beats), Loop Len
(the same value as the loop length knob; default 4 beats), Loop Release
(stays: leaving a loop plays on from the loop; catches up: jumps to where
the track would have been), Track Loop (on: a track wraps at its last whole
beat; off: it stops at the end), Layout (stacked / side by side), Knobs
(fixed / contextual), Fader Lock, Feel 1, Feel 2, BPM, Grid Nudge, Analyze,
Auto BPM, CV Matrix.

BPM, Grid Nudge and Analyze act on the selected deck; the row shows which.
Clock Src and Clock edit the module-wide clock. The web file browser can
load a track into either deck.
