# Deck + DoubleDecker review, 2026-12-19

Four readers (Deck engine, DoubleDecker engine, both screens, playability) plus a timing bench.
Nothing in the firmware has been changed yet. Status of each item: **measured** (the bench shows it),
**read** (I checked the code myself), **reported** (a reader's claim, not yet checked).

Benches, in `~/claude09/hostsim`:
- `deck_regress/run.sh`: three Deck renders, one DoubleDecker render, the loop-knob test. Reference taken before any change.
- `out/deck_time_test <scratch card>`: writes click tracks of known tempo and first beat, then measures analysis,
  clock lock and loops in milliseconds. RED today (16 fails), see Timing.

## Timing (measured)

Lock itself is tight: once settled, the clicks sit within 0.15 to 0.3 ms (sd) of where the Deck aims them, on the
internal clock and on a jittery jack clock, at 100, 104.5, 120, 126 and 131 bpm, through loops, loop resizes, window
moves and four end-of-track wraps. No dropped or doubled beats in any of those.

What is not on time:

- **T1. The beat lands on a clock PULSE, not on the clock's BEAT.** The lock compares phase inside one pulse (4 a beat by
  default), and TR1 starts at once, so the track's beat settles on whichever sixteenth is nearest. Measured offsets
  from the bench's beat: +117.7 ms at 120 (a pulse is 125 ms), +143 ms at 100 (150), +222 ms at 131 (two pulses),
  -7 ms at 126 (landed on the beat by luck). Tape counts the core's pulses and lands on the beat; Deck does not.
  DoubleDecker starts on a bar edge from its own pulse count (not yet measured).
- **T2. A beat's length is cut to whole samples** (`(uint32_t)(60 * 44100 / bpm)`, 66 places across both engines). read +
  measured: the 97.3 bpm track drifts +0.56 ms a minute against the clock while reading as locked; at 128 bpm it
  would be about 2.5 ms a minute, and it never stops growing. The end-of-track wrap and every loop length carry the
  same error. 120 bpm is exact, which is why it never showed on the test tracks.
- **T3. The analysed grid is early**: -1.6, -5.3, -1.7, -4.1, -0.1 ms on five click tracks. Tempo itself is within
  20 ppm (about 1 ms a minute) on all but one.
- **T4. 174 bpm is found as 87.** Half/double is a choice (Feel covers it in Deck); DoubleDecker has no Feel.
- **T5. A fixed 7 ms lead** is applied to the lock (the clicks arrive 6.5 to 7.3 ms early in the simulator). It was
  tuned on the real unit against the output latency, using analysed tracks, so it has T3's bias folded in. It needs
  one Scarlett measurement after T2 and T3 are fixed.
- After a loop release the first beat is 16 ms out, then back. After a tempo step (120 to 126) it is within 5 ms
  for a few seconds and settled by 10 s.

## Bugs

### Deck engine
- D2 (read) `deck_seek_beats` clears the loop before reading the position: a scrub out of a loop jumps to a wrong place. `deck.c:409`
- D3 (reported) a seek can be unmuted by a reader pass already in flight: old audio, then a restart with no buffer. `deck.c:262`
- D4 (reported) a second window move before the first commits loses the first: wrong position, a phase kick. `deck.c:618`
- D5, D6 (read) per-sample 64-bit modulo in the default mode, and a double accumulator per sample. `deck.c:79, 1092`
- D7 (reported) loop remap reads the fill frontier without the lock the reader commits under. `deck.c:622`
- D8 (reported, unsure) an engage can leave a chunk that crosses the window end.
- D10 (reported, unsure) reader task stack 4096: measure.
- D12 (reported) a seek request made with no file open is applied to the next track.
- D13 (reported) a loop engaged near the end of the file shrinks the SAVED loop length.
- D9 counter wrap after about 27 h: left.

### DoubleDecker engine
- X1 (reported) the same remap race as D7, three scenarios. `dualdeck.c:525`
- X2 (reported) releasing a loop right after a window move leaves a skip. `dualdeck.c:615`
- X3 (reported) double accumulator per sample, two decks.
- X4, X5 (reported) pulses counted from the detector's ring count, with a static never reset on start: a phantom
  pulse shifts the bar phase of quantised starts. `clock_core_edge()` / `clock_core_pulses()` exist for this. `dualdeck.c:952`
- X6 (reported) the two decks' sum is hard-clipped: no headroom at the middle of the fader.
- X7 (reported, unsure) an old CV map's "off" loads as CV8.
- X8 (reported) loading an empty name leaves the deck "loading" for good and stalls analysis.

### Screens
- M1 Deck's track length label shows the previous track's length after a load.
- M2 Deck's BPM row edit is dropped by the next Feel press or reload; an active loop keeps its old length.
- M3 Deck's Grid Nudge row has no upper limit and its readout overflows past 97 s.
- M4 Deck's queued auto-analysis only runs on the Live and Setup pages.
- M5 Deck shows "x2" from a stale value with Sync off.
- M6 DoubleDecker's hint line is wrong for its default knob mode, goes stale, and is probably wider than the screen.
- M7, M8, M9 DoubleDecker: side-by-side info text likely overflows its tile; a knob sweep repaints a whole tile every
  tick; every encoder detent repaints the whole screen.
- M10 both: coming back from the CV Matrix lands on Setup row 0.
- M11 the same track plays at different tempos in the two machines (Deck honours the saved Feel, DoubleDecker does not).
(all reported)

## Playability
1. Neither screen says what TR1, TR2 or the knobs do right now. Deck's hint omits hold-restart, momentary loop and
   the both-trigger resync; DoubleDecker's never mentions the triggers.
2. Knob pick-up is silent. Deck's K5 / K8 do nothing until a loop is on, with no cue.
3. DoubleDecker: one bumped encoder click moves TR1, TR2 and the knobs to the other deck.
4. Deck: a short press opens the browser while playing, and picking a track stops the music with no way back.
5. A track with no tempo refuses the loop with no message; a failed analysis shows only in Setup.
6. DoubleDecker cannot fix a wrong tempo octave and ignores Deck's saved Feel.
7. DoubleDecker's Setup "Loop Len" and the loop-length knob are two memories of one thing.
8. TR1 differs: Deck = play / pause at once, hold = restart. DoubleDecker = start on the bar, hold = stop on the bar.
9. No per-deck level in DoubleDecker.
10. Deck Setup has four half/double layers (Feel, Clk Scale, K7 speed, the clock's own setting) and three things called loop.

## Merge: feasible

DoubleDecker's per-deck engine is a copy of Deck's made to work on a `dd_deck_t`: the same streamed mapping, loop
remap, seam crossfade and lock, with the same constants. Both use TR1 for transport, TR2 for loop, K5 window,
K6 filter, K8 length. One engine with one or two decks is a matter of carrying Deck's extras onto the per-deck struct
(Feel, clock scale, half/double speed, free speed with Sync off, Loop Freeze, scrub and nudge, manual Analyze, BPM
and grid edit) and giving one-deck mode Deck's screen and K7 = speed, two-deck mode the fader on K7.

Memory: one deck = one 8 s ring (1.4 MB); two = two 6 s rings (2.1 MB). The mode switch reallocates, so it is a Setup
row that restarts the machine, not a live toggle.

Order proposed: merge first, then fix the engine bugs and T1 / T2 once in the one engine, then the screens and the
button line. Fixing both copies first would be done twice.

## Decisions wanted (Arlo)
1. TR1: Deck's (tap = play / pause at once, hold = restart) or DoubleDecker's (tap = start on the bar, hold = stop on the bar)?
2. T1: should a start, and the lock, land the track's beat on the clock's beat (counted from the core's pulses, as Tape does)?
3. Name of the merged machine, and whether "Deck" and "DoubleDecker" both stay in the machine list as two entries of one engine.
4. Two-deck mode: K7 is the fader, so half/double speed moves to a per-deck Setup row (Feel). OK?

## Status, 2026-12-19 evening: merged, timed, flashed

Arlo: "go with your recommendations on all four, start the merge." Done in that order.

**One engine.** `components/machine_dualdeck` runs both machine entries: "Deck" (one deck) and "DoubleDecker" (two).
`components/machine_deck` is out of the build (`EXCLUDE_COMPONENTS`), code kept. One deck: K7 is Speed (x0.5 / x1 / x2
while synced, free with Sync off), the encoder nudges the phase (locked) or scrubs a bar (not locked), and Setup has
Track, Sync, Loop Release, Track Loop, Feel, BPM, Grid Nudge, Analyze, Auto BPM. Two decks: as before, plus Feel per deck,
Loop Release, Track Loop and the BPM / Grid / Analyze rows for the selected deck. TR1 in both: tap = start on the bar,
hold = stop on the bar. Dropped: Clk Scale (the clock's own setting and Feel cover it). Deck's old saved state loads its
track; its old CV map does not (different slots), so the knob defaults apply.

**Timing** (`deck_time_test`, simulator, GREEN; figures against the module's aim point, see T5):
- T1 done. The lock is counted in beats from the core clock's pulse count. Settled offset -0.3 ms (sd 0.1) at clock
  120 / 126 / 100 / 104.5 / 131 and after a 120 -> 126 step; it was +117, +143, -7, +222 ms depending on the tempo.
- T2 done. The beat length stays fractional everywhere; loop and wrap positions are rounded from it.
- T3 done. The analysis goes back to the audio around 48 beats and fits grid and tempo: tempo within 1 ppm, grid
  within 0.2 ms on the five click tracks (was up to 19 ppm and 5.3 ms).
- T4 done. Feel (x0.5 / x1 / x2) per deck in both machines; the bench accepts a half-tempo find and says so.
- Loops: engage, shrink to 1/2 beat, grow to 64, move, release and four track wraps all stay within 0.5 ms, no silent
  or doubled beat. Fixed on the way: a resize forgot how many passes a short window had made (could come back half a
  beat off); a resize still waiting at the reader bent the pitch; the seam fade ate the attack at the loop start (it
  now sits before the wrap); back from a scrub or a catch-up release the cursor steps onto the beat.
- Two decks at different tempos: both within 0.6 ms.
- **T5 done 12-21.** Measured on the unit with a 120 BPM clock played from the Scarlett into CV8 (the Scarlett's own
  leak into its inputs is the time reference, no loopback cable): at the old 6.8 ms lead the click landed 5.9 ms
  late (64 beats, sd 0.09 ms), matching the output buffer's growth from 2.9 to 8.7 ms on 07-27. Lead raised to
  12.7 ms; re-measured -0.3 ms (64 beats, sd 0.24 ms). The Scarlett's output knob must be at full for CV8 to see
  the clock (the input needs a 900-count step; at 75 % it gets about 800).
- **Loop release, measured on the unit 12-21.** Loop on and looping: within 0.35 ms of the clock. After a release
  the beats were 5 to 10 ms early for about a bar (the simulator's card read is instant, so it never showed): the
  lock loop kept integrating while the cursor stood still during the catch-up seek. It now idles during a seek;
  re-measured within 0.5 ms from the first beat after the release. The beat that falls inside the release's
  duck can lose its attack; that is the duck, not timing.

**Bugs**: D2 fixed (scrub reads the position first). D3 fixed (a refill in flight no longer unmutes a waiting seek).
D4, D12, D13 do not exist in this engine. X1 fixed (remap under the reader's commit lock). X2 fixed. X3 / D6 fixed
(32.32 fixed-point cursor: two decks 447 -> 302 us a block on the unit). X4, X5 fixed (core pulse count; the bar edge
was also one pulse late). X6: the two-deck sum is soft-clipped while both decks sound. X7: the pre-matrix CV map keys
are no longer read. X8 fixed. D10 measured: the reader has 1920 bytes of its 4096 free. Not checked: D8. Left: D9.

**Screens**: one line for TR1 / TR2 on every layout (START / STARTS ON BAR / RESTART + hold STOP / STOPS ON BAR;
LOOP n / LOOP n ON / NO GRID / FINDING BEAT n%; LOCK / NO CLOCK / FREE / HALF / DOUBLE). Knob strip (K5..K8: job, value,
and a tick where a knob has not caught its value) under the one deck and under the side-by-side tiles; the stacked
two-deck layout has no room for it. One deck: taller bar, no number badge. M2 (BPM and grid edits are written to the
sidecar once they rest), M3 (grid nudge stays inside one beat, 2 ms steps), M6, M7, M8, M9 (a focus change repaints the
two decks, not the screen), M10 (back from CV Matrix / the browser lands on the row that opened it), M11 fixed.
The loop-length knob and the Setup row are one value now.

**On the unit** (.85): Deck 266 us a block, DoubleDecker 302 us, 1378.2 blocks a second, locked, no starves, no reboot.
Not heard. Not done: playability 3 (a bumped encoder moves the selection) and 9 (per-deck level).
