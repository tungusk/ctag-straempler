# Looper

**4-track clock-synced RAM looper.** Record layered loops against the module
clock, save any track to the pool, shape each track with a band-pass filter.

![Looper live](img/looper-live.png)
![Looper setup](img/looper-setup.png)

## Features

- Four independent mono tracks in RAM, up to 8 s each. With Sync on and a
  locked clock, recording starts on the next bar and stops after **Bars**
  (1, 2, 4 or 8; default 4); the loop length is sample-exact to the clock.
  With Sync off or no clock, a take runs until you punch out or the 8 s
  fill.
- **Save Trk** writes the selected track to `usr/LOOPS/` as a `LOOPNNNN`
  WAV.
- **Bounce** mixes all tracks down to track 1 and clears tracks 2–4.
- Only one save or bounce runs at a time; a second one shows BUSY.
- Per-track **BP filter**, level and pan. All four CV Matrix destinations
  drive the selected track; the values stay with a track when you move to
  another one, and the knobs wait until they are moved.
- Monitor toggle for hearing the input while overdubbing.
- If memory is short at start, Looper runs with the tracks it could get;
  a missing track will not record (TR1 shows NO RAM).

## Controls

| Control | Function |
|---|---|
| TR1 | Selected track: record / action (same as encoder press) |
| TR2 | Selected track: play from the start / stop |
| Encoder turn | Select track |
| Encoder press | Selected track: arm/record, cancel, punch out, stop, re-record |
| Encoder long | Live ↔ Setup |

Each press steps the selected track on: empty → armed (or recording when
unsynced) → playing → stopped → re-record. Pressing while armed cancels;
pressing while recording punches out early.

CV Matrix defaults: K5 track level, K6 track pan, K7 resonance, K8 cutoff
(the filter pair acts only while BP Filter is on). If TR1 or TR2 is chosen
as the clock source (web settings), that trigger stops acting as a button.

## Live page

Waveform-thumbnail lanes, one per track. Each lane's bar has a box in the
state colour (armed = amber, record = red, play = green, stopped = blue), a
white playhead, the state word, the loop length in seconds and a small
level bar; the selected lane wears its number on a white plate. The header
shows the clock tempo when locked.

Along the bottom, the **TR1 / TR2 button line** says what each button does
to the selected track right now — TR1: ARM (REC when unsynced), CANCEL,
END, STOP, RE-REC; TR2: PLAY or STOP — with FREE, NO CLOCK or LOCK at the
right. Under it the **knob strip** shows K5–K8 with their jobs and values
for the selected track; the filter knobs appear only while BP Filter is on.

## Setup

Sync, Clock Src, Bars, Monitor, BP Filter, Clock PPQ, Save Trk, Bounce,
CV Matrix. Clock Src and Clock PPQ edit the module-wide clock.
