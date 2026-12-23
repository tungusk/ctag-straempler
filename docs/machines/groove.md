# Groove

**Drum machine plus two generated bass / pad lines, on the module clock.**
An 808 / 909 kit on a 16-step grid and two lines (303 voices or pads) that
write themselves, with eight patterns, an arranger that turns one pattern
into a whole track, a mixer and a master section. No samples and no SD in
the sound path; the line input can be mixed in.

![Groove drums](img/groove-drums.png)
![Groove 303](img/groove-303.png)
![Groove mix](img/groove-mix.png)
![Groove setup](img/groove-setup.png)

## Features

- **Drums**: two kits, 808 and 909, 11 tracks x 16 steps each (808: BD SD LT
  MT HT RS CP CB CY OH CH; 909: BD SD LT MT HT RS CP CH OH CR RD). A step is
  off, on or accented. Each kit keeps its own grid and its own sounds.
- **Two lines**, A and B, 16 steps each. A line's voice is `303`, `303 Mod`
  (square wave, full accent, long slide), `Pad` or `Glass` (the pad's other
  voicing). A 303 line is written by a generator from Density / Accents /
  Slides / Root / Scale / Octave / Range and can then be edited step by step
  (note, tie, rest, accent, slide). A pad line plays its root chord, a
  four-chord progression, or the step line. Out of the box A is a 303 and B
  is a pad on four chords.
- **Patterns**: eight slots. A pattern holds the notes — both kits' grids,
  both lines' steps and each line's voice; the sounds (every pot) are shared
  by all of them. A change of pattern lands on the bar line (at once when
  stopped), and a slot never used before starts as a copy of what was
  playing. **Chain** plays patterns 1 to N in turn, a bar each.
- **Beat bank**: 36 named beats (House, Deep, Disco, Techno, Electro, Amen,
  2-Step …) that fill the drum grid of both kits, plus **Random**, a
  generated beat whose busyness follows **Beat Density**. The beat tag on
  the drum page reads `own` once the grid is no longer a bank beat.
- **Arranger**: with a section length set, the eight patterns play as an
  arc — Intro, Main, Break, Peak, Main2, Down, Peak2, Outro (intro, break,
  down and outro at half length). Parts rest and come back, fills, gaps and
  snare builds lead into the changes, the two peaks borrow a pad line as a
  second 303, and the 303 lines get rewritten along the way. Options add
  risers and other punctuation sounds, drum-bus moves, a slow cutoff sweep
  on the 303s, and a new track (new feel, swing, beat and key) each time
  round.
- **Step loop** on TR2: holds everything, the drums, or one line in a window
  of steps while the song carries on underneath.
- **Mixer**: faders for Drums, 303 A, 303 B, Master and the line Input, and
  an output meter. The **line input** joins the mix through a gate: open,
  ducked by the kick, or opened by the steps of a hat row or a line.
- **Master**: compressor, kick-keyed pump and a DJ filter (one knob, LP one
  way and HP the other, off at the centre), with a detail page behind them.
  Two FX slots (FX1, FX2 in Drum Setup) follow on the whole mix.
- **CV matrix** (hub > CV Matrix): offsets onto both engines, live on every
  page — see [Common concepts](common.md#cv-matrix).
- **Record to card**: the hub's Record row records the output as a `BNC_`
  take, started and ended on a bar line so a take is a whole number of bars.
- If a busy beat would run the audio late, Groove leaves out some drum rows
  until there is room again; the drum page's header reads `THIN` while it
  does.

## Pages

Groove has four pages, and a **long press** of the encoder walks them in a
ring: lines > mixer > hub > drum grid > lines. It opens on the line page.

- **Drum grid** — the kit's 11 rows, the playhead above them. The cursor
  sits on a track name (turn = next track, press = into its steps) or on a
  step (turn = along the row, press = off > on > accent; off either end
  comes back to the name). Turning past the first or last track reaches two
  tags in the header: the **pattern** tag and the **beat** tag. Press a tag,
  then turn: the pattern tag asks for the neighbouring pattern, the beat tag
  walks the bank and, past its end, makes a new Random beat on every click.
- **Lines** — the two lines as note bars with accent and slide rows under
  them. The cursor stops on the pattern tag, then for each line on its name
  (press = a new generated line), `NT` (press into the steps; press a step,
  then turn = its pitch along the line's scale, down through tie to rest),
  `AC` and `SL` (press a step = accent / slide on or off). A pad line that
  plays chords shows them as boxes and has only its name as a stop. The
  line under the cursor is the selected one.
- **Mixer** — turn moves the selected fader, press selects the next one.
- **Hub** — the Setup page, see below.

The three play pages share one line above the knob strip that says what a
press of TR1 and TR2 does right now, and what the recorder is doing.

## Controls

| Control | Function |
|---|---|
| TR1 tap | Start, or restart on the one (`START` / `RESTART`) |
| TR1 hold (~0.5 s) | Stop |
| TR2 tap | Step loop on / off |
| TR2 hold (~0.5 s) | Step what the loop holds: all > drums > line A > line B |
| Encoder turn / press | Per page, see above |
| Encoder long | Next page: lines > mixer > hub > drum grid |
| K5–K8, drum grid | The cursor track's first four pots (named on the strip) |
| K5–K8, lines | The selected line's Cutoff, Reso, EnvMod, Decay (a pad: Cutoff, Reso, Motion, Spread) |
| K5–K8, mixer | Drums, 303 A, 303 B, Master |
| K6 / K7, loop on | Loop position in the bar / loop length |
| CV1 / CV2 | Transpose line A / line B, 1 V/oct |
| CV3 | Beat Density (0 V = no change) |
| CV4 | Line A note density — nothing while CV4 is the clock source, which it is by default |

TR1 and TR2 do the same on every page. The four knobs belong to whichever
of the drum grid, the line page or the mixer was entered last, and stay
with it while the hub is up.

**Knobs catch.** A knob takes a value over only after it has been turned
and has reached (or passed) the value it is aimed at, so arriving on a page,
moving the cursor to another track or selecting the other line never jumps
a sound. Until then the strip shows a white tick where the knob stands. See
[knob takeover](common.md#knob-takeover). Turning a mixer fader with the
encoder lets its knob go until it catches again.

**The step loop.** A tap on TR2 holds the pattern in a window that starts
at the step playing when the button went down, and the next tap lets it go.
The window is shown in amber along the playhead and the TR2 text turns into
an amber badge. While the loop is on, K6 and K7 leave their page jobs and
become **Pos** (where the window sits in the bar) and **Length** (1/64,
1/48, 1/32, 1/16, 1/8, 3/16, 1/4, 3/8, 1/2, 1 bar; the three shortest
retrigger a single step); each does nothing until it has been moved a
little, so switching the loop on never jumps either. The loop only comes on
while the transport runs, and stopping ends it.

The CV1–CV4 jobs are the CV matrix defaults and can be moved. Other
destinations: A Cutoff, A Reso, A EnvMod, A Decay, B Cutoff, BD Decay, BD
Tune, SD Tone, Hat Decay, Swing, Drum Lvl, 303 Lvl, Beat (the bank laid
along the CV) and Transpose (both lines).

## Clock

Groove plays on the [module clock](common.md#clock-and-grid), and **an
external clock is the transport**: with Clock set to a CV jack or `AUDIO`,
Groove starts when that clock locks and stops when it goes quiet. TR1 and
the Run row still work by hand in between. With Clock on `INT` nothing
starts or stops by itself.

A cold start with nothing on the clock jack still plays: until a real clock
has been seen, Groove runs on the module's internal clock, whatever the
auto-fallback setting says. Once a patched clock has locked, that stops
applying, so stopping the clock stops Groove again.

Running with no clock at all, the TR1 text reads `NO CLOCK`.

## Setup

The hub: Clock, Tempo (the module's own BPM; under an outside clock it
shows that clock's tempo), Run, Pattern, Chain, Arrange >, Kit, Swing,
Drums (on / off), Lines (on / off), Loop Holds (all / drums / line A /
line B), Loop Release (`catches up`: the song is where it would have been;
`stays`: it goes on from the loop), Pattern Tools >, Record, Input Level,
Input Gate (Open, Kick Duck, Closed Hat, Open Hat, Line A, Line B),
Master >, CV Matrix >, Drum Setup >, Line Setup >.

- **Arrange**: Section Length (OFF, 8, 16, 32, 64 bars; switching on starts
  at 32), New Track Each Round, Sound Effects, Drum Moves (OFF / Low / Mid /
  High), Filter Sweep. While the arranger is on, Chain is ignored and the
  pattern tag shows the section and its bar count.
- **Pattern Tools**: Copy Pattern, Paste Pattern, Clear Pattern (press
  twice; it empties both grids and both lines), New Beat, Beat Density. They
  act on the pattern that is playing.
- **Master**: Comp, Pump, DJ Filter, Detail > (Pump By, Limiter, Threshold,
  Ratio, Attack, Release, Makeup, Comp Mix, Filter, Cutoff, Reso).
- **Drum Setup**: Track, that track's pots by name, FX1, FX2, Clear Track
  (press twice).
- **Line Setup**: Line, Voice, then what the voice uses — for a pad: Pad
  Plays (Root / Prog / Line), Chord Length, Pad Attack, Pad Release; for a
  generated line: New Line, Density, Accents, Slides, Offbeat Chance,
  Octave, Range — plus Playing, Root, Scale and the voice's pots by name.

**Record**: press once to arm; the take starts on the next bar line. Press
again and it ends on the next bar line. With the transport stopped both
happen at once. The button line shows `REC ARMED`, the bars recorded so
far, and `REC ENDS`. Leaving Groove ends a take.
