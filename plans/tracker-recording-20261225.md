# Tracker: recording into a MOD (spec draft, 2026-12-25)

A draft to talk through. Nothing here is built. The parts marked "Arlo" are what you have already said; the
rest is my proposal, and the open questions are collected at the end.

## Status, 2026-12-26: first build is on the unit

Arlo answered the remaining questions on 12-25 ("lets try to build this thing") and the recorder was built
that night. What is decided and what was built differ from the draft below in a few places; where they do,
this section wins.

**Decided**

- TR2 is the punch while a channel is picked: yes.
- Replace on the first pass, add after. No separate overdub mode for now.
- Timing: always snap to the row. (The note-delay idea in the draft is dropped.)
- CV2: unused. (It had no job on the Tracker before either; it can be given one in the CV matrix.)
- Shared patterns: accepted, "it is a tracker". Later option he named: map the take to new patterns and put
  them in the list.
- From zero: "new from this module". Tempo of a new module: 125, speed 6.
- 8 channels later: one 8-channel MOD file.
- Releasing the loop punches out; hold TR2 to erase; undo is a screen item; one step of undo is enough; the
  item list PLAY / UNDO / CLEAR / SMP / SAVE is good.

**Built** (firmware `components/machine_tracker`, bench `tracker_rec_test` in hostsim)

- Only a plain 4-channel MOD can be edited. Its file is kept in memory as it is on the card; a note is four
  bytes changed in that copy (and the same cell in the player's copy), and Save writes the copy out. So
  nothing that was not touched can change. There is no separate MOD writer.
- K5 picks the channel. TR1 plays, CV1 is the pitch. TR2 tap = punch in / out (only while playing), TR2 held
  a quarter of a second = erase while held, whether punched in or not. Stopping, or moving K5, punches out.
- The first pass clears the channel as it goes (and the channel is silent for that pass); from the row where
  you punched in, later passes only add. A note on a row that has one replaces it.
- A looped sample that is let go writes "volume 0" on that row, if the row holds no note.
- In a take, the pitch is folded by octaves into the MOD's three octaves (C-1 to B-3), so what sounds is
  what is written. Outside a take play over ranges freely, as before.
- SMP: with none picked it is the channel's own sample and note, held as they were at the punch. With one
  picked, 0 V is C-1 and 1 V is C-2. A channel that has played nothing takes the first sample with sound.
- Undo: one step, the same press again redoes. A step is a take, an erase hold outside a take, or Clear.
  New / Add pattern / Copy pattern drop the undo.
- Clear: the picked channel inside the loop, or in the sounding pattern with no loop.
- Save: `NAME_01.MOD` (next free number) the first time, that file again afterwards. Written to a temporary
  file first. "New from this" always makes a new file on its next save.
- Setup rows: New From This, Add Pattern, Copy Pattern (the sounding one, to the end), Revert.
- Screen: the items in the header in place of the module type; the picked channel's column and the TR2 word
  go red in a take or an erase; an amber dot after the title for unsaved edits; the status line says
  SAVED / UNDO / CLEARED and so on for a moment; the module browser asks once before dropping unsaved edits.
- Web / bench: `POST /remote/params {"rcmd":"save|undo|clear|new|addpat|duppat|revert"}` and `{"rsmp":n}`.
- Fixed on the way: a looped channel was never muted under the play-over voice (the loop's render path did
  not call the mute).

**Checked**

- Simulator bench GREEN: notes on the rows played with the right pitch and sample; second pass keeps the
  first; a take across the pattern's end replaces the old note; erase removes only what it is held over;
  undo / redo; clear; a picked sample; a take inside a loop; add / copy / new; and the saved files compared
  byte for byte (an untouched save equals the original; other channels and the samples never change).
- The older play-over bench and the loop-knob bench still pass.
- Unit (12-26, NOGOOD.MOD playing, 361 KB): the Tracker starts and plays after the flash, a save through
  REST wrote `NOGOOD_01.MOD`, downloaded and compared identical to the original, no starve, no reset.
- Unit bench over REST, 12-26 (Arlo set K5, triggers and CV sent remotely, each step saved and the file
  downloaded): a take of four notes landed on channel 1 with the right pitches and sample and nothing else
  changed; undo / redo; hold-to-erase removed two notes and did not punch in; clear emptied one pattern's
  channel; add and copy pattern grew the file by 1024 bytes each with samples and old patterns the same.
- Found there: with a channel picked, every web request costs a few starved audio blocks (a screenshot ~36,
  a re-save ~8, a status read 1-2), because the play-over lead is only ~46 ms. Not judged by ear.
- Found there: punching out cleared one row past the punch-out row (it took an effect-only cell with it).
  Fixed the same day: the row emptied early is put back if the take or the erase ends before reaching it;
  the simulator bench has a case for each.
- NOT done on the unit: the items on the encoder, the Setup rows, an audio capture. Nobody has heard a take.

**Known limits**

- Since 12-26 a position jump (Bxx) or pattern break (Dxx) is followed when the recorder works out the next
  row (not inside a loop, which is a window of rows). And a cell's song-steering effect (jump, break, speed /
  tempo, pattern loop, pattern delay) stays when a take, an erase or Clear empties or overwrites the cell.
  Simulator case: `tracker_rec_test CARD brk` + `tracker_rec_brk_check.py`. Flashed 12-26 (6bed07a); not yet tried by a played take on the unit.
- A MOD with more than 100 patterns or 128 positions cannot take another pattern.
- Internal RAM on the Tracker is tight; the save needs at least 512 bytes of it for its staging buffer.

## What you have said so far

- Recording is MOD only. Play over can work on other formats, but edit and save are MOD only.
- Punch in / out is the way to record.
- Saving writes a NEW module the first time, so the original is never touched. After that the new module
  can be re-saved with changes.
- We need a way to start from zero on a new module.
- Four channels is a good limitation to start with. When the recordable sequencer is built, lay the
  groundwork for 8 channels, so the extra ones can drive the expander's outputs as a CV-only sequencer.
- Earlier ideas, not decided: record CV1/CV2 and TR1/TR2; maybe sample into the slots.

## What exists today

- The Tracker plays MOD / XM / IT / S3M through libxmp. libxmp only plays; it has no writer.
- Play over: K5 picks a channel (fully left = off). While one is picked, TR1 triggers that channel's
  last-used sample, CV1 sets the pitch in semitones above the song's own note, and the song's channel is
  muted while your note sounds. The encoder press is play / stop. You have not played this yet.
- TR2 toggles the loop. With no channel picked, TR1 is play / stop (hold = restart).
- The screen is the tracker roll: note and sample number per cell, the picked channel on a faint blue
  background, rows inside the loop tinted green.
- The renderer runs ahead of what you hear: about 70 ms while a channel is picked, 0.25 to 0.5 s otherwise.
- Internal RAM on the Tracker is very tight (about 15 KB free while playing). Anything new lives in PSRAM.

## The idea in one paragraph

Recording is play over with the notes kept. You pick a channel with K5, loop a few bars, punch in, and play.
Each trigger is written into the pattern at the row that was sounding, with the pitch you played and the
sample you were playing. On the next pass of the loop the song plays your notes back from the pattern. Punch
out, and when you like it, save: the first save makes a new file, later saves update that file.

## Recording

1. **Punch in / out.** While a channel is picked, TR2 becomes punch in / out, the same way TR1 becomes the
   trigger. The loop is switched on before you pick the channel (K5 fully left gives TR2 back to the loop).
   The picked channel's background and the button line go red while punched in; red means recording and
   nothing else.
2. **What a note is.** A trigger writes one cell: note, sample number, and nothing else. The pitch is what
   play over already computes from CV1. The sample is the one play over is using (the channel's last one).
3. **Where it lands.** On the row that was sounding when you hit it. A row at 125 bpm, speed 6 is 120 ms,
   which is coarse, so I propose keeping the timing inside the row with the MOD's own note-delay effect
   (EDx). That gives six steps a row, about 20 ms, and any other MOD player reads it the same way. A Setup
   row would choose between "row" (hard quantize) and "tick" (as played).
4. **Replace on the first pass, add after that.** From the punch in until the playhead comes back round to
   where you punched, the rows it passes on that channel are cleared and your notes go in. After that first
   pass nothing more is cleared: further passes only add, and a note played onto a row that already has one
   takes its place. Without this a loop would wipe your take on every pass. Punched out, nothing is touched.
   Other channels are never changed. (Revised 12-25 after Arlo asked how looping is handled.)
5. **Note ends.** A MOD has no note-off. One-shot samples just play out. For a looped sample I would write a
   volume-zero command (C00) on the row where you let go of the gate.
6. **What you hear while recording.** Your own voice, live, as in play over, and the channel is muted only
   while your note sounds (as play over does today). So on the second pass you hear what you recorded on
   the first, and playing over a recorded note covers it. (Revised 12-25: a mute for the whole punch would
   have hidden your own take while looping.)
7. **Undo and erase.** See the section below.

## Looping

The Tracker's loop stays exactly as it is, and recording rides on it.

- The loop is a window of rows over the whole song: it starts where the song was when you hit TR2, K7 sets
  its length, K6 slides it, and it can cross from one pattern into the next. It wraps on a row and follows
  the clock. None of that changes.
- A recorded note belongs to a pattern and a row, not to the loop. So the loop is only the thing that brings
  the playhead back round: you can lengthen it, slide it or drop it while punched in and the notes stay
  where they were played.
- Recording without a loop works too. The notes go in as the song plays through, and you hear them the next
  time the song reaches that spot.
- A new empty module is one 64-row pattern (four bars), and a module repeats from its end by itself, so it
  loops with no loop engaged.
- At the wrap: a note played slightly early for the first row of the loop is written to that first row. The
  renderer has usually drawn that row already (it runs about 70 ms ahead), so the pattern plays it from the
  pass after; you hear your live voice in the meantime.
- Samples ringing on across the wrap stays as it is (your verdict: a feature). Recorded notes ring across
  the same way.
- **Decided (Arlo 12-25): releasing the loop punches out.** With Loop Freeze off the song jumps to where it
  would have been had it never looped, and recording does not follow it there.

## Undo and erase

Arlo 12-25: "we'd also need ways to undo and erase notes." Proposal, smallest tools first:

- **Play over it.** A note played onto a row that has one replaces it. Already part of recording.
- **Hold to erase.** While punched in, HOLDING TR2 erases the picked channel's notes for as long as you hold,
  as the playhead passes them. Let go and it stops. A short TR2 press is still punch in / out. This is the
  drum-machine way: you rub out exactly the bit you hold through, in time, without stopping.
- **Clear channel.** A Setup action: empties the picked channel inside the loop window, or in the current
  pattern when no loop is on.
- **Undo.** One step back, and the same action again brings it forward (so it is also a redo, and a way to
  compare before and after). A step is one take (punch in to punch out), one erase hold, or one Clear
  channel. It is a copy of the whole module's patterns in PSRAM (a 4-channel MOD's patterns are about 1 KB
  each), so it does not matter how many patterns the take touched.
- **Revert.** A Setup action that reloads the file from the card, dropping everything since the last save.
- Not proposed for now: stepping to a single row while stopped and deleting that one note. That is the
  start of a step editor, which is a bigger thing than a recorder.

**Decided (Arlo 12-25):** hold TR2 to erase is good. Undo is NOT a TR1+TR2 hold and not buried in Setup:
"maybe click the encoder... maybe make it a screen item. right now encoder scroll is untapped."

### Screen items on the encoder (proposal from that)

What the encoder does on the Live page today: a turn steps the song by a pattern (or nudges the timing when
clock-locked), and with a channel picked the press is play / stop. A pattern step drops the loop, so while a
channel is picked the turn is of little use. That makes it free for this, the same way the Deck's header
chips work:

- While a channel is picked, a row of small items sits in the header and the turn walks them. The press
  does the selected one. The walk stops at the ends.
- Items, left to right: **PLAY** (play / stop; where the selection rests, so the press does what it does
  today), **UNDO** (white when there is something to undo; pressed again it redoes), **CLEAR** (Clear
  channel, as above), **SMP nn** (the sample you record with; press, then the turn steps through the
  module's samples, press again to leave), **SAVE** (white when there are unsaved edits).
- With no channel picked (K5 fully left) the items are hidden and the encoder is exactly as it is now.
- Revert stays in Setup: it throws work away, so it should not be one click from PLAY.

This would also answer question 4 (how the sample is chosen).

## Saving

- **Save** in Setup. The first save of a loaded module writes a new file next to it in `usr/TRACKER`, named
  from the original with a number (`VERK.MOD` gives `VERK_01.MOD`), and the Tracker then considers that file
  the loaded one. Later saves write that same file. The original is never written.
- The file is a plain 4-channel MOD (M.K.), so it opens in any tracker.
- A non-MOD module (XM, IT, S3M) can be played over but not recorded: the punch does nothing and the button
  line says so.
- An unsaved edit is marked on the screen (a dot by the title). Loading another module with unsaved edits
  asks once.

## Starting from zero

A module needs samples before a note means anything, so "from zero" has to say where the samples come from.
Three ways, cheapest first:

1. **New from this module.** Keeps the loaded module's samples and name, throws away the patterns, and
   leaves one empty 64-row pattern. This is how a lot of tracker music started, and it needs almost nothing
   new. I would build this first.
2. **Samples from the card.** Pick a pool sample into a slot. A MOD sample is 8-bit mono and at most about
   128 KB, so the import converts and trims. More work, and the Tracker's memory is tight.
3. **Sampling into a slot from the line input.** Your idea from 12-21. The most fun and the most work; it
   wants the Tape's recorder or the Editor behind it. Later.

From zero also needs two small actions: **Add pattern** (an empty one at the end of the song) and
**Duplicate pattern** (a copy of the current one at the end). Without them a new module is one pattern long.

## Groundwork for 8 channels and CV out

Not built now, but the recorder should be shaped for it:

- The recorder writes into our own pattern grid (channels x rows x cells), and the grid's channel count is
  a number, not a 4 baked into the code. libxmp's copy is updated from the grid, and the saver writes from
  the grid.
- Each channel has a kind: audio (goes to libxmp) or CV (goes to an output of the expander). A CV channel's
  cell is the same cell: the note is the voltage (1 V / octave), a note start is the gate.
- For the file, there is a neat option: an 8-channel MOD ("8CHN") is a real, old format that every player
  reads. Channels 5 to 8 would carry the CV notes with an empty sample, so they are silent anywhere else and
  the whole sequence stays in one file. The other option is a sidecar file next to a 4-channel MOD.

## How it would be built

Each step is checkable in the simulator before it goes on the unit.

1. **The MOD writer.** Load a MOD, write it straight back out, and check the two render identically. This
   proves the saver before anything edits.
2. **The edit path.** Only the render task touches the module, so edits go to it as a short queue. Record a
   note in a loop and hear it on the next pass.
3. **Punch in / out on TR2, the red state, undo.**
4. **Save as new, then re-save.**
5. **New from this module, Add pattern, Duplicate pattern.**
6. Later: samples from the card or the line input; 8 channels and CV.

Things I know will be awkward:

- A MOD can use the same pattern at several places in the song. Recording into it changes every place it
  is used. That is how trackers behave, but it can surprise.
- ProTracker's range is three octaves. libxmp plays more, other players may not. I would clamp to the three.
- The Tracker has almost no internal RAM. The grid, the undo copy and the writer's buffer all go in PSRAM,
  and the save runs on the UI task with the card lock, as the other machines' saves do.

## Open questions

1. **Punch control.** TR2 as punch in / out while a channel is picked, with the loop set beforehand (to
   change or drop the loop you turn K5 fully left, which gives TR2 back to it; K6 and K7 still move and
   size the loop while a channel is picked). Or
   would you rather keep TR2 on the loop and punch with something else (the encoder press, an armed state
   in Setup)?
2. **Replace or overdub.** I proposed replace on the picked channel while punched in. Do you also want an
   overdub mode that only adds notes?
3. **Timing.** Keep the feel with the note-delay effect, with a hard-quantize option? Or always snap to
   the row?
4. **Which sample.** ANSWERED 12-25 by the SMP screen item (approved with the item list). Was: play over uses the channel's last sample. For recording, and certainly for an empty
   module, you need to choose one. Options: a Setup row, CV2 as the sample picker, or the encoder on the
   Live page stepping through samples while a channel is picked.
5. **CV2.** You mentioned recording CV1 and CV2. If CV2 is not the sample picker, should it be the note's
   volume?
6. **Shared patterns.** Accept that a reused pattern changes everywhere, or have the first punch into a
   reused pattern make a private copy for that spot in the song?
7. **From zero.** Is "new from this module's samples" enough to begin with, or is loading samples from the
   card needed on day one?
8. **Tempo of a new module.** A new module starts at the classic 125 bpm, speed 6, and the Tracker's clock
   sync does the rest. Fine?
9. **8 channels.** One 8-channel MOD file, or a 4-channel MOD plus a sidecar for the CV channels?
10. **Loop released while punched in.** ANSWERED 12-25: punch out when the loop is released.
11. **Undo's control.** ANSWERED 12-25: a screen item reached with the encoder (see "Screen items on the
    encoder"). The item list PLAY / UNDO / CLEAR / SMP / SAVE: "yes that list is good".
12. **Hold TR2 to erase.** ANSWERED 12-25: yes, and "one undo is enough".
