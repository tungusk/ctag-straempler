# Common concepts

Conventions every machine shares. Panel context: **8 CV inputs** (CV1/CV2 are
1V/oct-scaled jacks, CV3/CV4 jack-only, CV5–CV8 are jacks with a knob each —
the knob is a summed **offset** on its jack, not an attenuator), **TR1/TR2**
gate inputs (active low; each also has a panel button), one **encoder** (turn / press / long-press), a **GAIN**
knob (the input level), stereo **line in/out** (no CV/gate output — the output is audio only).

## Encoder grammar

- **Turn** — move / adjust. **Press** — select / toggle / small option sets
  cycle in place. **Long press** — switch page (usually Live ↔ Setup).
- **Setup pages** share one framework: option rows cycle on press, numeric
  rows open a `[ bracketed ]` edit (turn changes, press closes), `>` rows are
  actions or sub-pages. The top-right **Machine** affordance jumps to the
  machine selector.
- **Text entry** (sample names, Freesound searches, WiFi settings) is done on
  the panel too: turn picks a character, press enters it, `<` deletes, `^`
  cancels, `=` accepts. A long press enters the character uppercased.

![Setup framework](img/synth-setup.png)

## Screen conventions

**Colours** mean the same thing on every machine: **red** = recording,
**green** = playing, **blue** = stopped, **amber** = waiting or armed (for
the next beat, bar or pulse).

Many machines end their Live page with the same two rows
(Deck, Slicer, Tracker and Groove;
Tape draws its own version of both):

- **Button line** — two cells labelled `TR1` and `TR2` that say what a press
  of each button (or a gate at its jack) does *right now*, in the colour of
  what is going on. A hint drawn as black text on a coloured block means that
  function is on. A small status word can sit at the right end.
- **Knob strip** — four cells for K5–K8, left to right: what each knob is on
  at the moment, its value, and a bar. The bar is the *parameter*. While a
  knob has not picked its parameter up yet (see Knob takeover), a **white
  tick** on the bar shows where the physical knob sits, so you can see which
  way to turn. A cell lights up briefly when its value moves, and a thin line
  under the bar shows where a CV is currently pushing the value.

Sampler, Drums, Synth, Radio, Freesound and Editor have their own Live
layouts without these rows.

## CV matrix

Every machine that reads CV has a **CV Matrix** page (in its Setup). Each
destination (cutoff, level, slice, loop window, FX amounts …) picks a source
— CV1–CV8 or off — and either follows it **absolutely** (the knob *is* the
value) or adds it as an **offset** with an amount (-100 to +100 %; turning the
amount past +100 makes the row a `knob`, the absolute kind). The four panel
knobs appear as ordinary sources (CV5–CV8), so any destination can be re-aimed
at any knob. Each machine's defaults are listed on its page. The CV channel
the clock is using never takes over a destination.

## Clock and grid

One **module-wide clock** serves every machine; a machine's own Setup rows
for clock source, PPQ and BPM write through to the one shared setting, and
the web CLOCK card edits the same values. A preset never changes it, and the
lock survives a machine switch.

- **Source** — CV1–CV8 (default **CV4**), `AUDIO` (the line input, see
  below), `INT` (the module's own clock at a set BPM) or `OFF` (never
  locks). The panel offers those; the web CLOCK card also lists TR1 and TR2,
  which otherwise stay free for each machine's transport.
- **PPQ** — pulses per beat: 1, 2, 4 (default) or 8.
- **BPM** — the internal clock's tempo, 20–300, default 120.
- **Auto fallback** (off by default) — the internal clock stands in when the
  external source has been quiet for about 2 s (at once if it has never
  pulsed), carrying on at the tempo the source was last locked to, and hands
  back on the source's next pulse.

The detector locks to pulses with guards against ghost edges and octave
errors. Machines show the locked BPM and derive grids, quantized loops and
synced transports from it.

**The line input as a clock.** With the source on `AUDIO` the clock comes from
the beat listener, set by **System → Settings → Listen** (or the same row on
the web GLOBAL card):

| Listen | What it follows |
|---|---|
| `OFF` | nothing |
| `PULSE` / `KICK` / `FLUX` | onsets in the input: any hard pulse, low-band (kick) hits, or broadband transients |
| `GROOVE` | the tempo of the music, as a steady predicted grid that holds through dropouts |
| `SYNC L` / `SYNC R` | a plain sync pulse train on the left / right input (one pulse per rising edge, counted at the clock's PPQ). That side is removed from the audio and the other side feeds both channels |
| `AUTO` | a sync signal on either side if there is one, otherwise the music's tempo as `GROOVE` does |

Picking `SYNC L`, `SYNC R` or `AUTO` also sets the clock source to `AUDIO`,
and picking `AUDIO` as the source with Listen off switches it to `AUTO`.
**ClkOut** (same page) replaces the left or right *output* with a short
pulse on each beat, for syncing other gear from an audio jack.

## Sample pool

One pool on SD: `usr/` plus the `REC/`, `LOOPS/`, `SLICES/`, `DRUMS/`,
`KEYS/` and `TAPE/` folders (and `TRACKER/` for modules). `.RAW`, `.WAV` and
`.AIFF` play natively; MP3 and other rates/depths are converted once on import
(on upload, or for files copied to the card, with **rescan** on the web
Import / Convert card). Ids
are extension-less, up to **31 characters**, letters, digits, `_` and `-`.

New takes are numbered: recordings `REC_NNNN`, bounces `BNC_NNNN`, Tape
takes `CUT_NNNN` (whole take) and `TLP_NNNN` (a cropped loop), Tape card
recordings `TAP_NNNN`.

![Sample browser](img/browser.png)

The **browser** (encoder press in most machines) opens on folders: `ALL/`
(every sample, newest first), `POOL/` (`usr/`) and one per pool folder. Turn
to browse, press to open a folder or load, long-press to cancel.

## Knob takeover

A knob mapped absolutely in the CV matrix doesn't jump a setting the moment a
machine starts or a patch loads. Each destination uses one of two rules:

- **Grab** — the knob does nothing until it **moves** (about 3 % of its
  travel), then the value jumps to the knob. The default; Synth and Sampler work
  this way.
- **Catch** — the knob does nothing until it reaches or **crosses** the
  current value, so there is no jump at all. Used where a jump would be loud
  (the filter on the decks and Tracker) and on Groove's knobs.

Tape adds a **scaled first turn** for Scrub and Length after a take: the
value starts from its home position wherever the knob happens to sit, and
once the knob moves, the travel left in that direction is stretched over the
range left on that side, so nothing jumps. When the knob reaches an end stop
(or the two meet) it is the plain full range from then on.

Where a machine puts a filter on the knobs, cutoff is on K8 with resonance
beside it on K7 (Drums, Synth, Tape).

## Web interface

`http://<ip>/` or `http://<hostname>.local/` serves one page of cards. The
hostname is `stramp` on the starter card and `ctag-modular` when none is set;
change it on the GLOBAL card.

- **Panel** — live screen mirror, encoder and trigger buttons, CV knobs and
  jacks (drag to inject CV).
- **Machine** — the active machine's settings (only what you change is sent),
  its CV matrix and FX, plus cards some machines add (Radio, Editor,
  Freesound). The cards follow a machine switch made on the panel.
- **Clock**, **Keyboard** (soft MIDI / QWERTY), **Global** (the panel's
  System → Settings screen: hostname, WiFi, API key, Remote, Web Lock,
  Listen …) and **System** (DSP load and memory readouts). Firmware updates
  go through a script, not the page (see Firmware images below).
- **Files** — the pool: rename, move, delete, download, and **load the
  selected sample into the active machine** (with a slot picker on machines
  that have voices, decks, pads or zones). Upload converts anything in the
  browser; **Import / Convert** rescans the card.
- **Bounce** and **Broadcast** (below).

### Web lock

A shared key keeps strangers on the same network off the page (at a gig, for
instance). Type a key into **Web Key** on the GLOBAL card and save, then turn
**Web Lock** on — there, or on the panel under System → Settings → Web Lock.
The key itself can only be set from the web page, and the lock does nothing
while no key is set (the row reads `ON (no key)`).

With the lock on, the page still loads but asks for the key once and keeps it
in a cookie; every other request — settings, files, remote control, OTA —
is refused without it (scripts send it as an `X-Key` header; `tools/ota.sh`
reads it from `STRAMP_KEY`). It is plain HTTP, so the key crosses the network
in the clear: this keeps a crowd out, not an attacker. If the key is
forgotten, turn Web Lock off on the panel.

## Broadcast & bounce (any machine)

- **Bounce** — record the machine's *output* to a new `BNC_` pool take
  (web BOUNCE card, the Bounce row in System → Settings, or
  `POST /bounce/start|stop`). It keeps running across a machine switch.
- **Broadcast** — live streams on port 8000: `/` stereo WAV, `/live.mp3`
  96k mono MP3 (icecast-style), `/in` + `/in.mp3` the same taps on the
  **line input** (streaming bridge). One listener at a time. Off by default:
  turn it on with the Broadcast row in System → Settings or on the web page.
- **Icecast push** — the module can act as a *source client*, pushing the
  output as MP3 to an icecast mountpoint (web BROADCAST card → PUSH).
  Note: MP3 encoding is not realtime while Radio is playing.

## Settings and safety

Each machine remembers its settings (autosave) across switches and reboots.
Settings and the autosave are written with a backup copy; if power is cut
in the middle of a write, the next boot restores the backup.

## Firmware images

A release carries two images of the same firmware, because the ESP32 chip
on the module comes in several revisions:

- **rev 3** — for chip revision 3 and later. All twelve machines.
- **all chips** — runs on every revision. Everything except Groove, which
  needs the fast memory that only the newer chips leave free.

The version on the boot screen and on the web page's System card ends in
`[rev 3 chips]` or `[all chips, no Groove]`, and the System card shows the
chip's revision. The release's two scripts read the revision and pick the
image themselves: `flash.sh <port>` for a first install over USB, and
`update.sh <ip>` over WiFi. The module also refuses a rev 3 image sent to an
older chip, and stays on what it has.

An update over WiFi lands in the spare slot; the new image is confirmed
after a few seconds of running with WiFi up, and a reset before that puts
the previous one back. In the repo, `tools/ota.sh` sends a development build
the same way.

## Boot and the SD card

The boot screen stays up until the selected machine's own page is ready to
draw, so there is no bare menu in between. If the card has a `bootlogo.bmp`
in its root, that picture is the boot screen; without one the module shows a
text screen instead: the name and firmware version, chip and memory figures,
the card size and the `.local` hostname.

A blank card needs to be FAT32. The **starter card** in the repo's
[`card/`](../../card/README.md) folder holds a `CONFIG.JSN` with placeholder
settings; `tools/make_card.sh` zips it together with a silence file and the
boot logo into `build/starter-card.zip`, to be unpacked onto the card's root.
The firmware creates the pool folders itself.
