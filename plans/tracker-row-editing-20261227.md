# Tracker: inserting and deleting rows (proposal, 2026-12-27)

A page for Arlo to read. Nothing here is built and nothing in the firmware was changed to write it. It
carries one idea over from the parked tracker-mock project (`~/claude35`) and asks what the Tracker machine
would need to take it on. Arlo, 12-27: park tracker-mock, "but we want to find a way to express the
philosophy of inserting and deleting rows and communicate that to the strampler's tracker editing mode."

Line numbers are those of the working tree on 2026-12-27, branch `tape-clock-lock`. `tracker.c` has
uncommitted debug lines after line 895, so references past that line sit a few lines later than in commit
7ee2f47. References before it (all of the recorder) are the same in both.

Words used here: a **row** is one step of a pattern; a **cell** is one channel's entry on one row (in a MOD:
note, sample number, one effect); a **ripple** is an edit that shifts everything after it; the **sounding
row** is the row you hear now, which the screen shows on the band in the middle of the pattern scroll; the
**picked channel** is the one knob 5 selects for play over and recording.

## 1. The principle

The full write-up, with the exact rules, worked examples and the mock's open questions, is
`~/claude35/docs/ROW_EDITING.md`. In short:

You do not move notes. You add or remove time in front of them. Insert opens one empty row at the playhead
and everything after it in that channel arrives one row later. Delete removes the row at the playhead and
everything after it arrives one row earlier. Rhythm is edited as spacing.

The mock had no screen, which forced the rest: the edit is always at the playhead, one row at a time, on one
channel unless you ask for more, with no cursor and no selection. Insert and delete are opposites, so you
press, listen to the next pass, and press the other one if it got worse. The pattern never changes size: an
insert pays for its row by dropping the last one.

A caution that belongs with it: the mock's version passes its unit tests but its play-test list is entirely
unticked. Nobody has yet judged this way of editing by ear.

## 2. What the Tracker does today

**There is no row insert and no row delete.** Nothing in `components/machine_tracker` shifts cells along a
channel. The editing that exists is the recorder built on 12-25, and all of it changes cells in place:

| What | How it is reached | What it does to rows | Where |
|---|---|---|---|
| A played note | TR1 while punched in | Writes one cell on the nearest row. A note already there is replaced | `tracker.c:537-570` (`cell_write`), `595-614` (`rec_locate`), `756-764` |
| A note let go (looped sample) | TR1 released while punched in | Writes "volume 0" on that row if it holds no note | `tracker.c:552-556` |
| First pass of a take | TR2 tap to punch in | Empties the picked channel's cells as the playhead reaches them, until it comes back to where the punch was | `tracker.c:746-751`, `776-797` (`rec_row`) |
| Hold to erase | TR2 held a quarter of a second | Empties the picked channel's cells for as long as it is held | `tracker.c:1351-1369`, `753`, `776-797` |
| Clear | header item CLEAR | Empties the picked channel inside the loop window, or in the sounding pattern when no loop is on | `tracker.c:684-697`; `tracker_menu.c:656` |
| Undo | header item UNDO | Swaps the picked channel of every pattern with the copy taken before the last take, erase hold or Clear. The same press again swaps back | `tracker.c:617-649`; `tracker_menu.c:655` |
| Add Pattern, Copy Pattern | Setup rows | A whole 64-row pattern is added at the end of the song, empty or a copy of the sounding one | `tracker.c:700-734`; `tracker_menu.c:731-733`, `795-799` |
| New From This | Setup row | Keeps the samples, leaves one empty pattern | `tracker.c:713-714` |

So a cell can be written, replaced or emptied, and a pattern can be added, but nothing moves. The recording
spec said as much: "Not proposed for now: stepping to a single row while stopped and deleting that one note.
That is the start of a step editor" (`plans/tracker-recording-20261225.md:173`).

Facts in the code that shape any ripple:

- **Only a plain 4-channel MOD can be edited, and its patterns are 64 rows.** `rec_adopt` accepts M.K., M!K!,
  FLT4 and 4CHN (`tracker.c:482-507`); a pattern is 1024 bytes, 64 rows of four 4-byte cells
  (`tracker.c:464-465`); `cell_write` refuses a row above 63 (`tracker.c:539`). A pattern cannot grow.
- **Every edit is made twice**: in the file's image kept in memory, and in libxmp's own copy of the same cell
  (`tracker.c:540-541`). The screen's cell table is a third copy (`vis_set`, `tracker.c:516-522`).
- **Only the render task edits.** The audio task and the UI ask; `rec_tick` does the work
  (`tracker.c:737-774`). The UI asks through `tracker_rec_request` (`tracker.c:799`,
  `tracker_priv.h:229-230`), and the bench asks through `rcmd` (`tracker.c:1703-1707`).
- **Song-steering effects stay in their cell.** A position jump, pattern break, speed or tempo change,
  pattern loop or pattern delay is kept where it is when a take, an erase or Clear empties the cell
  (`fx_song`, `tracker.c:528-534`).
- **The loop is a window of rows over the whole song.** It can cross from one pattern into the next
  (`tracker.c:461`, `590`). It hides nothing and owns nothing.
- **The renderer is ahead of what you hear.** About 70 ms with a channel picked by the comment at
  `tracker_priv.h:178-179`; the 12-26 bench note in the recording spec measured the lead at about 46 ms. A
  row at 125 bpm, speed 6 lasts 120 ms. `trk_vis_now` gives the sounding row (`tracker.c:416`);
  `trk.cur_row` is the renderer's.
- **One row is emptied ahead of the renderer and may be put back** (`clear_ahead` and `ahead_restore`,
  `tracker.c:650-675`). It is remembered by pattern and row number.
- **Undo is one step and one channel.** The copy holds the picked channel of every pattern
  (`tracker.c:459`, `617-634`), not the whole module as the draft section of the recording spec says
  (`plans/tracker-recording-20261225.md:170`).
- **The encoder's items.** With a channel picked on an editable module the header shows PLAY / UNDO / CLEAR /
  SMP / SAVE. The turn walks them and the press does the selected one. On SMP the press grabs the turn, which
  then steps through samples until the next press (`tracker_menu.c:376-384`, `652-667`, `676-697`).
- **A request punches out.** Undo, Clear and the pattern actions end a running take first
  (`tracker.c:765-769`).

One thing to know before reading the user guide: `docs/machines/tracker.md` does not mention the recorder at
all. Its controls table still gives TR2 as the loop and the encoder as scrub, which is no longer true while
a channel is picked.

## 3. The philosophy on the Tracker's controls

The mock had a computer keyboard and two strips of LEDs. The Tracker has two trigger buttons, an encoder,
four knobs and a screen that shows the pattern. Some of the idea carries over unchanged, some needs a new
shape, and some has no place here.

### Carries over directly

- **One channel at a time.** The mock rippled one track and left the other alone; that is what lets a part be
  slid against the rest. The Tracker already has the picked channel on knob 5. A ripple acts on that channel.
- **At the playhead.** The mock edited the row being heard. The Tracker's equivalent is the sounding row, the
  one on the screen's middle band.
- **A fixed pattern with a loop as a window on it.** This is the same structure in both. The mock's pattern
  is always 64 rows and its loop length is a window that hides rows without erasing them. A MOD pattern is
  always 64 rows and the Tracker's loop is a window over them. In both, an insert has to drop a row
  somewhere, and in the mock that is the pattern's last row, not the loop's.
- **Insert and delete as exact opposites**, apart from the row that falls off the end and the row that is
  deleted.
- **The note's end is its own cell.** In the mock a note-off is a separate cell, so a row inserted inside a
  held note lengthens it. The Tracker writes "volume 0" on the row where a looped sample is let go, so the
  same thing happens here for free.
- **Edits are gated.** The mock only edits while record is armed. Here the items only exist while a channel
  is picked on an editable module (`items_on`, `tracker_menu.c:384`), which is the same kind of gate.
- **Undo.** A ripple touches one channel of one pattern, which is inside what the existing undo copy holds.
  Taking the copy before a ripple makes it undoable with no new storage.

### Needs adapting

- **The control.** The mock used two keys. Proposal: one more header item, **ROW**, that grabs the turn the
  way SMP does. Press to grab; a click clockwise inserts a row at the sounding row, a click counter-clockwise
  deletes one; press again to let go. The opposite edit is then the opposite turn, which is the mock's "press
  the other key" in one hand. The alternative is two plain items, INS and DEL, each one press. That is simpler
  to build but takes a walk along the header to get from one to the other.
- **Undo depth.** The mock keeps 64 steps and has no redo. The Tracker keeps one step and redoes on the same
  press. With one step, three clicks of insert followed by UNDO would take back only the last click.
  Proposal: the copy is taken when ROW is grabbed, so everything done until it is let go is one step, the way
  a whole take is one step.
- **Where a ripple stops.** The mock ripples to the end of its 64 rows. The plain translation is: to row 63
  of the pattern the sounding row is in, and row 63's cell is lost. But the Tracker's loop can cross a
  pattern boundary, and then a note pushed off row 63 will not turn up on row 0 of the next pattern. The
  other choice is to ripple to the end of the loop window when a loop is on. That is a different rule from
  the mock's and needs a decision (question 1).
- **Shared patterns.** A MOD can use one pattern at several places in the song. A ripple changes every one of
  them. That was accepted for recording ("it is a tracker") and is the same here.
- **Song-steering effects.** A ripple should move the note, the sample number and the channel's own effect,
  and leave a jump, break or speed effect on its row, as `fx_song` already does for erasing. Otherwise
  inserting a row in one channel would move a pattern break down a row and make the pattern a row longer for
  all four channels.
- **The renderer's lead.** The edit is made by the render task, which at a new module's tempo is less than one row ahead of the ear (more at faster speeds).
  The mock has the same effect without any lead: a row inserted under a moving playhead makes the note just
  heard sound again a row later on that pass, and a row deleted drops the next cell for that pass (example 6
  in the mock's write-up). On the Tracker the choice is between anchoring on the sounding row, so the edit is
  where the eye and ear are, and anchoring on the renderer's row, so nothing already drawn is disturbed.
  Either way the loop is right from the next pass.
- **Bookkeeping that remembers a row number.** The mock has a fault of this kind: a row inserted while a key
  is held during live recording leaves the note without its note-off, because the recorder remembered the
  row and the ripple did not tell it. The Tracker's matching spots are the cell emptied ahead
  (`s_ah`, `tracker.c:469`), the last cell written (`s_lw_pat`, `tracker.c:463`) and the first-pass punch
  position (`s_p1_pos`, `tracker.c:462`). Sending a ripple through `rec_req` would settle all three, because
  a request punches out and restores the cell first (`tracker.c:765-769`). The cost is that a ripple ends a
  running take.
- **All channels at once.** The mock's Shift ripples both tracks together. Here that is a whole row inserted
  or deleted across all four channels. It needs an undo copy of four channels; today's holds one.
- **Feedback.** The mock's only sign was the LEDs stepping along. The Tracker can do better: the scroll shows
  the cells move, and the status line can say `ROW +1` or `ROW -1` for a moment the way it says CLEARED
  (`rec_say`, `tracker.c:467`). It could also name a note that fell off row 63, which the mock cannot.

### Does not apply

- **The dead keys** (`F`, `4`, `8` typing a space) and the mock's open question about them, insert or rest.
  There is no note keyboard here.
- **Step recording and the arrow keys.** The Tracker has no way to step to a row while stopped. The recording
  spec set that aside as the start of a step editor. A ripple while stopped would act on the row where the
  song stopped and nowhere else.
- **A separate drum track and its modifier key.** Knob 5 picks any of the four channels.
- **The loop-length keys and the amber length view.** Knob 7 is the loop length and the screen tints the
  loop's rows.
- **Working blind, taken literally.** The screen shows the pattern. What remains of the constraint is that
  the hands are on the trigger buttons and the eyes are often on the rack, so "at the playhead, one row,
  opposite to undo" is still the right size of edit.

## 4. Proposed changes, smallest first

Each is marked **hostsim** (can be checked in the simulator with `tracker_rec_test` and a byte compare of
the saved file) or **unit** (needs the hardware, usually to judge by hand or ear).

1. **The ripple itself, reachable from the bench only.** One function in the recorder that shifts the picked
   channel's cells from a given row to row 63, in the file's image and in libxmp's copy, leaving
   song-steering effects where they are, then rebuilds the screen's table. Two new requests beside
   `TRK_RQ_CLEAR`, and `insrow` / `delrow` in the `rcmd` list. It takes the undo copy first, so UNDO works.
   **hostsim**: insert moves the cells and loses row 63; delete is the reverse; insert then delete gives the
   original bytes when row 63 was empty; the other three channels and the samples never change; a pattern
   break on the row stays on its row; undo and redo.
2. **The row it acts on.** Decide between the sounding row and the renderer's row (question 5) and make the
   bench case fix it. **hostsim** for which row is chosen; **unit** for whether the doubled or dropped note
   on that pass is acceptable.
3. **The ROW item on the encoder** (or INS and DEL). Grab, turn, let go, following SMP. **hostsim** for the
   logic and a screenshot of the header; **unit** for the feel of the encoder and whether one click per row
   is right.
4. **One undo step per grab.** The copy is taken on the grab, not on each click. **hostsim**.
5. **Say what happened.** `ROW +1` / `ROW -1` on the status line, and the note lost off row 63 if there was
   one. **hostsim** by screenshot; **unit** to judge whether it is readable in passing.
6. **Bring the user guide up to date.** `docs/machines/tracker.md` has nothing on the recorder yet; the
   ripple would go in with it. No check needed beyond reading it.
7. **A whole row across all four channels.** Needs a four-channel undo copy (about 3 KB a pattern in PSRAM
   against today's 768 bytes) and a way to ask for it (question 4). **hostsim**.
8. **Ripple to the end of the loop window, across patterns**, if question 1 goes that way. More cases: the
   window wrapping the song's end, a pattern used twice inside the window. **hostsim**.
9. **Ripple without punching out.** Keeps a take running through the edit, which means moving the three
   remembered row numbers along with the cells. **hostsim** for the bookkeeping; **unit** to find out whether
   anyone wants to do this mid-take.
10. **Stepping to a row while stopped.** The start of a step editor, set aside on 12-25. Listed only so it is
    clear where this road leads. **unit**, and a plan of its own first.

Items 1 to 5 together are the mock's idea on the Tracker. Items 7 to 10 are extensions and each waits on an
answer below.

## 5. Questions for Arlo

1. **Where does a ripple stop?** At row 63 of the pattern, as in the mock and in Impulse Tracker, with that
   row's cell lost? Or at the end of the loop window when a loop is on, so nothing outside the loop moves and
   a loop across two patterns behaves as one stretch?
2. **The control.** One ROW item that grabs the turn (clockwise inserts, counter-clockwise deletes), or two
   items INS and DEL? Or should it be somewhere else entirely?
3. **Undo.** Is one step still enough once there is row editing? If so, is "everything done while ROW is
   grabbed is one step" the right size, or should each click be its own step?
4. **One channel or the whole row?** The mock's default is one track, with a modifier for both. Is the picked
   channel alone enough to start with? If the whole row is wanted too, how should it be asked for?
5. **Which row, and what you hear on that pass.** Anchor on the sounding row, accepting that the note under
   the playhead may sound twice after an insert, or the next one be missed after a delete, for that one pass?
   Or should the edit hold off until it can land cleanly?
6. **Effects.** Agreed that jumps, breaks and speed changes stay on their row while everything else in the
   cell travels with its note?
7. **During a take.** Is it fine that a ripple punches out, like Undo and Clear do?
8. **The row that falls off.** Lost quietly as in the mock (UNDO brings it back), or named on the status
   line?
9. **Has the idea earned it yet?** The mock's row editing has not been play-tested. Would you rather play the
   mock for ten minutes before any of this is built, or let item 1 and the bench stand in for that?
