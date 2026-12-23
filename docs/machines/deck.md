# Deck

**Tempo-syncing track player.** Streams long tracks from SD and locks their
beat to the module clock — a turntable that always plays in time with the
rack. Deck is the DoubleDecker engine running with one deck, so the two
machines share their transport, loops and sync.

![Deck live](img/deck-live.png)
![Deck setup](img/deck-setup.png)

## Features

- **Beat-level lock**: varispeed playback follows the clock, and the track's
  beat is counted against the clock's own pulse count, so the beat lands on
  the clock's beat at any Clock PPQ setting. With Sync off the track runs
  free.
- **Quantized transport**: with a locked clock, starts and stops land on the
  next bar. With no clock they happen at once.
- **BPM + beat-grid analysis**, cached in the track's sidecar. With Auto BPM
  on, a track that has no tempo yet is analyzed when it is loaded. Analysis
  only runs while the deck is stopped, and the Live page shows its progress.
- **Loop** — streamed beat-ladder loops (1/4 to 256 beats, in doublings),
  anchored on the beat at or before the playhead. Length and window moves
  are scheduled seamlessly and keep the loop on the clock.
- **Resync gesture**: hold TR1 + TR2 together and let go on the beat; the
  track slides to the nearest beat and the lock point moves with it.
- Feel (x0.5 / x1 / x2, saved per track) for a tempo found at half or
  double; BPM and Grid Nudge for correcting the grid by hand.
- Live page: track name, a state line (PLAY / ARM / STOP or LOOP n, track
  BPM, length), the clock tempo top right (green when locked), and the
  transport bar — grey waveform, white playhead, border blue when stopped,
  amber while waiting for the bar, green when playing. While looping the
  box shrinks to frame the loop window.
- **Sync-lag meter** under the waveform: a hairline with the centre on the
  clock and ticks every 5 ms out to ±15 ms. The marker shows where the
  deck's beat sits against the clock (right = late), green inside 2 ms,
  amber outside. It is blank unless the deck is playing, synced and locked.
- Along the bottom: a **TR1 / TR2 button line** saying what each button
  does right now, with a status word at the right (LOCK, NO CLOCK, FREE,
  HALF, DOUBLE), and under it a **knob strip** for K5–K8 with each knob's
  job, value and a white tick where a knob has not caught its value yet.

## Controls

| Control | Function |
|---|---|
| TR1 | Tap = start on the bar (restart if playing), hold = stop on the bar |
| TR2 | Press = loop on/off, hold = momentary loop (ends on release) |
| TR1 + TR2 held | Resync on release |
| Encoder turn | Synced and locked: phase nudge. Otherwise: one-bar scrub |
| Encoder press | Track browser (not while the track plays) |
| Encoder long | Live ↔ Setup |

The button line reads START / RESTART for TR1 (STARTS ON BAR, STOPS ON BAR
while it waits) and LOOP n for TR2, on an amber plate while the loop is on.
TR2 shows NO GRID when the track has no tempo yet (a loop needs one) and
FINDING n% while analysis runs. A loop can only be engaged while playing;
a restart or a stop leaves the loop.

Knob defaults (CV Matrix): K5 speed (synced: x0.5 below a quarter turn, x2
above three quarters, x1 between; Sync off: 0.5x to 2x with a flat spot at
noon), K6 loop window, K7 loop length, K8 DJ filter (noon = bypass, left =
low-pass, right = high-pass). The loop pair only acts while a loop is
engaged. Speed and filter wait until the knob crosses the current value.

## Setup

Track, Sync, Clock Src, Clock (PPQ), Loop Len (the same value as the loop
length knob; default 4 beats), Loop Release (catches up: leaving a loop
jumps to where the track would have been; stays: it plays on from the
loop), Track Loop (on: the track wraps at its last whole beat; off: it
stops at the end), Feel (x0.5 / x1 / x2, saved per track), BPM, Grid Nudge
(2 ms steps, within one beat), Analyze (stopped deck only), Auto BPM,
CV Matrix.

Clock Src and Clock edit the module-wide clock, not a Deck setting.

## Tips

- Deck audio can be rough for a while after boot and after scrubs (ring
  refill and relock) — judge sync only after it settles.
- Fresh uploads have no tempo yet: load the track and leave it stopped
  until the analysis finishes.
- The web file browser can load a track straight into Deck.
