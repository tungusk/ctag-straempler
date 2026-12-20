# Tape review, 2026-12-18

Reviewed at `8a78358`. Scope: `components/machine_tape/` (tape.c, tape_menu.c, tape_priv.h, tape_web.c).
Four readers: audio path, state and files, menu and screen, and a functional (playability) read.
All from reading the code; nothing was run. "Checked" = I re-read the lines myself and agree.
Nothing has been changed yet.

## 1. Bugs worth fixing

### Printed onto the tape or heard
- **B1 (checked)** tape.c:935-942. TR1 stop during an overdub sets `playing/recording = false` directly
  and skips the blend-out (`s_ovr_out`) that a TR2 punch-out gets. New audio butts against old; the
  step is on the tape and replays every pass.
- **B2 (checked)** tape.c:350-356 via 431-434. A beat/bar-quantized punch-out pressed after the boundary
  sets `pos = 0` although `pos - target` frames have passed, so the loop sits late by up to half a
  unit. Only the clock-locked stop path got this fix. `len` is also left untrimmed here.
- **B3** tape.c:1261/1282 (and 308, 846, 867, 876, 889, 926). Mix overdub skips one frame at every loop
  wrap and head move (`ovr_last` set to a frame not yet written). Replace mode unaffected. Fix when
  mix overdub is taken up.
- **B4** tape.c:1264/1281. Overdub faster than straight can leave one or two old frames at the seam.
- **B5** tape.c:1306, 1358, 1374, 527. Level and filter coefficient step once per block, no slew: a
  1378 Hz staircase under an envelope on Level or a resonant sweep.
- **B6** tape.c:824-830. The `shadow` timeline head is not re-seeded on retrig / Scrub Head restart /
  cued start; lengthening the loop afterwards jumps to the old timeline.

### Saving and loading
- **S1 (checked)** tape.c:449. `tape_stash_and_save` drops the request while a save is running, no
  retry. Record A, punch out, record B before A's writer ends: A's file is a blend and B stays in RAM
  until leave or load. An overdub punch-out never asks for a save at all.
- **S2 (checked)** tape.c:1907. `restore_id` and `tapelast` are repointed before the file exists; on a
  failed spawn/open/short write they name a missing or truncated file.
- **S3 (checked)** tape.c:1471. A failed load zeroes `tape_bf` first, so the take that stays has lost
  its stamp and its clock lock.
- **S4** tape.c:461, 1649, 1433. Erase / clear / length change clear `restore_id` but not `tapelast`:
  a reboot reloads the wiped take.
- **S5** tape.c:1539-1641. Loading a second file while the tempo finder runs on the first leaves the
  second unanalysed and shows "no beat found".
- **S6** tape.c:1607-1613. The tempo worker writes `tape_g0`, `tape_bf`, `in_pt`, `out_pt` a minute
  later with no check for playing or a crop made meanwhile.
- **S7** tape_web.c:24-30. A long sample name with spaces fails (buffer sized for the decoded name,
  filled with the encoded one).
- **S8 (checked)** `dj_k` is not in the preset; after boot the DJ filter is open until K8 moves.
  (Other knob values behave the same under takeover, so this may be acceptable as is.)

### Edits (Setup rows Copy/Cut/Paste/Normalize/Reverse/Fade, Tape Len, Channels)
- **E1 (checked)** tape.c:1410, 1659-1795. Edits check "stopped" once and do not hold the trigger
  gates. A TR2 edge during `tape_cut` zeroes `len`, then `tp.len -= n` wraps to ~4e9. Only load sets
  `tp.loading`.
- **E2** same lines. These loops walk the whole tape in PSRAM with no rests: the same stall as the
  12-17 record-stop click, on the monitor path.
- **E3** Cut and Paste keep the tempo stamp although length and phase changed.
- If the edit rows are removed (see section 3), E1-E3 go with them except Tape Len / Channels.

### Races and memory
- **R1 (checked)** tape.c:160. `s_base_over` is a file static written by `tp_base_window`, called from
  both tasks (the UI ~300 times per waveform repaint). Return it through an out-parameter.
- **R2 (checked)** tape.c:2039. `tape_fit_kick` uses plain `malloc` = internal RAM here
  (`CONFIG_SPIRAM_USE_CAPS_ALLOC`), 10-14 KB contiguous; on failure the downbeat search is silently
  skipped. Use `MALLOC_CAP_SPIRAM`.
- **R3** tape.c:2042-2049. The fit level scan rests every 256 hops (8k-16k PSRAM reads a burst)
  against ~520 for the peaks fix. Not shown audible; shorten the burst anyway.
- **R4** tape_menu.c:1230. Loop Feel writes five fields one by one; one block may run a mixed set.
- **R5** tape.c:2097-2103. `tape_fit_kick` checks then writes stamp and window in four stores.
- **R6** tape.c:1585. `tape_set_loop_beats` has no floor on `tape_bf` (divide by zero downstream).

### Screen and menu
- **M1 (checked, found twice)** Two beat units on one screen: the grid, Scrub and Length use the
  take's own beat; encoder IN/OUT snap, the "N beats" readout and Crop Beats use the clock's current
  beat (tape_menu.c:885, 893, 899, 538 vs 281; tape.c:217). They disagree after a tempo change.
- **M2 (checked)** tape_menu.c:1163. Find Tempo prints "inf" after Clear Tape or Tape Len (`an_state`
  not reset).
- **M3** tape_menu.c:808. `crop_sig` omits tempo: grid and beats readout go stale on a tempo change.
- **M4** tape_menu.c:803 vs 186. Speed redraw signature is coarser than the display (x1.01 not shown).
- **M5** tape_menu.c:537-545 vs 679-691. IN/OUT readout shows stored points, the highlight and panel
  show the effective window ("8.0 beats" beside "1/4 b").
- **M6** tape_menu.c:1368, 1253-1289. Browser cancel always lands on Setup row 0; `s_setup_return`
  survives a long-press exit.
- **M7** tape_menu.c:1223. Loop Beats with no stamp starts at 5 or 3, never 4.
- **M8** tape_menu.c:1040, 1105. Crop Beats always opens at "4"; 1142 Crop Loop shows a stale id.
- **M9** tape_menu.c:735, 788, 1061. "TR1"/"TR2" hard-coded though the roles are swappable.
- **M10** tape_menu.c:1112/1207, 1173/1241. Cutoff ("knob") and Dub Keep ("- (mix only)") still change
  on a turn while showing as inactive.
- **M11** Cosmetic: no right crop tick on a full-length loop (314, 272); line ends one row short
  (340, 422 vs 373); 802 bpm truncated in the signature; 1221 Rec Quant ignores direction; 705 knob
  label stale after cycling an effect.

### Small state hygiene
- `stamp_src`, `rec_clip`, `peaks[]`, `rec_extend` are each cleared by some of erase / clear /
  length change / fresh record and not others. Five hand-written reset lists (tape.c:294, 463, 1429,
  1509, 1652) should be one `tp_reset_take()`.
- Function statics in `tape_process` survive a machine switch.
- `ptr` and `rtr` can load as the same gate; `lbf` has no range check.

## 2. Cleanup (no behaviour change)

- Split `tape_process` (632-1380, ~750 lines): CV read, window, length, transport, lock/speed, frame
  loop, print/output. Its statics into one struct that `tape_start` resets.
- Four take-finalize paths (`tape_rec_stop`, `_at`, `_locked`, inline at 936) into one. This is also
  the fix for B1 and B2.
- Print/output code exists three times (mono, stereo, card); the card copy lacks the 28000/32767
  factor and tests `tp.stereo` where the rest uses `tp_st()`.
- One reset function (above). One debounce helper for 739-743 / 803-806.
- Named constants: 64-frame minimum window (~12 places), 0.005 drive threshold, 32000 clamps, input
  unpack, `BEAT_LADDER_N`, 174/240/176 pixel numbers.
- Dead: `load_note`, `pending_fresh`, `an_want`, `lock_err`, `(void)follow`, `in_mid` in stereo,
  nested `fx_apply` at 1203, `ui_call.h` include. Preset compat keys `fxp`, `fxr`; status keys `win`,
  `lbt`, `ssrc`, `tan` written and never read; `setbeats` is a command inside preset load.
- Enum prefix clash `TPS_` (record source and stamp source). `TB_CLR` is the Crop button.
- Parallel tables `TPM_*` / `tape_mtx_labels` / `tape_mtx_defaults`: designated initialisers.
- Stale comments: tape_priv.h:1-10, 32, 124, 159-161, 177-178, 355; tape.c:57, 319, 641-646, 1088,
  1097-1106, 1201, 1293, 1898, 1922, 1991, 2258, 2275, 2408; tape_menu.c:1-6, 90, 113, 135, 261, 602,
  951-953, 980. Most are the old knob map (real one: K5 Speed, K6 Scrub, K7 Length, K8 Filter).
- Screen: `wave_col_desc` recomputes the window and beat per column (~300 times a repaint); every
  encoder detent repaints header + waveform + strip; the same service calls sit in four places.
- Setup table: rows are index switches in historical order; row numbers also live in comments,
  `s_setup_return`, `/remote/setup?i=`. Moving to ptab needs an enum row type and a context argument
  on callbacks; floats stay hand-written. Do this after the row list is settled, not before.

### Per-block cost (only if headroom is wanted)
- DJ filter at noon runs on both channels and is discarded; `svf_step` divides per sample.
- Up to four `powf`/`exp2f` plus `svf_coef` every block; cache on input change.
- Step size / rung maths recomputed every block; `tape_eff_window` runs four to six times a block.
- Under clock lock every frame takes the interpolating path because speed is never exactly 1.
- NOT this: the fixed-point playhead. Tried 12-18, measured no gain on the unit, reverted.

## 3. Playability (the functional read)

Ranked proposals. Each needs Arlo's call; several depend on feel.

1. **Rec Quant folded into Clock Lock, fixed at "bar".** Today Rec Quant defaults off and a take under
   16 beats gets no stamp, so no grid, no LOCK, no beat ladder out of the box. Try: record 3 bars.
2. **Rows 36-40 + 42 become one Loop Feel row with three values**: slide (keep place, Length from the
   scrub point), repeat (Length grabs what is playing, scrub restarts), hop (scrub steps one loop
   length). Drops "custom", "chop", "auto".
3. **TR2 short press always punches into what is there; hold = new take.** Today a stopped press
   wipes the loop. Feel-dependent.
4. **Show pending state**: "TO BAR" while rolling to the boundary; a knob value dim until taken over.
5. **One grid** (= M1): the take's own beat everywhere.
6. **Floor the Length ladder at 1/16 beat.** It runs to 1/64 (~8 ms at 120, a buzz). Costs the pitched
   stutter.
7. **Speed keeps its three places whenever the tape has a grid and lock is on**, also if the clock
   drops.
8. **Free-tape scrub absolute like the clocked one** (full left = tape start, not crop IN).
9. **Long-press on an FX cell opens that slot's page**, not Setup row 0.
10. **Merge Play Mode and TR1 Mode; fix the filter at DJ** (removes Filter and Cutoff rows).
11. **TR1 on a blank tape does nothing** (today it plays nothing and mutes the monitor).

### Setup: 44 rows to 20
- Play: Loop Feel, TR1 (start-stop / restart / hold / one-shot), TR2 (tap / hold), Follow Clock
- Clock: Clock In, Internal BPM, Tape Beats (press = find tempo)
- Sound: FX1, FX2, FX3, Filter Reso, Input Drive, Output Level
- Record: Record From, Input Monitor
- Patch: CV Matrix (Fit CV Range moves onto its page)
- Tape: Tape Size, Channels, Clear Tape, Card Recorder

Removed: Crop Beats; Cutoff; Copy/Cut/Paste (the Editor machine exists); Normalize, Reverse, Fade,
Crop Loop, Load Sample, FX Route (all on the Live strip already); Overdub + Dub Keep (until mix);
Scrub Knob (fixed end to end); rows 36-40.

### Words
- Crop / Window / Loop / Length / Scrub overlap. "Loop Beats" means the tape's tempo, "Tape Len" means
  capacity, "Crop" is also a save-and-trim button.
- "1/4 b" vs "on the 16th"; "b" for both a place and a length; seconds for IN/OUT, beats for knobs.
- LOCK / SYNC / CLK / man in the header vs "Clock Lock: on (no grid)" in Setup.
- ON/OFF vs on/off; abbreviations mixed (Tape Len, Rec Dest, Rec Quant, Clock Src vs Rec Source).
- Four ladders: Crop Beats, Length, phrase, fresh-take fit.
- Tape Len and Channels wipe the tape on one press with no warning.

### Not discoverable from the panel
TR2 hold = erase and arm; FX route flips post to pre on first punch-in; TR1/TR2 swap is web-only;
CV1-4 routes never show on Live; "~" vs "=" in Loop Beats; Paste inserts at IN; Rev/Norm/Fade leave
the encoder scroll while playing; Speed on CV1/2 is not volt-per-octave.

### One to listen to
Scrub at full Length shortens the loop from the front (16 beats scrubbed to beat 5 = an 11-beat loop).
That was the 12-16 choice; worth one listen against a 4/4 clock.

## Status, 2026-12-18 evening

Fixed in the commit after `8a78358` (simulator-tested; NOT yet flashed, the unit was off):
B1, B2, B3 (B4 in part: the frame at the loop start is filled, the last frame before the seam is not),
B5 (level only, not the filter coefficient), S1 (retry; an overdub punch-out still does not save by
itself), S2, S3, S4, S5, S6, S7, S8, E1, E3, R1, R3, R6, M1, M2, M3, M4, M6, M7, M8 (Crop Beats),
M10, Rec Quant direction, gate picks that collide, `lbf` range, card-mode output level.
Cleanup done: stale comments (knob map, filter position, TCR_), dead fields (`load_note`,
`pending_fresh`, `lock_err`), compat keys `fxp`/`fxr`, designated initialisers for the matrix tables,
stamp enums renamed `TPST_*`, nested `fx_apply`.

Measured in the simulator: TR1 stop during an overdub left a step of 0.171 on the tape (3.5x the
signal's own slope), now 0.049 = none. Mix overdub's hole at the loop start: second difference
0.375, now 0.097. Ten reference renders byte-identical before and after; lock, stereo and fit tests
green.

Record-limit click (Arlo 12-18): the simulator shows no step in the signal at the limit, old code
or new, so it is not in the maths. Working theory: the loop-window search, which runs on every take
of 16 beats or more and read 8k-16k PSRAM samples a burst (R3, now ~4k). To confirm on the unit:
`/undlog?arm=1`, record to the limit, read `/status` `und.n`.

Not done: B6 (a feel question), E2 (the monitor is ducked during an edit now, so moot), R2 (kept in
internal RAM on purpose, see the comment), R4, R5, M5, M9, M11, the `tape_process` split and the
per-block cost items (want the unit for timing), ptab, everything in section 3.

## Status, 2026-12-19

`33904a6` flashed and pushed. Record-limit click: a 440 Hz tone recorded to the end of the tape and
captured through the Scarlett shows no step at the stop, and no underrun; Arlo: "seems clean".

Section 3 decisions (Arlo 12-19), built the same day:
- 1 done: Rec Quant is gone. Clock Lock on = a fresh take ends on the nearest bar; off = where you press.
  (The 1/2/4/8-bar "phrase" choice went with it.)
- 2 done: Loop Feel has three values, slide / repeat / hop; rows 36-40 and "custom"/"chop" are gone.
  Preset key `feel` replaces `sst shd lfr llf lcq`.
- 3 NOT changed, on purpose: a short TR2 press on a stopped tape starts a new recording; hold and
  release is for placing the start. Arlo likes it as it is.
- 4 done: one filter (the noon-centred knob); Filter and Cutoff rows, `flt` and `cut` keys gone.
  Play Mode merged into TR1 Mode: start/stop, restart, hold, one-shot.
- 5 done: Copy, Cut, Paste and the clipboard are out of Tape.
Setup is 32 rows (was 44), grouped: playing, clock and grid, sound, recording, patching, the tape.
Rows keep fixed ids behind an order table (`TAPE_ROW`), so `/remote/setup?i=` now counts in shown order.

## Status, 2026-12-19 evening ("do them all")

Done, flashed to .85, pushed:
- Setup is 22 rows: TR1 Mode, Loop Feel, Clock Lock / Clock In, Internal BPM, Tape Beats, Find Tempo /
  FX1-3, Filter Reso, Input Drive, Output Level / Record From, Input Monitor, TR2 Mode (tap, hold),
  Record To / CV Matrix, Fit CV Range / Tape Size, Channels, Clear Tape. Gone: the rows the Live page
  already has, Crop Beats, Scrub Knob (end to end, fixed), Overdub and Dub Keep (preset `ovm` still works).
- Tape Size and Channels ask before wiping a take. TR1 on a blank tape does nothing. Long-press on an FX
  cell opens that slot's page. Length floors at 1/16 beat. Speed keeps its three places without a clock.
  A free tape scrubs from the tape start. "TO BAR" while a take rolls to its bar; knob values are dim
  until the knob is moved. The readout under the waveform shows the loop as it plays. TR labels follow
  the gate picks.
- Fixes: the loop heard under a mix overdub skipped the declicker, so its seam clicked (this was the
  "mix seam" residue). The filter coefficient ramps across the block. The scrub knob's first move
  started its smoothing from an uninitialised value.
- Cleanup: `tape_process` 750 -> 385 lines (stages `tp_scrub_step`, `tp_length_step`, `tp_transport`,
  `tp_speed_step`); one take-finalize function (`tp_take_done`).
- Tests: hostsim `tape_regress/run.sh` (eight renders with md5 reference, click checks for the overdub
  stop, the record limit and the mix seam). The split was proven neutral: same md5s with and without it.

Left: Fit CV Range is still a Setup row (moving it means changing the shared matrix page); R4, R5;
the per-block cost items; the Setup table onto ptab; the one-pixel cosmetics.
To listen to: scrub at full Length shortening the loop from the front; the 1/16-beat Length floor.

## Status, 2026-12-19 night (the open items)

Done, flashed, pushed: Fit CV Range is the last row of the shared CV Matrix page (every host gets
it; Setup is 21 rows). R4: Loop Feel is one store, dealt out by the audio task. R5: the loop window
found by `tape_fit_kick` is handed to the audio task and taken between two blocks. The filter's
powf / coefficient / damping are worked out only when the knob, its CV or the resonance moved
(stopped block cost on .85 about 295 -> 245 us). M11: right crop tick on a loop that runs to the end
of the view, grid lines and playhead no longer one row below the strip, a knob's label follows an
effect cycled on the Live page.
Still open, by choice: the Setup table onto ptab; `wave_col_desc` recomputing the window per
column; function statics surviving a machine switch; the mix overdub row (returns with mix overdub).

## Status, 2026-12-19 late (the tidying, and overdub back)

Done, flashed, pushed `b497b09`; renders bit-identical, Setup and Live screens checked in the simulator.
- Setup rows are one table on ptab (`tape_rows[]`, indexed by `TR_*`): label, value, adjust and action of a
  row side by side. The row numbers are gone. The preset stays hand-written in tape.c.
- Overdub (replace by default / mix) and Dub Keep are Setup rows again (Arlo: build it, default replace).
  Dub Keep is dim unless Overdub is mix. Setup is 23 rows.
- Waveform: window, view span and grid spacing are worked out once per repaint (`wview_t`), not per column.
- The engine's function statics are one struct (`rt`), reset in `tape_start` with the file-level de-click,
  crossfade and timeline state. Nothing of the last session survives a machine switch.
Left: four small UI caches in tape_menu.c are still function statics (harmless: one stale column at most).
