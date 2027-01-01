# Tracker

**Module player** (MOD/XM/S3M/IT and more via libxmp) with live performance
controls — play classic tracker modules, watch the pattern scroll by, loop
and scrub them in sync with your rack, and play one channel's instrument
yourself over the song.

![Tracker live](img/tracker-live.png)
![Tracker setup](img/tracker-setup.png)

## Features

- Full libxmp playback of module files in `usr/TRACKER`: `.MOD .XM .IT .S3M
  .669 .MTM .OKT .ULT .FAR .MED .DBM .AMF .PTM .STM .DMF .GDM .IMF .LIQ`, up
  to **2 MB** each (a bigger file fails with "too big"). Upload from the web
  page (file name up to 31 characters with its extension) or copy to the
  card (up to 39). A module starts playing as soon as it has loaded, and the
  last one is reloaded when you come back.
- **Sequence loop** (KO-II grammar) — TR2 loops a window of rows starting
  where the song is, from 1 to 1024 steps, across pattern boundaries. Loop
  jumps move the *cursor*, not the voices, so notes **ring across the
  seam**. **Loop Pos** moves the window anywhere in the song once the knob is
  turned; **Loop Len** sets its length. Below one step the length knob
  becomes a **retrig** (1/2 to 1/16 of a step) that stutters the head of the
  row at the loop position.
- On loop release the song carries on where it would have been, or, with
  **Loop Freeze** on, continues from the loop.
- **Play over**: knob 5 picks a channel (fully left = off). While one is
  picked, TR1 is a trigger that plays the instrument that channel last
  played, at the note it last played, transposed up by CV1 at 1 V/oct in
  semitones. The channel is muted in the song for as long as your voice
  sounds. A looped sample sounds while TR1 is held; one without a loop plays
  out. The voice is mono. Stereo and synth (AdLib) samples are skipped.
- **Recording into a MOD**: play over with the notes kept. It works on a
  plain 4-channel `.MOD` only; other modules can be played over but not
  edited. With a channel picked and the song playing, a TR2 tap punches in
  and out, and each TR1 note is written to the nearest row with the pitch and
  sample it was played with. The first pass of a take replaces what the
  channel held (the channel is silent for that pass); once the playhead is
  back at the row where you punched in, later passes only add, and a note
  played onto a row that has one takes its place. Holding TR2 (a quarter of a
  second) erases the channel's notes as the playhead passes them, for as
  long as it is held. Stopping the song or picking another channel punches
  out. In a take the pitch is folded into the MOD's three octaves (C-1 to
  B-3), and letting go of a looped sample writes a volume-0 (`==`) on that
  row if it holds no note. Other channels are never changed, and an effect
  that steers the song (position jump, pattern break, speed / tempo, pattern
  loop, pattern delay) stays in its cell. A pattern used at several places in
  the song changes in all of them.
- **Recorder items**: while a channel is picked on an editable MOD, five
  items take the place of the module type in the header, on the encoder:
  `PLAY` / `STOP`; `UNDO` (one step back, and pressed again, forward; a step
  is a take, an erase hold outside a take, or a Clear); `CLEAR` (empties the
  picked channel inside the loop, or in the sounding pattern with no loop);
  `SMP` (press, turn to step through the samples that hold sound or back to
  the channel's own, press again to let go; with a sample picked, 0 V on CV1
  is C-1); `SAVE`. The first save after a load writes a new file next to the
  original (`NAME_01.MOD`, the next free number); later saves write that
  file. The original is never written. Unsaved edits show as a dot after the
  title, and the module browser asks once before loading over them.
- **DJ filter**: low-pass to the left of noon, high-pass to the right,
  bypassed at noon. The knob picks up only when it reaches the value in use,
  so it never jumps. Resonance is a Setup row.
- **Speed**: a Setup row (half / x1 / double) and a CV matrix destination,
  not on a knob by default. From a CV it is free, 0.5x to 2x around a flat
  spot at noon; following a locked clock it snaps to half, straight or
  double.
- **Pattern scrub** from the encoder; the jump waits for the next 16-row
  boundary and keeps the row position. A scrub ends a running loop.
- **External sync**: with Sync on and the clock locked, the module follows
  the clock's tempo and phase; otherwise it runs at its own tempo. While
  synced, the loop length snaps to whole beats, the loop position sits on a
  beat grid, and the encoder nudges by whole clock pulses instead of
  scrubbing.
- Amiga or Clean output sound.

## Live page

- **Header and status**: module type and channel count at the top right
  (the recorder items stand there while a channel is picked on an editable
  MOD), the title in large type, then a status line with the position in the
  order list, the loop start while looping, and the tempo (`EXT` when
  following the clock). The recorder's messages (`SAVED`, `UNDO`,
  `CLEARED`…) show at the start of the status line for a moment.
- **Pattern scroll**, classic tracker style: one column per channel, nine
  rows, the sounding row on a band in the middle with a mark at the right
  edge. Each cell shows the note (`C-4`), `==` for a key-off or `...` for
  nothing; with six channels or fewer the instrument number follows in that
  instrument's colour. The channel picked for play over has a faint blue
  column, red while it is being recorded or erased.
- **Song map**, in the sounding row: the row's width is the song's length.
  A white line is the playhead, and a box behind the notes is the loop
  window, green while playing and blue when stopped; with no loop on, a
  fainter box shows where TR2 would put one.
- Modules with more than 13 channels show coloured blocks instead of text,
  24 rows deep (up to 32 channels), without the song map.
- **Button line**: what TR1 and TR2 do now (`PLAY` / `STOP`, or `TRIG n`
  with a channel picked; `LOOP n` or `RETRIG 1/n`, highlighted while the loop
  is on; on an editable MOD with a channel picked, `REC`, red while punched
  in, or `ERASE`) and the clock state (`FREE`, `LOCK`, `NO CLOCK`).
- **Knob strip**: the four knobs by their current jobs and values.
- With **Info Text** on, the module's sample / instrument names take the
  scroll's place (composers often leave a message there); knob 7 scrolls the
  list when not looping.

## Controls

| Control | Function |
|---|---|
| TR1 | Tap = play/pause, hold (0.6 s) = restart from the top. With a channel picked on knob 5: trigger that channel's instrument |
| TR2 | Press = loop on/off; hold = loop only while held. With a channel picked on an editable MOD: tap = punch in / out (while playing), hold = erase |
| CV1 | Play over pitch (1 V/oct) |
| Knob 5 | Play over channel (fully left = off) |
| Knob 6 | Loop position |
| Knob 7 | Loop length / retrig |
| Knob 8 | DJ filter |
| Encoder turn | Scrub patterns (nudge when synced and playing). With the recorder items up: walk them |
| Encoder press | Module browser. With a channel picked on knob 5: play / stop, or the selected recorder item |
| Encoder long | Live ↔ Setup |

The knob jobs are the CV matrix defaults (Setup > CV Matrix: Loop Pos,
Filter, Loop Len, Reso, Speed, Channel) and can be moved to any CV source;
Reso and Speed start unassigned. The knob that is the clock input is left
alone.

## Setup

Module, Loop (repeat the song at its end), Sound (Amiga/Clean), Sync,
Clock Src, Clock (pulses per beat), Info Text, Loop Freeze, Resonance,
Speed (half / x1 / double; shows the CV when the matrix holds it), CV Matrix,
New From This, Add Pattern, Copy Pattern, Revert. Clock Src and Clock edit
the module-wide clock.

The last four are the recorder's and read `MOD only` on a module that cannot
be edited. **New From This** keeps the samples and leaves one empty pattern
(its next save makes a new file). **Add Pattern** puts an empty pattern at
the end of the song, **Copy Pattern** a copy of the sounding one; a module
with 100 patterns or 128 positions takes no more. **Revert** reloads the
file from the card, dropping unsaved edits. New From This, Add Pattern and
Copy Pattern drop the undo step.
