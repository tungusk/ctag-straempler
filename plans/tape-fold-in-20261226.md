# Slicer, Sampler and Looper into Tape: a page to talk over

Written 2026-12-26 for the planning session Arlo asked for on 12-25 ("i think they can probably fold into
tape, but it needs planning"). Nothing here is decided and nothing is built. It is a picture of what the four
machines do today, read from the code, and the questions that would settle a direction. It sits beside the
12-23 "modes, not machines" idea (one current clip, several ways of playing it).

## The four today

| | Tape | Sampler | Slicer | Looper |
|---|---|---|---|---|
| State | live, flagship | live | live | hidden from the list, still compiles |
| Voices | one tape, mono or stereo | two voices | one sample, up to 128 slices | four mono tracks |
| Records | yes: punch or hold, replace or mix | yes: arm with a long gate, starts and ends on the clock | no | yes: starts on the bar, stops itself after 1-8 bars |
| Where the sound lives | memory, 15 / 30 / 40 s | streamed from the card, no length limit | streamed from the card, no length limit | memory, 4 x 8 s |
| Clock | follows the tempo by changing speed | starts and stops on the clock, does not follow tempo | none | records to the bar, does not follow tempo |
| Pitch / speed | speed knob, half / normal / double when locked | speed through zero into reverse, no V/oct | speed, plus quantized V/oct | none |
| Effects | drive, three FX slots, filter | none | filter, reverb | band-pass per track |
| Saves | CUT / TLP files in usr/TAPE, or straight to card | REC files in usr/REC | exports an Octatrack .ot | LOOP files in usr/LOOPS, cannot load them back |
| Size (lines) | about 4,600 | about 2,300 | about 1,560 | about 1,200 |

## What each has that Tape does not

**Sampler**
- Two things playing at once, each with its own level and pan, each on its own gate.
- Speed that passes through zero into reverse.
- Both loops restarted together on the same clock pulse (hold both gates).
- A crop that snaps to the take's own tempo, with a doubled ladder.
- Files of any length, since it streams.

**Slicer**
- Cutting a sample into slices: by grid, by transients, or from an Octatrack file.
- Firing a chosen slice from a trigger, stepping through slices, walking them automatically.
- Pitch from a 1 V/oct input.
- Files of any length.

**Looper**
- Four layers kept apart, each with level, pan and a filter.
- Bounce: mix the four down into the first.

## Where they already overlap with Tape

- Recording that starts and ends on the clock: Sampler, Looper and Tape each have their own version.
- A crop or loop window over a longer recording: Sampler and Tape.
- Loop, one-shot and reverse: Sampler, Slicer and Tape.
- Layering: the Looper keeps four tracks; Tape gets there by overdubbing onto one.
- All four already share the CV matrix, the clock, the file reader, the Setup menu and the browser. Tape alone
  has the FX rack and the scope.

## What folding in could mean

These are three different sizes of the same idea, not a recommendation.

1. **Hand-off.** The machines stay. Switching from Tape to Slicer or Sampler opens the take you just made
   (and back: Tape opens what the other one had loaded). Audio still stops at the switch. Small.
2. **Tape gains the missing abilities as modes.** One machine, one recording, and a play mode decides how it
   is played: as tape (today), as slices (the Slicer's cutting and firing), as layers (the Looper's four
   tracks). The old machines then leave the list. Large, and it lands on the machine you asked me to stop
   adding features to on 12-18, so it would need your say-so.
3. **One shared clip under several machines** (the 12-23 idea). The system owns the recording and the
   playhead; machines are views. The largest of the three.

## What does not fit easily

- **Length.** Tape holds 15 to 40 seconds in memory. Sampler and Slicer play files of any length from the
  card. Folding them in either loses long files, or Tape has to learn to stream for playback (it can already
  record straight to the card, but cannot play such a take back from there as far as I could tell).
- **Two voices.** Tape is one playhead. The Sampler's whole point is two.
- **Internal memory.** About 38 KB was free on Tape on 12-23. A second way of playing inside the same
  machine has to fit in that.
- **Tape's Setup menu** was cut from 44 rows to 22 a week ago. Modes would grow it again.

## Questions for the session

1. Which of the three machines do you actually reach for today, and for what? (If the answer for one of them
   is "never", it can simply leave the list and nothing needs folding.)
2. Slicing: is it something you want to do to a Tape take, or to long files from the card? The first fits
   Tape's memory; the second needs streaming.
3. The Looper is already hidden. Is four separate layers something you miss, or does Tape's overdub cover it?
4. Two voices at once: is that still wanted anywhere, now that the Deck can run a second track?
5. Is the goal fewer machines in the list, or being able to move a recording between them without losing it?
   The first points at option 2, the second at option 1.
6. If only one thing got built first, which would it be: slices in Tape, the hand-off, or removing what is
   unused?

## Not determined while reading

- Whether a Tape take recorded straight to the card can be played back inside Tape.
- The Sampler's longest possible take (it depends on the card).
