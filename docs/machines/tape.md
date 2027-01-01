# Tape

**Single-track tape recorder and looper.** One tape in RAM (15, 30 or 40 s,
mono or stereo) that you record the line input onto, or load any pool sample
onto. TR1 plays it, TR2 records and overdubs, and four knobs play the loop:
speed, where it sits, how long it is, and a filter. A take recorded against
the clock keeps its tempo and bar line.

![Tape with material](img/tape-live.png)
![Tape empty](img/tape-empty.png)

## Features

- **Recording**: TR2 on a stopped tape starts a new take from the top; TR2
  again ends it into a loop that carries on playing; TR2 while a loop plays
  overdubs into it (**Overdub** `replace` or `mix`, with **Dub Keep** setting
  how much of the old layer each mix pass leaves). Recording stops by itself
  when the tape is full.
- **Clock Lock** (on by default): with the clock locked, a new take ends on
  the nearest whole bar and is stamped with its tempo. Playback then follows
  the clock by tape speed and holds the bar line, and TR1 play waits (at most
  a bar) for that bar line. A take of 16 beats or more gets a loop window of
  16, 32, 64… beats starting on a downbeat found in the audio; the rest of
  the take stays on the tape. With Clock Lock off a take ends where you
  press and plays straight.
- **Loaded samples** get a beat too: from the sample's sidecar if it has one
  (a Tape take, or a tempo found by Deck); otherwise a file that fits the
  tape whole is taken for a loop of 1, 2, 4, 8… beats (**Tape Beats**
  corrects a wrong guess), and a file cut off by the tape length is analysed
  in the background (**Find Tempo** runs that by hand).
- **Four knobs** on the loop (CV matrix defaults, each can be moved). "A
  take with a beat" below means one that carries a tempo, with Clock Lock on:
  - **Speed** (K5): noon is straight. Free, it is a varispeed of an octave
    either way. On a take with a beat it has three places
    (half, straight, double) so the loop stays on the clock.
  - **Scrub** (K6): slides the loop along the tape, full left = the start of
    the tape, full right = its end. On a take with a beat it moves in beat
    steps.
  - **Length** (K7): noon is the full loop. On a take with a beat, right of
    noon shortens through the even lengths (…4, 2, 1, 1/2, 1/4, down to 1/16
    of a beat) and left of noon through the dotted ones (…3, 1 1/2, 3/4, 3/8,
    3/16). Without a beat either side sweeps smoothly down to 1/256 of the
    loop.
  - **Filter** (K8): open at noon, low-pass to the left, high-pass to the
    right. It is on the output, so it is heard and never recorded.
- **Loop Feel** sets how Scrub and Length behave on a take with a beat:
  `slide` (scrub moves by beats and playback keeps its place; changes land at
  once), `repeat` (Length grabs what is playing, a new scrub place restarts
  the loop, changes land on the next sixteenth; both sides of the Length knob
  are the even lengths) or `hop` (scrub moves one loop length per step,
  changes land on the next beat; even lengths both sides).
- **After a take that was stopped** (with TR1, or by the tape running out)
  the first play runs the take from its start with Scrub at home and Length
  full, wherever the two knobs were left. Each knob takes over again when it
  is next turned, and that first turn is scaled: it starts from home / full
  at the knob's present position and still reaches both ends of its range,
  after which the knob reads directly. A take ended with TR2 instead loops at
  once at the knob positions.
- **FX**: Input Drive, then the FX rack (FX1, FX2, FX3 reverb). **Route**
  sets the rack `pre` (printed to tape as you record, playback dry), `post`
  (the tape records dry and the rack colours the output; the first punch-in
  switches it to pre) or `off`. Drive is always recorded. Synced effects
  follow the clock tempo.
- **Edits** on the crop, tape stopped: reverse, normalize, fade the edges
  (15 ms). **Crop** saves the loop as you hear it to a new file and makes
  that the tape; it works while playing.
- **Takes save themselves** as WAVs in `usr/TAPE`: a finished take as
  `CUT_NNNN`, a Crop as `TLP_NNNN`. An edited take is written about 10 s
  after the last edit; anything still unsaved is written when you load
  another sample or leave Tape. Tape reloads the last take when you come
  back.
- **Record To `card`** skips the tape: TR2 punches a take of any length
  straight to `usr/REC` as `TAP_NNNN`, through Drive and the FX rack. In
  this mode the strip is the live input scope, red while a take runs; the
  button line reads `REC` under the record trigger and then the take's
  length (`m:ss`) while it runs; and the title reads `Card Record` until a
  take is saved, then that take's name with the green check.
- **Play Mode** (a Setup row and a CV matrix destination): `loop`, `once`
  (stops at the end of the loop), `rev loop` or `rev once` (the loop read
  backwards). It applies to playback only; recording and overdub read
  forward.

## Live page

- **Top line**: mono / stereo, the speed when it is off noon, `CLIP` if the
  take hit the input ceiling, then the state (`STOP`, `PLAY`, `REC`, or `CUE`
  while play waits for the bar line), position / tape size, and the tempo
  with `LOCK` (held on the clock's beat), `SYNC` (following its tempo), `CLK`
  or `man`.
- **Title**: the take or sample name (`Blank Tape`, or `REC-001` until a new
  take is saved), with a green check once it is on the card. It is the load
  button: when the encoder is on it the name turns bold white, and a press
  opens the browser.
- **The strip** is a scope in the transport's colour: **blue** when stopped,
  showing the input (it turns **yellow** for a moment when the input clips); **red** while a new take records, showing the input;
  **green** while playing, showing the tape's output. It switches to the
  **waveform** (loop lit, the rest dim, beat and bar lines, playhead) for two
  seconds whenever Scrub or Length moves, while the encoder is on IN, the
  window or OUT, and during an overdub. Setup **Loop View** picks what a
  playing loop shows: `scope` (default) keeps the green trace, `waveform`
  shows the waveform whenever the loop is shortened or moved. **Input
  Scope** picks the trace: `standing` (default, the wave held still like a
  triggered scope) or `sweep` (the level drawn across).
- **Loop readout**, under the strip, appears only when there is a loop to
  report: `LOOP  IN 1.20s  OUT 3.20s  4.0 beats`. With a crop point selected
  it reads `CROP` and shows the crop points. While recording it shows the
  elapsed time and beats.
- **TR1 / TR2 panel**: what a press of each does now, in big letters (TR1:
  `PLAY`, `STOP` in blue, `WAIT`, or by TR1 Mode `RETRIG` (`ONCE` when Play
  Mode is a once mode) / `GATE`;
  TR2: `REC`, `LOOP`, `TO BAR`, `DUB`, `DUB +`, `DONE`), over a row of the
  four knobs with their names and values. A value is dim until its knob has
  been moved.
- **Buttons**: turning the encoder past OUT swaps the panel for two rows of
  buttons with a hint line. `Rev`, `Norm`, `Fade` (stopped only; skipped
  while the tape rolls), `Crop`, then `FX1` `FX2` `FX3` (shown by effect
  name; press cycles the effect, long-press opens its page) and the route
  (`pre` / `post` / `off`).

## Controls

| Control | Function |
|---|---|
| TR1 | Play / stop. During a new take: end it and stop. During an overdub: end it and stop. **TR1 Mode** changes it to `restart` (every press starts the loop again; with Play Mode `once`, every press plays it once) or `hold` (plays while held) |
| TR2 | Stopped: record a new take. During a new take: end it into a loop. Playing: overdub in / out. Held ~0.7 s after a press that started recording: erases the tape, and the new take starts when you let go. **TR2 Mode** `hold` records only while held |
| Knob 5 | Speed |
| Knob 6 | Scrub |
| Knob 7 | Length |
| Knob 8 | Filter |
| Encoder turn | Move the selection: name, IN, window, OUT, then the buttons. With a point grabbed, move it (by beats, or to zero crossings with no tempo) |
| Encoder press | Name: load a sample (stopped only). IN / window / OUT: grab, press again to drop. Buttons: fire |
| Encoder long | Setup (on an FX button: that slot's page; with a point grabbed: let go of it) |

The knob jobs are the CV matrix defaults. Other destinations: Crop In, Crop
Out, Level, Reso, two per FX slot (named after the loaded effect), Rev
Mix and Play Mode. Speed, Scrub and Length are performance controls and are not saved.
TR1 and TR2 can be swapped in the web CV Matrix card.

## Setup

TR1 Mode (start/stop / restart / hold), Play Mode, Loop Feel, Clock Lock, Clock In, Internal BPM, Tape Beats, Find
Tempo, FX1, FX2, FX3 Reverb, Filter Reso, Input Drive, Output Level, Record
From (input / tape, which re-records the tape through the chain), Input
Monitor, Input Scope, Loop View, TR2 Mode (tap / hold), Record To (tape /
card), Overdub (replace / mix), Dub Keep (mix only), CV Matrix, Tape Size,
Channels, Clear Tape.

Tape Size and Channels clear the tape; with a take on it the first press
asks and the second does it. A stereo tape needs twice the memory, so it can
come up shorter than the size chosen. Clock In and Internal BPM edit the
module-wide clock.

Loading from the web file browser is refused while the tape rolls;
otherwise it is queued and runs a moment later.
