# 4Track: a four-track card recorder

Started 2026-12-27 from Arlo's "thinking about trying to change [the Looper] into a 4-track card recorder",
then his answers the same evening: four-track recording to the card, tempo sync optional; both loops and
long takes, overdubbing, bouncing; four mono tracks with panning, "closer in spirit to what fourtrack
recording is like (on the tape machines of yore)"; a new machine is fine; looping is part of it either way.
Later: "bonus if it has cool reel-to-reel graphics, fx", and to look at the 90s Portastudios.

**State: built as a new machine, "4Track" (`components/machine_fourtrack`), and bench-tested in the simulator
only. The unit was off the network all evening, so it has never been flashed, and nothing has been heard.**
The Looper is untouched and still hidden.

## What it is

Four mono tracks. Each is its own WAV on the card (`usr/LOOPS/FT<song>_<track>.WAV`, songs 01-99), so a
track is as long as the card allows and any other machine's browser can load it. The four play together
through a small mixer; one records at a time.

- **Record** from the line input (left, right, or both mixed) or as a **bounce** of the other tracks as
  they sound (level, tone and effects included, to mono). **Replace** writes over what is on the track;
  **Mix** adds to it (sound on sound). Recording is in place; Undo Take takes the last take back.
- **Stereo pair** (Record > Stereo pair): left onto the odd track and right onto the even track of the
  selected pair (1+2 or 3+4), in one pass. If both were panned centre they are panned apart.
- **Punch** in and out while the tape rolls, with a 3 ms crossfade at both ends. A record from a stop rolls
  the tape with it. With Sync on and a clock, play, punch in and punch out wait for the next beat.
- **Loop** a stretch of whole bars. While it loops, each pass plays what the last one recorded, so Replace
  is "try again until it is right" and Mix is a layered loop. The loop can be laid, moved and resized while
  the tape rolls. Shortest loop: one second.
- **Undo Take** (Setup, last row; `do: undo` over REST; a button on the web card): puts back what the last
  take replaced, and the track's old length. One level, the last take only (a loop's passes are one take),
  only while stopped, gone after a song change or a Clear. A take longer than about 6 minutes cannot be undone.
- **First take** (Setup, default Loops): on an empty song, the first take punched out becomes the loop,
  rounded to whole bars, and the tape rolls on round it, ready for the next track: a looper's way in. Set to
  Runs on, the tape just carries on.
- **Tape speed** (Setup): Half / Normal / Double. It plays and records at that speed, as a tape does, so a
  part recorded at half speed comes back an octave up and twice as fast at normal.
  **Pitch** is the fine control, -12 to +12 %.
- **Tempo**: with Sync on and a clock locked, a bar is four of the clock's beats; otherwise the song's own
  Tempo (Setup) gives the bar. A recording always plays at the speed it was made: nothing is stretched.
- **Mixer**, per track: level, pan, tone (one knob: low-pass to the left of noon, high-pass to the right),
  send (to an echo and a reverb, like a Portastudio's effect send), mute.
- **Click** (off / while recording / always) on the tape's own bars, never recorded. **Count-in**: one bar
  of clicks before a record from a stop.
- **Mixdown** (Setup): winds back and rolls the whole song into a stereo take in `usr/REC` through the
  core's output recorder.
- A plain mono 16-bit 44.1 kHz WAV dropped on the card under a track's name plays and overdubs as that
  track. Anything else under that name is refused and left untouched (BAD FILE).

## Controls

| | |
|---|---|
| TR1 | tap: play / stop. Hold: back to the start (of the loop, if one is on) |
| TR2 | tap: record in / out on the selected track. Hold: loop on / off from the bar under the playhead |
| TR2 Mode hold | (Setup) the take lasts as long as the gate is high: a sequencer's gate punches in and out |
| Encoder turn | track 1-4, then LOOP, then the counter |
| Encoder press | on a track: mute. On LOOP: loop on / off. On the counter: wind mode (turn = a bar at a time) |
| Encoder hold | Setup |
| K5-K8 | the selected track's Level, Pan, Send, Tone |
| K6, K7 on LOOP | where the loop starts (bars across the song), how long it is (1/2/4/8/16/32 bars) |

The knob order follows the module's rule as far as it fits: K5 how it plays (the fader), K6 where (pan;
the loop's place), K7 how much (send; the loop's length), K8 the filter.

Screen: a tape deck across the top (two reels that turn with the tape, the pack moving from the left reel
to the right as the song goes by, the head between them coloured by the transport, the counter with bar
and beat), four lanes with each track's waveform and a meter, then the TR1 / TR2 line and the knob strip.
Stopped, the selected track's meter shows the input in amber, for setting a level. Red only ever means
recording.

## How it works

- One reader task owns the card. It streams all four files into four PSRAM rings in playback order, half a
  second ahead of the playhead, so a loop's wrap is already in the ring and the audio task never seeks.
- The audio task writes what is recorded into a ring with markers at every jump; the reader writes it into
  the track's file before it reads, which is why the next pass of a loop finds it.
- Line-input takes are written 600 frames (13.6 ms) earlier than the playhead: the round trip through the
  output and input. **That figure is a guess and has to be measured on the unit** (record the output back
  into the input: the copy should sit exactly on the original).
- Our own files start their audio at byte 512, so reads and writes are whole card sectors. All of it goes
  through the file descriptor, not stdio, so a 4 KB read is one card command and not dozens.
- Track pictures come from what the reader reads anyway, plus a quiet scan of each track while stopped.

## Checked in the simulator (`~/claude09/hostsim/out/fourtrack_test`, GREEN)

Record from a stop lands every frame where it was heard; the header is right and macOS reads the file;
playback is the file frame for frame through a loop, a loop change while running and loop off (18,881
blocks compared); Replace keeps the last pass and Mix sums every pass; a bounce is track 1 + track 2
exactly; level and pan; start, punch in and punch out on the beat; the count-in; the echo one beat later at
the right level; a plain WAV from elsewhere plays, overdubs and keeps its length; a stereo file is refused
and unchanged; clear; the song comes back after a restart.

Also there: a stereo take lands left and right on a pair, frame for frame; First Take = Loops; a half-speed take holds the mean of each two input frames where they were
heard, double speed plays the file two frames a frame and records each input frame twice; a silent Mix punch
on a rolling tape changes nothing. A read-only review by a second agent found nine things the simulator
cannot show (it runs tasks one at a time); all but one are fixed: stale audio under a punch-in, the reader
never sleeping while a loop change waited, echo settings lost after leaving the machine, card reads through
stdio's small buffer, and four narrow races around song changes and cancelled records. A second review of the later
additions found an array overrun at the top speed, an overflow in the speed interpolation, a way for a take to
start past a file's end, and the record source being read live during a take; all fixed. Left: recording onto
an empty track far into a long song first fills the file with silence up to there (about 20 MB at 4 minutes),
so the amber WAIT can last a while.

Undo costs one more card write per recorded burst (the old audio comes from the audio task, not from the card),
into `usr/LOOPS/FTnn_U.TMP`. That is unmeasured on the unit: if the D counter moves during takes, this is the
first suspect. After an undo the file keeps its longer size on the card; the WAV header carries the true length.

A fourth review asked what the first flash could trip over. Fixed from it: the undo journal was held open after
a take, and with four tracks that filled the card's five open-file slots (`CONFIG_FATFS_FS_LOCK=5`), which would
have made autosave, the file list and Mixdown fail quietly; it is now open only while a take runs or is taken
back. The eight PSRAM streams the audio task walks in step are now placed apart in the PSRAM cache (they were
likely to evict each other on every frame). The click no longer calls `sinf` per frame.

Still true and worth knowing: with four tracks on the card, 4Track holds four of the five open-file slots. One is
left, so Mixdown works, but a file list or an autosave during a take or a Mixdown can fail. Raising
`CONFIG_FATFS_FS_LOCK` to 8 would remove that; it is a build setting for the whole firmware, so it is left for a
decision. And the per-block cost on the real chip is unknown: `auspk` with four tracks, echo and reverb playing is
the first number to read (`tools/bench/fourtrack_bench.py` prints it).

## First run on the unit (12-28)

- The first image would not start 4Track, and Slicer no longer started either: the machine's state was an 18 KB
  static, which left 14.8 KB of internal RAM. The record history is in PSRAM now; 31.5 KB free before a machine
  starts, about 15 KB while 4Track runs.
- `tools/bench/fourtrack_bench.py --host 192.168.3.85`: GREEN. A 20 s take, a loop overdub, a bounce, a
  half-speed take, undo, and four tracks under web traffic: no starved blocks, no dropped record frames, no card
  errors, no restart.
- Blocks per second (1378 is on time) and the audio task's average cost:

  | | aus (us) | blocks/s |
  |---|---|---|
  | four tracks, dry | 265 | 1378.3 |
  | + echo | 360 | 1378.2 |
  | + reverb | 506 | 1378.2 |
  | + echo and reverb | 596 | 1378.3 |
  | + echo, reverb and a Mix take | 738 | 1376.8 |
  | dry, Replace take | 355 | 1378.1 |

  So everything is on time except the heaviest case (all four tracks sending to echo and reverb while
  overdubbing), which runs 0.1 % late: marginal, and where any further cost would show first. Recording costs
  about 90 us, most of it PSRAM streams (record ring, undo ring, the history read).
- Not yet done on the unit: the record latency measurement (needs the output patched to the input), Mixdown, the
  web card in a browser, and everything by ear and hand.

## Not checked: needs the unit

1. That it runs at all on the hardware: the reader's stack, memory (about 1.5 MB of PSRAM with the echo and
   reverb), the audio task's cost.
2. The card under real load: three reads and an in-place write in one task. The 12-27 measurement (two
   stereo reads and a stereo write, 60 s, no starves) says there is room, but seeking back and forth in one
   long file is new. The status line counts starved blocks (S), dropped record frames (D) and card errors (E).
3. The latency figure above.
4. Mixdown: the simulator has no output recorder, so only its steps were exercised.
5. Everything by ear and by hand: the punch fades, the tone knob's range, the echo and reverb levels, the
   reels at the screen's real frame rate.

## Hear and see it without the unit

- `~/claude09/hostsim/out/shots/4track_demo.wav`: 46 s of the simulator's output. A drum loop goes onto track 1
  and becomes a two-bar loop (First Take), track 2 is recorded at half speed and comes back an octave up and
  double time, panned left, then goes into the echo and reverb, then the pitch drops 10 % and returns.
- `~/claude09/hostsim/out/shots/4track_*.png`: the screen recording, in a loop, with the strip marks, during a
  stereo take, Setup, and the web card.
- While a loop is on it fills the lanes edge to edge; with it off the lanes show the whole song (8 bars at least).

## The web card

A 4TRACK card appears on the web page while the machine runs: Play / Stop, Record, Home, Loop, Undo take, song,
record source and mode, and for each track a select, mute, clear and Level / Pan / Send / Tone sliders. It keeps
no state and runs no timer: it reads the unit when shown, 0.8 s after an edit and on its refresh link. Seen only
as a drawing outside a browser so far.

## Left for later, or to decide

- `tools/bench/fourtrack_bench.py` is the first thing to run when the unit is back: a 20 s take, a loop
  overdub, a bounce, a half-speed take and playback under web traffic on a scratch song, reading the starve,
  drop and card-error counters. It runs GREEN against the simulator.

- Tape speed and Pitch are Setup rows; neither is on a knob or a CV yet.
- A web card. The Remote tab's generic settings form works; `{"do":"play"|"rec"|"home"|"loop"|"clear"}`
  through `/remote/params` drives the transport.
- Does it take the Looper's place in the list? The Looper is still in the code, hidden.
- A track cannot be moved or copied to another track, and undo is one level. A bounce is the way round both.
- The sums inside the mixer still hard-clip at full scale before the master's soft limiter: four loud tracks
  at full level will distort. A bounce clips the same way.

## Second day on the unit (12-29)

- **Mixdown did not save, about half the time.** It rolled to the end, then the take's last write timed out on the
  card (sdmmc 0x107, twice, 10 s) and nothing was kept: 6 bad of 11. Plain bounces on 4Track saved every time. The
  difference was how the take ended: `audio_bounce_end()` called `recording_finish()` from inside `process()`, so the
  writer learned of the end on its 100 ms queue timeout; a plain bounce ends through the block counter, after the
  block is pushed, and the writer writes its tail at once. `audio_bounce_end()` now ends through the counter too
  (Groove's bounce uses it as well). After: 12 of 12, then 2 of 2 inside the bench. Why the card minds a late last
  write is not known; same signature as the 12-12 note in `audio_bounce_stop`.
- `"do":"mix"` starts a mixdown over REST (Setup's Mixdown row was the only way); the bench has a mixdown step (6).
- **Open-file limit seen for real:** with four tracks and the undo journal open, autosave could not open
  `AS_4Track.JTM` ("previous kept") twice during the bench. Raised to `CONFIG_FATFS_FS_LOCK=8` on 12-29 (Arlo: yes): bench GREEN, 8 autosaves, none refused, internal RAM unchanged.
- **One unexplained RED bench run:** the run straight after deleting 40 test files and a Slicer round trip showed
  S6265 E138 from its first take. The log was off. Two runs after it (one after another Slicer round trip) were GREEN.
- Slicer starts on this image (iram 11 KB free while it runs). Screenshots under traffic return now (9 of 9).
- Blocks/s re-measured, same as 12-28: dry 1378.3, echo + reverb 1378.0, echo + reverb + Mix take 1377.9.
- The counters S/D/E in `v1` carry across songs until the machine restarts: a bench run after a bad one reads stale.
- **Web card in a real browser (Chrome):** transport, track select, mute, pan, send, source and mode all reach the
  unit. Not tried: level and tone sliders, the song field, the clear links. The transport buttons now follow the
  unit from the status line the page already reads (green playing, blue stopped, red recording, amber waiting);
  before, Play was always green and Record always red. The page takes about 10 s to show its first status.
- **A song that read as empty and was not:** after the browser session song 1 came back as L0/0/0/0 twice, and
  `/files/raw` could not open `FT01_1` either. The file was whole (seen from another song after a restart: 2,660,624
  bytes) and loads again. So something held it open, or the open was refused, until the restart; not reproduced by
  replaying the same transport steps over REST. `open_song` now reports a file that is there but will not open
  (track marked bad, E counts, a log line with the errno) instead of showing an empty track. Note for reading
  `/files/raw`: a track file the machine has open answers 404.
