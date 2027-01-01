# Slicer

**Any-length sample slicer.** Chop a pool sample into slices by grid,
transient detection, or an imported Octatrack `.ot` file, and fire them from
triggers/CV. No length ceiling: slice attacks live in RAM, tails stream from
SD while a slice plays.

![Slicer live](img/slicer-live.png)
![Slicer setup](img/slicer-setup.png)

## Features

- **Three slicing modes**: `Grid` (equal divisions), `Transient` detection
  with a **Sensitivity** dial-in screen, or `OT` (offered when the sample has
  a `.ot` file next to it). A Grid or Transient choice made over a sample's
  `.ot` is saved for that sample; loading a different sample uses its own
  `.ot`. The web page can download the current slices as a `.ot` (up to 64
  slices).
- **Streaming architecture**: per-slice 80 ms attack heads in RAM, the
  playing slice's tail streamed into a 2 s ring — works on an 8-minute file
  as easily as an 8-second one.
- **Reverse** playback. **Auto** walks on to the next slice
  when one ends.
- **Clock play** (Setup **Play** = `Clock`) turns the Slicer into a break
  player: the sample is taken for a loop of **Beats** beats, the clock walks
  a playhead through it, and each slice fires as the playhead reaches it.
  TR1 starts it on the next beat and stops it; holding TR2 repeats the slice
  that is sounding; the Slice knob becomes **Shift**, a number of slices
  added to the running one. With **Fit** on, slices play at the clock's tempo
  over the loop's own, so each fills its step. Beats `Auto` takes the power
  of two that puts the loop's tempo at 75 BPM or more. Without a locked clock
  it starts at once and runs at the loop's own tempo. Auto does not apply in
  Clock play.
- In `Trig` play a trigger waits a few milliseconds before it fires when the
  slice is picked by a CV, so a slice CV sent together with the trigger has
  settled.
- **FX box** on Live: a DJ-style filter (low-pass left of noon, bypass at
  noon, high-pass right) with resonance, then a reverb (Room/Hall/Plate/
  Shimmer) with mix. Both run only while the box is ON.
- Speed: unity plateau at noon, 0.5x–2x. Pitch from a 1V/oct jack, quantized
  to semitones.
- Along the bottom of Live: the **TR1 / TR2 button line** (TR1 reads
  FIRE n for the selected slice, green while a slice plays; TR2 reads
  FIRE+NEXT; the right end shows LOADING, NO SAMPLE or AUTO) and the
  **K5–K8 knob strip** with each knob's job and value. In Clock play TR1
  reads PLAY, WAIT (until the next beat) or STOP, TR2 reads REPEAT, and the
  right end shows the loop's length in beats while stopped, then CLOCK or
  FREE (no clock) while it runs; the slice count by the name shows the slice
  that is sounding.
- Async loads with progress — a long file scans peaks + envelope in the
  background (~1.5 min per 8 min of audio). Sample names up to 31 characters;
  the web file browser can load a sample straight into the Slicer.

## Controls

| Control | Function |
|---|---|
| TR1 | Fire the selected slice. Clock play: start (on the next beat) / stop |
| TR2 | Fire the selected slice and step to the next. Clock play: hold to repeat the sounding slice |
| CV1 | Pitch, 1V/oct (input selectable) |
| CV matrix | Speed (K5), Slice (K6), Reso (K7), Filter (K8); Level, Pitch unassigned |
| Encoder | Pick Slices / File / FX; press into the slice bar, turn to select, press to play (Clock play: turn sets the shift, press starts / stops), long to leave. Press on File opens the browser, press on FX turns the box on or off |
| Encoder long | Live ↔ Setup |

These are the CV matrix defaults and can be changed there. Slice on K6 also
follows a CV patched to that jack. The filter and resonance knobs are heard
only while the FX box is ON.

## Setup

Mode (Grid/Transient/OT), Slices (Auto/8/16/32/64/128), Sensitivity, Sample,
Auto, Reverse, Reverb, Rev Mix, CV Matrix, Play (Trig/Clock), Beats
(Auto/4/8/16/32/64), Fit.
