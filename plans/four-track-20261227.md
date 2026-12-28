# Looper into a four-track card recorder: first page

Written 2026-12-27 after Arlo's "thinking about trying to change it into a 4-track card recorder". Nothing is
built. This is what was measured, a first shape, and what has to be decided before building.

## Can the card do it? Measured on the unit, 12-27

The worry was reading and writing the card at once. Test: the Sampler playing two long stereo files from the
card (24 MB and 48 MB, whole length, so really streaming) while the module's output was recorded to the card
for 60 s.

- Sampler starved blocks: 0 on both voices. Recorder dropped chunks: 0 of 85,435. Audio task peak about
  1.05 ms of its 1.45 ms, the same as without the recording.

That is two stereo reads plus one stereo write, about 530 KB a second. Four mono tracks with one being
recorded is three mono reads plus one mono write, about 350 KB a second, so there is room. Not measured: a
long session (the card filling, a fragmented card), and four separate files open at once.

## A first shape (a proposal, not decided)

- Four mono tracks, each its own WAV on the card, in one folder per song. No length limit but the card.
- One track records at a time from the line input (left, right, or both mixed) while the others play.
- Tape-style transport: TR1 play / stop from the start or the locate point, TR2 punch in and out on the
  selected track. The encoder picks the track, as the Looper does now.
- Per track: level, pan, mute. The Looper's four-lane screen is a good start: a lane per track, the playhead
  across all four, the selected lane on a white plate, red only on the track that is recording.
- Reuses what exists: the Sampler's reader (one task owns the card), the recording service, the Looper's
  screen and its bounce (four into one, to free three tracks).

## What it would not be

- Not a looper: nothing repeats unless a loop is set. A loop over a stretch of the song (for overdubbing a
  part until it is right) could come second.
- Not clock-following: a recording plays back at the speed it was made. It can start on the bar.

## To decide

1. The use case Arlo had in mind (his message of 12-27 broke off before it).
2. A song of minutes recorded track by track, or bar-length loops that happen to live on the card?
3. One mono track per pass, or the stereo input onto two tracks at once?
4. Does it replace the Looper in the list under the same name, or arrive as a new machine?
5. Should it be able to record the module's own output from another machine (a take from Groove onto track
   1), which would need the "bounce" path, or only the line input?
