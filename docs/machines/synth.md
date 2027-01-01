# Synth

**One mono voice whose sound source is chosen per patch** — a pitched sample
(up to 8 zones, with a sustain loop and auto-tune) or one of three
oscillators (virtual-analog, 2-op FM, wavetable). Everything after the source
is shared: two envelopes, a low-pass filter, glide, an LFO, the FX rack and a
CV matrix. Patch a 1V/oct pitch and a gate and play it. (Sample instruments
used to live in a separate machine called Keys.)

![Synth live](img/synth-live.png)
![Synth setup](img/synth-setup.png)

## Features

- **Source** (`Sample`, `Osc VA`, `Osc FM`, `Wavetable`), set on the Live page
  or the Setup `Source` row. Setup lists only the rows the chosen source uses.
  - **Sample**: mono, held in memory, played over two octaves either side of
    its root. Up to **8 zones**; each note plays the zone with the nearest
    root. `Load Sample` replaces the whole set, `Add Zone` appends one,
    `Clear Zones` keeps zone 1 and drops the rest. All zones share one memory
    block (about 22 s at most), so total length runs out before zone count.
  - **VA**: saw to square morph (`Shape`).
  - **FM**: two operators, `FM Ratio` (0.25–16) and `FM Index` (0–8); the amp
    envelope scales the index.
  - **Wavetable**: `Load Wave` takes any pool sample. A short file is one
    cycle, with a wavefold (`Fold`). A longer file is a table of 2048-sample
    frames (up to 64) that `Wave Pos` scans.
- **Auto-Tune** (sample): detects a zone's pitch and writes Root Note + Fine;
  the row shows the verdict and where it came from (heard, octave from the
  sample's name, name only, or `unsure` and not applied). **Tune on Load**
  runs it on every fresh load.
- **Forward sustain loop** per zone: Loop Start / End snap to zero crossings
  and the wrap has a crossfade, so a note rings for as long as it is held.
- **Pitch**: 1V/oct added to `Base Note`, `Quantize` to semitones, **glide**
  up to 2 s. Web MIDI notes play the voice too and win while a key is held.
- **Two ADSR envelopes**: the first is the amp envelope. Envelope 2 has its
  own shape and one destination (`Env2 Dest`: filter cutoff, pitch, or
  timbre), and `Env2 Amount` sets how far it reaches.
- **Low-pass filter** with resonance.
- **LFO** to cutoff, pitch or timbre: rate 0.05–20 Hz, depth, five shapes
  (sine/tri/saw/sqr/rnd) and optional **tempo sync** to the core clock in
  divisions from 4 bars to 1/16. Timbre, here and for envelope 2, is the
  oscillator's own control (shape, FM index, fold or wave position); it does
  nothing on a sample.
- **FX**: FX1 and FX2 are generic slots (Off/Overdrive/Flanger/Tremolo/Delay);
  FX3 is the reverb. There is no Filter or Band effect — the voice has its own
  filter.
- **CV matrix** (Setup > CV Matrix): Cutoff, Reso, Env>Cut, Level, Pitch,
  Start, LoopMov, LoopLen. Each takes any CV source with a signed amount, or
  is a `knob` (the source sets the value once it is moved). Start is the
  sample start point, and the timbre on an oscillator; Env>Cut is the Env2
  Amount.
- **Patches**: `Save Patch` writes `PAT_NNN`; the web page can save under a
  name, and load or delete. The patch list shows saved patches first, then
  nine built-in oscillator patches that need no card: BASS, ACID, SQ LEAD,
  PLUCK, PAD, E PIANO, BELL, FM BASS, ZAP.

## Live page

- **Top row**: the source tag (the sample name, `2/5 NAME` in a multisample
  and green while that zone sounds, or `VA` / `FM` / `WT` plus the wave name),
  and the note being played at the right. Under it the patch name, `unsaved`
  until one is saved or loaded.
- **Wave area**: a sample's waveform with its loop edges and a playhead. An
  oscillator shows two cycles of its shape, and a scope of the output while a
  note sounds.
- **Envelope strip**: the amp envelope (`AMP`) beside envelope 2, which is
  named for its destination (`FLT` / `PIT` / `TMB`). It changes to the LFO's
  five cells (sync, div or rate, shape, amt, dest) when the encoder reaches
  them.
- **Four dials** over the knobs: start (or shape / fm idx / fold / wave),
  envelope 2 amount, resonance, cutoff. The encoder skips them.

Turn to move, press to edit, press again to finish; a long press also leaves
an edit, and with nothing in edit goes to Setup. The stops, in order:

1. **Source**. The focused tag is a solid chip and an oscillator's waveform is
   drawn fat. Press and turn to change the source. A second press opens the
   browser for the sample or the wavetable.
2. The amp envelope's A, D, S, R, envelope 2's A, D, S, R, then its
   destination.
3. The five LFO cells.
4. Loop start and loop end (sample only). The top row shows the loop in ms,
   one detent moves an edge about one pixel, and pressing into an edge turns
   the loop on.
5. **Patch name** (bold when focused): press for the patch list.

## Controls

| Control | Function |
|---|---|
| CV1 | 1V/oct pitch (any CV1–CV8 can be picked on the web page) |
| TR1 | Gate: starts the note and both envelopes (TR2 can be picked on the web page) |
| K5 | Sample start point, or the oscillator's timbre |
| K6 / K7 / K8 | Envelope 2 amount / resonance / cutoff |
| Encoder long | Leave an edit; Live ↔ Setup |

K5–K8 are CV matrix defaults and take over when moved. On the web page the
file list can replace the sample set, add a zone, or load a file as the wave.

## Setup

Source; Shape (VA); FM Ratio, FM Index (FM); Fold, Wave Pos, Load Wave
(wavetable); Zone, Load Sample, Add Zone, Clear Zones, Root Note, Fine,
Auto-Tune, Tune on Load (sample); Base Note, Quantize; Loop Mode, Loop Start,
Loop End, Loop Xfade (sample); Attack, Decay, Sustain, Release; Env2 Attack,
Env2 Decay, Env2 Sustain, Env2 Release, Env2 Dest, Env2 Amount; Glide; LFO
Rate, LFO Depth, LFO Dest, LFO Sync, LFO Div, LFO Shape; Level; CV Matrix;
FX1, FX2, FX3 Reverb; Save Patch, Load Patch.

`Zone` picks which zone the per-zone rows (sample, root, fine, loop) edit.
