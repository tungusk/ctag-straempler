# 4Track

**Four-track recorder on the SD card.** Four mono tracks, each its own WAV
file, played together through a small mixer (level, pan, tone, effect send,
mute) while one track, or a stereo pair, records. TR1 runs the tape, TR2
punches in and out, and a loop over whole bars turns it into an overdub
looper.

![4Track live](img/fourtrack-live.png)
![4Track setup](img/fourtrack-setup.png)

## Features

- **Four mono tracks**, 16-bit 44.1 kHz, streamed from the card, so length
  is set by the card and not by memory. 99 **songs**, each with its own four
  files.
- **Record source** (Setup `Record`): `Input L`, `Input R`, `Input L+R`
  (both mixed to mono), `Bounce` (the other tracks as they sound in the mix,
  effects included, to mono) or `Stereo pair` (left onto the odd track and
  right onto the even track of the selected pair, 1+2 or 3+4; if both were
  panned centre they are panned apart).
- **Rec Mode**: `Replace` writes over what is on the track, `Mix` adds to
  it. Recording is in place, with a 3 ms crossfade at punch in and out.
  Input takes are written slightly ahead of the playhead to make up for the
  trip through the output and input.
- **Loop** over whole bars (1, 2, 4, 8, 16 or 32; never shorter than one
  second). Each pass plays what the last one recorded. With **First Take**
  on `Loops`, the first take of an empty song becomes the loop when you
  punch out, rounded to whole bars, and the tape keeps rolling round it.
- **Sync** (on by default): with the [clock](common.md#clock-and-grid)
  locked, a bar is four clock beats, and play, punch in and punch out wait
  for the next beat. Without a clock, or with Sync off, the bar comes from
  the song's `Tempo` row and everything happens at once. Nothing is
  time-stretched.
- **Undo Take** puts back what the last take replaced, and the old track
  lengths. One level, only while stopped, and lost on a song change or a
  Clear Track. A loop's passes count as one take. Very long takes (past
  roughly 12 minutes of replaced audio on one track, half that for a pair)
  cannot be undone.
- **Tape Speed** half / normal / double, plus **Pitch** -12 to +12 %. The
  tape plays and records at that speed, so a part recorded at half speed
  comes back an octave up at normal.
- **Send effects**: each track's Send feeds a tempo-timed echo (1/8 to 1/2
  note) and a reverb.
- **Click** (`Off` / `Record` / `Always`) on the tape's own beats, higher
  on the bar, never recorded. **Count-In** adds one bar of clicks before a
  record from a stop.
- **Mixdown** winds back to the start, switches the loop off and records the
  whole song plus two seconds of tail to a stereo take. The monitored input
  and the click are left out. TR1 ends it early.
- Playback stops by itself one bar past the end of the song, unless it is
  recording or looping.

## Live page

- **Deck**: two reels that turn with the tape, the pack moving from the left
  reel to the right, and a head between them in the transport colour (see
  [Screen conventions](common.md#screen-conventions)). Between the reels:
  the counter (min:sec.tenths); a line with the song number, bar.beat, tempo,
  `CLK` when synced to a locked clock, and the speed or pitch when off
  normal; then the `LOOP` box (start bar + length, or `LOOP OFF`) and the
  record source with `REPL` or `MIX`.
- **Four lanes**: track number, waveform with playhead and loop markers,
  and a level meter. Under each meter are small marks for level, pan, send
  and tone. The lanes show the whole song (at least 8 bars), or just the
  loop while one is on. A recording track is framed red, a waiting one
  amber, a muted one is greyed. While stopped, the selected track's meter
  shows the input in amber for setting a level.
- **Button line and knob strip** as on other machines. The status word at
  the right reads `CLOCK`, `NO CLOCK` or `FREE`, or `LOADING`, `COUNT`,
  `MIXDOWN`, `BAD FILE`, `CARD ERR`, `DROPPED`.

## Controls

| Control | Function |
|---|---|
| TR1 | Tap: play / stop. Hold (0.6 s): back to the start of the loop, or of the song |
| TR2 | Tap: record in / out on the selected track (from a stop the tape rolls too). Hold: loop on / off from the bar under the playhead. With **TR2 Mode** `hold`, it records while the gate is high |
| Encoder turn | Track 1–4, then `LOOP`, then the counter. In wind mode: move the tape a bar at a time |
| Encoder press | On a track: mute. On `LOOP`: loop on / off. On the counter: wind mode on / off |
| Encoder long | Setup |
| K5–K8 | The selected track's Level, Pan, Send, Tone |
| K6, K7 on `LOOP` | Loop start bar, loop length |

Level is unity at 100 and goes up to 127. Tone is flat at noon, a low-pass
to the left and a high-pass to the right. Selecting another track re-arms
the knobs, so the new track keeps its values until a knob moves (see
[Knob takeover](common.md#knob-takeover)). The selected track cannot be
changed during a take.

## Setup

Song, Record, Rec Mode, Loop Bars, First Take (Loops / Runs on), TR2 Mode
(tap / hold), Sync, Tempo (40–240, used when no clock gives one), Monitor
(input heard at the output), Echo (Off, 1/8, 1/8., 1/4, 1/4., 1/2), Echo
Fdbk, Echo Level, Reverb, Rev Level, Tape Speed, Pitch, Click, Count-In,
Mixdown, Clear Track, Undo Take.

Clear Track deletes the selected track's file. Mixdown needs something on
the tape.

## Files

Tracks live in `usr/LOOPS` as `FT<song>_<track>.WAV`, for example
`FT01_3.WAV` for song 1, track 3. They are ordinary mono WAVs, so other
machines can load them. A mono 16-bit 44.1 kHz WAV copied to the card under
a track's name plays and overdubs as that track; any other file under that
name is left untouched and the track shows `BAD FILE`. While a take can be
undone there is also an `FT<song>_U.TMP` beside the tracks.

A Mixdown is saved in `usr/REC` as a stereo `BNC_NNNN.WAV`, like any
[bounce](common.md#broadcast--bounce-any-machine).

## Web card

While 4Track runs the web page shows a **4TRACK** card: Play / Stop, Record,
Home, Loop and Undo take buttons that follow the unit's transport colours;
song number, record source and mode; and per track a select, mute, clear
link and Level, Pan, Send and Tone sliders. It reads the unit when shown,
shortly after an edit, and on its `refresh` link.
