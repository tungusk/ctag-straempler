# Groove review, 2026-12-19

Code review + functional review of the Groove machine (machine_groove, the drum and 303 engines in
machine_beats / machine_acid as Groove hosts them, and the web card). Vendored x0x / grids code not
reviewed. Five readers (four on code, one on playability); every finding below was then read against
the code by me. "(checked)" = I confirmed it in the source. Nothing here was heard or bench-timed.

Regression set made first: `~/claude09/hostsim/groove_regress/run.sh` (eight renders, md5 reference).

## Refuted or left alone on purpose
- "Take `MACHINE_HOT` off `bt_engine_block` / `ac_engine_block` to free 9 KB of IRAM": NO. Putting
  them there is what solved the underruns on 12-14 (measured, see memory). Stays.
- Diagnostics keys in `preset_save` (`tus wst rush blk ...`): house practice (Tape does the same);
  they cost a few hundred bytes in AUTOSAVE.JSN. Left.
- The arranger's choices being a hash of (track, section, bar) and so the same every cold start: by
  design (a restart comes back where it left).
- The three control-rate gates (groove / beats / acid) landing on the same block: true, but the
  measured 16-block average is what the output buffer cares about. Left; cheap to stagger if a
  profile ever shows the fourth block over.
- `mst_want`, `gv.peak`, `ac.regen`, `pot_dirty` lost updates between tasks: real in principle,
  windows of a few instructions, worst case one edit or one press does nothing. Left.

## Bugs

### State and lifecycle
- **G1 (checked)** groove.c:590. A post of `alvl` alone also sets 303 B's level (the old-preset
  migration runs on every partial post).
- **G2 (checked)** groove.c:146-474, beats.c:262-330, acid.c:78-351. Function statics outlive a
  machine switch: `s_rt` gives a phantom restart on the first block, the trigger `prev` is stale if
  TR2 was held at the switch, the shed guard's hold and the knob medians carry over.
- **G3 (checked)** groove.c:112. Leaving Groove while Record is armed or running leaves the card
  take running with nobody to end it; SFX not stopped either.
- **G4 (checked)** groove.c:344. A clock that is already locked when Groove is selected never starts
  it (the rule only acts on a change it has seen).
- **G5 (checked)** acid.c:42-55. `acid_start` returns on a failed allocation without freeing what it
  already took; the next start zeroes the pointers.
- **G6 (checked)** groove_pat.c:517-538. Home track restore: the generator settings are cast from
  doubles with no range check (root / scale index tables in tb3po), and `track` is only restored
  inside the `home` block, so a save in track 4 or 8 comes back as track 0.
- **G7 (checked)** groove.c:605. `mst` values taken unclamped.

### Pattern operations
- **P1 (checked)** groove_pat.c:311, 387; groove_menu.c:115; groove.c:608-621. Paste, Clear, New
  Beat and a bank load from the UI task rewrite the grids and both lines while the audio task is
  sequencing them. They belong at the top of an audio block, as the bar-line swaps already are.
- **P2 (checked)** groove_beat.c:63. New Beat writes five rows of the playing kit only: the last
  beat's toms / rim / percussion keep playing under a "Random" beat, and the other kit keeps the old
  beat (a bank beat writes every row of both kits).
- **P3 (checked)** groove_menu.c:115 and paste / clear. The beat name in the header goes stale (New
  Beat from the hub, Paste, Clear leave the old bank name up).
- **P4 (checked)** groove_pat.c:77 vs 311. Paste during a peak: the pasted 303 is turned back into
  the old pad when the peak ends (`s_dual_was` not cleared).
- **P5 (checked)** groove_pat.c:103-127. A pattern picked by hand while stopped does not restart the
  section count.
- **P6** groove_pat.c:499. A whole-preset load while playing copies all eight slots under the audio
  task's bar-line swap. Rare (a preset recall mid-bar-line); left, noted.
- **P7 (checked)** groove_pat.c:420. Stale comment on the legacy slot lengths.

### Engines
- **E1 (checked)** beats.c:284. The drum page's knob median only runs while the drums own the knobs,
  so on arriving at the drum page it climbs from stale readings and CATCH can pick a pot up and
  jump it.
- **E2 (checked)** beats.c:315. A CV offset stays on a drum pot when its destination is released
  or the kit changes (the engine value is never put back to the pot).
- **E3** beats.c:256, 385. Kit switch / part off freezes ringing voices and resumes them mid-decay
  later. Audible only as a cut tail; fix = reset the idle kit's voices. Not done (touches vendored
  voice state): listen first.
- **E4** acid.c:244, 291. Pad <-> Glass changes waveform on ringing notes with no crossfade, and the
  waveform flag lags the engine change by up to three blocks. Listen first.

### Screen, SFX, web
- **M1 (checked)** groove_menu.c:239. Mixer peak-hold tick sticks after its first decay.
- **M2 (checked)** groove_menu.c:380. Hub strip repainted every slow tick, colours left changed.
- **M3 (checked)** groove_menu.c:339. DJ Filter steps by 3 with a clamp: once it has touched an end
  it can never land on 64 = off again.
- **M4 (checked)** setup row type: Arrange only ever gives OFF > 32 > 64 from the panel; 8 and 16
  bars are unreachable.
- **S1 (checked)** groove_sfx.c:166. The echo tail counts quarter-rate frames down at full rate: at
  high SFX echo feedback the tail is chopped at about -12 dB, and the residue replays with the next
  sound.
- **W1 (checked)** index.html:3536-3549. The web card posts its own copy of all five levels on any
  fader move and both kits' whole grids on any cell click, overwriting what the panel, the knobs or
  the arranger changed since the card was read.
- **W2 (checked)** index.html:3575. Web Swing shows the raw 0..100 where the panel shows 50..75 %.
- **W3** index.html:3499-3501, 3584, 3633. Dead timer variable, stale comment, a doubled read after
  New Beat.

## Functional review (what a player meets)

Fixed as plain defects in this pass: see the status section. The rest are decisions for Arlo:

- **F1 Cold start with no clock is silent.** Clock source defaults to the CV4 jack; Groove shows
  "no clock" and the row to change it is the last of 35. There is no tempo row in Groove at all.
- **F2 The hub is 35 flat rows.** Navigation, performance, arranger options, pattern tools and system
  rows in one list; Kit / Swing / Run / Clock Src repeated in Drum Setup; Swing / Run in Acid Setup
  do nothing in Groove.
- **F3 The stashed loop player owns eight hub rows** (Drums From, Loop 1-4, Loop Play, Arrange Loops).
- **F4 Arranger options look live while Arrange is off** (Drum FX Mid, SFX on, Next Tracks on).
  "Drum FX" also collides with the FX1/FX2 rack's name.
- **F5 Next Tracks ON by default rewrites the player's work every time round** (swing, beat, both
  lines' generator settings, all eight slots).
- **F6 Stepping to an unused pattern loads an unrelated bank beat**, so Chain 1-4 on a fresh unit is
  four genres, a bar each; "Song From This" exists to undo that.
- **F7 The screens do not show what the arranger is doing**: rested rows and lanes stay lit; the tag
  "T2 P3 5/16" is the only clue.
- **F8 Two CV matrices onto the same 303 pots** (Groove's by line, Acid's by selected / other).
- **F9 Acid page**: a pad lane has three invisible cursor stops; pressing a line's name writes a new
  line with no undo.
- **F10 Master page**: Comp and DJ Filter macros read OFF after every restart whatever the detail
  rows hold; ten detail rows.
- **F11 Line B defaults to a muted 303** while the arranger's scenes are written for A = 303, B = pad.
- **F12 Mixer**: six faders, four knobs that skip two of them; Pump is drawn as a level.
- **F13 Level is set in four stacked places** per part.
- **F14 Wording**: Beats / Drums, Acid / 303 / Line, pattern / section / song / record / track.
- **F15 Clear Pattern, Clear Track, Song From This fire on one press** with no way back.
- **F16 Knob Wander OFF still moves the cutoff** under Arrange (a separate 16-bar LFO).
- **F17 Knob takeover differs by page** (drums and mixer wait for the knob to cross; 303 jumps).
- **F18 Beat Density** does nothing until the next New Beat.
- **F19 The `tune` object**: 13 engineering numbers saved in every preset.

## Status, 2026-12-19 night

Fixed, built, flashed to .85, pushed. Checked: `groove_regress/run.sh` (nine renders; with the old
New Beat body put back every render matched the old reference, so the only audible change is P2),
the live simulator (Arrange row both ways, cell / new beat / clear / single-fader posts, Drum Setup
title and way back), and two minutes of Groove on the unit with the arranger running through a track
change: 1378.2 blocks/s, no new underruns, worst 16-block stretch 559 us, no reboot. Not heard.

- G1 G3 G4 G5 G6 G7; G2 for Groove's own statics (the engines' own function statics are left: benign).
- P1 (paste, clear, new beat and bank loads are asked for by the UI and done by the audio task at
  the top of a block: `gv.op`, `gv.bank_ask`), P2 (a new beat is every row of both kits), P3, P4, P5, P7.
- E1, E2. E3 and E4 left to listen for.
- M1 M2 M3 M4, S1.
- W1 (a fader posts its one key; a cell click posts `{"cell":[row,step,accent]}` and the unit
  toggles that cell of the pattern playing), W2, W3.
- From the functional review, as plain defects: a pad lane's three hidden cursor stops are skipped;
  Drum Setup / Acid Setup go back to the Groove hub (and "Beats Setup" reads "Drum Setup" in Groove);
  the input map names TR1 / TR2 as they behave; dead `loop_want`, `mod303`; stale comments.

Open: P6, E3, E4, and F1-F19 (Arlo's decisions).

## Status, 2026-12-19 late: playability pass (Arlo: "do them all, smaller ones on your judgement")

Done, flashed to .85, renders re-referenced (`groove_regress/run.sh`):

- **Button line** on the drum grid, the 303 page and the mixer: what TR1 and TR2 do now, coloured by state
  (START / RESTART / NO CLOCK, hold STOP; NEW BEAT / NEW LINE A|B / -), and the recorder (REC ARMED / REC n / REC ENDS).
  One small-font line; the drum rows are 15 px (16) and the 303 lanes 76 px (82) to make room.
- **Hub 35 rows -> 18**, Clock and Tempo on top; `Arrange >` (5 rows) and `Pattern Tools >` (5 rows) are pages of
  their own. The jump rows to the grid / line / mixer are gone (long press walks them). The loop player's rows are
  hidden behind `GV_LOOP_UI 0` in `groove_menu.c`.
- **Drum Setup / Line Setup when hosted**: no Kit, Level, Swing, Run, Clock (drums) or Swing, Run, Clock, Volume
  (lines); a pot's row carries the pot's name; a track or voice lists only the rows it uses.
- **Defaults**: New Track Each Round (was Next Tracks) OFF, Arrange Loops OFF, line B = pad on four chords, on.
  Saved state on a card keeps what it had.
- **An unused pattern starts as a copy** of what is playing. The Song From This row is gone (the web key remains).
- **Arranger shown**: section name in the tag ("Break 3/16"), rested drum rows and 303 lanes dimmed ("rst").
- **Clear Pattern and Clear Track are press-twice.**
- Wording: "Chord Length n bars" (was Pad Speed 1/16), New Line shows "press" (was a hex seed), beat tag "own"
  (was "beat"), Chain reads "- (arrange)" while the arranger has the patterns, New Beat Density.

Left as they are, on purpose:

- F8 Acid CV Matrix beside Groove's matrix; F9 a press on a line's name writes a new line (no undo);
  F10 Master page detail rows and macros reading OFF after a restart; F12 mixer fader order and Pump drawn as a level;
  F16 arranger filter moves with Knob Wander off; F17 knob takeover by page; F19 the `tune` object.
  Each changes a feel or a tool Arlo asked for; they wait for a play session.
- E3, E4, P6: listen first.

## Status, 2026-12-19 night: Arlo's answers to the open decisions

- F9 (press on a line's name = new line): stays.
- F8: Line Setup has no CV Matrix row under Groove; Groove's matrix is the one.
- F10: Master is two pages (Comp, Pump, DJ Filter, Detail > / the eleven detail rows). A macro's number comes back
  after a restart and reads "see Detail" once a detail pot has been moved away from what the macro set.
- F12: five faders, Drums, 303 A, 303 B, Master, Input; K5..K8 are the first four in that order and the strip
  names the same four. Pump has no fader (Master page).
- New (Arlo: arriving on the drum page could clobber the bass drum): `cvmtx_t.catch_move`. A CATCH knob picks a
  value up only after it has been turned (2 % of travel) and has reached or passed the value. On for the drum
  grid's knobs and the mixer's. Simulator: knobs parked on the values with jitter, parked away, or nudged 1.5 %
  leave BD Level / Tone / Decay / Tune alone; a knob swept through the value takes it.

## Status, 2026-12-19 late: F16-F19 (Arlo's answers)

Flashed, pushed. Renders identical to the reference (the suite runs with the wander on or the arranger off).
- F16: Knob Wander is the one thing that moves a 303's knobs; OFF means still. The 16-bar cutoff LFO that ran
  whenever the wander was off is gone. The pad line's opening and the drum highpass before a rise are unchanged.
- F17: the 303 page's four knobs catch (turned, and reached the pot's value), as the drum page and the mixer do.
- F18: "Beat Density" (was "New Beat Density") redoes the playing beat at once, from the same place on the
  map, when it is a generated beat nobody has edited since. A bank beat or an edited one is left alone.
- F19: `tune` is no longer saved in a preset. POSTing it still works and holds until the machine restarts.

## The loop (Arlo 12-19 late): built, flashed

TR2 is the loop on every page: a tap turns it on, the next tap off; held longer than 0.4 s it lasts as long as
the hold. (A new line is the encoder press, a new beat the hub row.) The drums and both 303 lines read a window
of steps: 1/16, 1/8, 3/16, 1/4, 3/8, 1/2 or 1 bar (`gv.sl_li`, saved `lpn`, default 1/4). While it is on K6 moves
the window and K7 sets its length, each only after it has been turned; the page's own jobs on those two knobs
wait and pick up by catch afterwards. The clock's step count runs on underneath (`host_loop_*` in the drum and
303 engines remap only the pattern step), so the arranger, bar count, wander and FX moves keep their place and
letting go lands where the song has got to. Fills and builds are held off while it is on.
Simulator: kicks of a four-on-the-floor beat fall every 3 / 6 steps at those lengths, the bar position after
release matches a render that never looped; regression renders identical except `transport` (its TR2 press).
Unit: 460 us a block while looping, on time. Not heard.
Not done: drums-only / 303-only loop; a "stays" release; with the arranger on, a pattern change under the loop
changes what the window plays; a one-step window on a tied 303 step holds that note.

F16, corrected (Arlo 12-19 late: "keep the sweep, drop the wander"): the arranger's 16-bar cutoff sweep on the 303
lines is back and is the one thing that moves their knobs; hub row "Filter Sweep" ON / OFF (saved `sweep`, default
on). Knob Wander is gone from the hub, the web card and the preset; `gv.wander` is held at 0, which switches off the
drift, its LFO bursts and its build bias. That code is still in groove.c, unused: to be cut out.

The loop, second round (Arlo 12-19 late): a long TR2 press (half a second) steps what the loop holds, all > drums >
line A > line B (`gv.sl_tgt`, saved `lpt`, hub row Loop Holds); it replaces hold-to-loop. A tap acts on the release,
with the window placed where the press was. Hub row Loop Release: catches up / stays (`lps`). Stays moves the bar by
whole steps in both engines (`host_idx_off`) so the song goes on from the loop; only when everything is held, and the
arranger's bar count is not wound back. Simulator: drums-only loops the kicks and line-A-only leaves them, a 0.8 s hold
steps the target without starting the loop, a stays release shifts the bar by the loop's offset. Unit: all of it
registers, on time. Not heard. Asked, not answered: whether the arranger changing the pattern under a loop, and a
one-step window holding a tied note, are to be kept or changed.

12-20: retrigger lengths below one step (1/32 .. 1/256: a one-step window whose step is fired again 2..16 times,
`host_loop_sub`), the window drawn as a thin amber line under a white playhead, Beat Density a CV Matrix
destination on CV3 by default (middle of the source = no change, ends -+50).
THE AUDIO TASK'S STACK OVERFLOWED on the unit under Groove (4096 bytes; the unit hung without a reboot, or
restarted after a bar or two). Stack now 6144, the 303 engine's per-block step arrays are static, and /sysinfo
reports `astk` (bytes never used): 2300 with Groove playing, looping at 1/256 and density moving.

12-20, the jacks (Arlo): all CV MATRIX entries with defaults, movable there. CV1 = A Transp, CV2 = B Transp (1 V/oct,
49 counts a semitone above the lowest level seen since the machine started, semitone steps; any other source: middle
= no change, ends -+24). CV3 = Density (drums). CV4 = A Density (line A's notes drop out below the middle and rests
play the root above it, fixed by the line's seed; reads as nothing while CV4 is the clock). The matrix widget holds
20 destinations now (masks 32-bit). Loop Pos / Length stay on K6 / K7 (Arlo). Density finds the generated beat by its
content and its recipe is saved (`gen`). Button line: a divider between TR1 and TR2. Playhead pages tick at 40 ms.
