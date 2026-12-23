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
- **DJ filter**: low-pass to the left of noon, high-pass to the right,
  bypassed at noon. The knob picks up only when it reaches the value in use,
  so it never jumps. Resonance is a Setup row.
- **Speed** (a CV matrix destination, not on a knob by default): free, 0.5x
  to 2x around a flat spot at noon; following a locked clock it snaps to
  half, straight or double.
- **Pattern scrub** from the encoder; the jump waits for the next 16-row
  boundary and keeps the row position. A scrub ends a running loop.
- **External sync**: with Sync on and the clock locked, the module follows
  the clock's tempo and phase; otherwise it runs at its own tempo. While
  synced, the loop length snaps to whole beats, the loop position sits on a
  beat grid, and the encoder nudges by whole clock pulses instead of
  scrubbing.
- Amiga or Clean output sound.

## Live page

- **Header and status**: module type and channel count at the top right,
  the title in large type, then a status line with the position in the
  order list, the loop start while looping, and the tempo (`EXT` when
  following the clock).
- **Song map**: the order list as a bar of blocks, one per order, as wide as
  its rows and shaded by pattern so a repeated pattern looks the same each
  time. Green while playing, blue when stopped, with a white playhead. While
  looping, everything outside the loop window goes dim.
- **Pattern scroll**, classic tracker style: one column per channel, the
  sounding row on a band in the middle with a mark at the right edge. Each
  cell shows the note (`C-4`), `==` for a key-off or `...` for nothing; with
  six channels or fewer the instrument number follows in that instrument's
  colour. Modules with more than 13 channels show coloured blocks instead of
  text, 22 rows deep (up to 32 channels). Rows inside the loop are tinted
  green, and the channel picked for play over has a faint blue column.
- **Button line**: what TR1 and TR2 do now (`PLAY` / `STOP`, or `TRIG n`
  with a channel picked; `LOOP n` or `RETRIG 1/n`, highlighted while the loop
  is on) and the clock state (`FREE`, `LOCK`, `NO CLOCK`).
- **Knob strip**: the four knobs by their current jobs and values.
- With **Info Text** on, the module's sample / instrument names take the
  scroll's place (composers often leave a message there); knob 7 scrolls the
  list when not looping.

## Controls

| Control | Function |
|---|---|
| TR1 | Tap = play/pause, hold (0.6 s) = restart from the top. With a channel picked on knob 5: trigger that channel's instrument |
| TR2 | Press = loop on/off; hold = loop only while held |
| CV1 | Play over pitch (1 V/oct) |
| Knob 5 | Play over channel (fully left = off) |
| Knob 6 | Loop position |
| Knob 7 | Loop length / retrig |
| Knob 8 | DJ filter |
| Encoder turn | Scrub patterns (nudge when synced and playing) |
| Encoder press | Module browser. With a channel picked on knob 5: play / stop |
| Encoder long | Live ↔ Setup |

The knob jobs are the CV matrix defaults (Setup > CV Matrix: Loop Pos,
Filter, Loop Len, Reso, Speed, Channel) and can be moved to any CV source;
Reso and Speed start unassigned. The knob that is the clock input is left
alone.

## Setup

Module, Loop (repeat the song at its end), Sound (Amiga/Clean), Sync,
Clock Src, Clock (pulses per beat), Info Text, Loop Freeze, Resonance,
CV Matrix. Clock Src and Clock edit the module-wide clock.
