# **CTAG Strämpler** — multi-machine fork

A fork of [ctag-fh-kiel/ctag-straempler](https://github.com/ctag-fh-kiel/ctag-straempler)
that turns the Strämpler eurorack module into a **multi-machine instrument**:
one core owns the hardware (audio transport, 8 CV in, 2 gates, SD sample pool,
display, WiFi/REST) and hosts swappable "machines" selected at runtime.
The default branch, [`v09-machines`](../../tree/v09-machines), is at the latest release.

## 📖 Machine documentation

**[docs/machines](docs/machines/README.md)** — one page per machine with live
screenshots, feature breakdowns, and control tables, plus the
[common concepts](docs/machines/common.md) (the CV matrix and knob takeover,
the module-wide clock, the shared button line and knob strip, the sample
pool, encoder grammar, the web page and its lock, broadcast/bounce, boot and
the starter card).

| Machine | One-liner |
|---|---|
| [Sampler](docs/machines/sampler.md) | Two-voice clock-synced loop recorder with CV matrix and crop windows |
| [Slicer](docs/machines/slicer.md) | Any-length sample slicer: grid, transient or `.ot` slices, streamed tails, clocked break play |
| [4Track](docs/machines/fourtrack.md) | Four-track recorder that records to the card |
| [Drums](docs/machines/drums.md) | 4 pads × 2 choke layers, one-shot drum sampler with master filter and kits |
| [Deck](docs/machines/deck.md) | Tempo-syncing track player that can grow a second deck, a track or the line input |
| [Tracker](docs/machines/tracker.md) | MOD/XM/IT module player (libxmp) with live loop, scrub and recording into a MOD |
| [Freesound](docs/machines/freesound.md) | Freesound.org search / preview / download, on the panel or the web |
| [Radio](docs/machines/radio.md) | Internet radio: icecast MP3 streams, any rate, resampled |
| [Synth](docs/machines/synth.md) | One voice, its source chosen per patch: oscillators (VA / FM / wavetable) or a pitched sample |
| [Tape](docs/machines/tape.md) | Single-track tape recorder/editor: big-waveform crop UI, FX in the path |
| [Editor](docs/machines/editor.md) | Sample editor: normalize / reverse / fade / trim, audition with TR1 |
| [Groove](docs/machines/groove.md) | 808 / 909 drum machine plus two generated 303 / pad lines: patterns, arranger, mixer, master (rev 3 image only) |

## Web + network features

The module serves its own web page, one page of cards: a **panel** card laid
out like the module (live screen mirror, encoder, triggers, CV knobs and
jacks), the active machine's settings, CV matrix and FX, the module-wide
clock, a keyboard, and a file manager that can **load the selected sample
straight into the active machine**. Upload converts on import (MP3 / any rate
/ any depth → native). Sample names can be up to 31 characters. An optional
**web lock** puts the whole interface behind a shared key.

The **clock** is one setting for the whole module: a CV jack (CV4 by
default), the internal clock, or the **line input** — either a sync pulse on
one side of it or the tempo of the music coming in.

![The panel card: a live screen mirror, the CV matrix with knob entries, the core clock, and the machine selector](docs/remote-tab.jpg)

*The panel card, laid out like the module: live screen mirror, encoder and
trigger buttons, CV knobs and ring-meter jacks (drag to inject CV); beside
it the CV MATRIX (panel knobs are "knob" entries you can re-aim), the
module-wide CLOCK, and the machine selector.*

- **Broadcast** (port 8000): the live output — or the line *input* — as
  endless WAV or 96k MP3, straight into a browser or VLC.
- **Icecast push**: the module can act as a source client, streaming its
  output to an icecast mountpoint.
- **Bounce**: record any machine's output to a new pool take from the browser.
- **Updates over WiFi**, with rollback if the new image does not come up.
- **Starter card**: [`card/`](card/README.md) is what goes on a blank SD card
  (`tools/make_card.sh` zips it); the firmware makes the folders itself. A
  `bootlogo.bmp` on the card is shown as the boot screen; without one the
  module shows a text boot screen.

## Installing

Each [release](../../releases) carries two images, because the ESP32 on the
module comes in several chip revisions: **rev 3** (revision 3 and later, all
twelve machines) and **all chips** (any revision, everything except Groove).
The release's scripts read the chip and pick the image themselves:

- `./flash.sh <serial port>` — first install, over USB (needs `esptool.py`)
- `./update.sh <ip>` — update over WiFi

`starter-card.zip` is what goes on a blank FAT32 SD card.

How the firmware is built, with the exact toolchain, is in
[docs/BUILD.md](docs/BUILD.md). Hardware notes live in [CLAUDE.md](CLAUDE.md);
flashable snapshots of earlier milestones are in [`bin/`](bin/).

## Hardware

**Building the module?** See the companion
[strampler-build-pack](https://github.com/tungusk/strampler-build-pack):
Eagle + KiCad board files for the Antumbra 18 HP redesign, BOMs with 2026
EOL substitutions, and fab/assembly + DIY-kit ordering guides.

Unit-specific corrections in this firmware (CV channel mapping, antenna power)
are documented in [CLAUDE.md](CLAUDE.md).

## Upstream, licenses & credits

This project stands on the original CTAG Strämpler by the
[CTAG team at Kiel University of Applied Sciences](https://www.creative-technologies.de)
(Robert Manzke, Phillip Lamp, Niklas Wantrupp, with panel design support by
David Knop / instruments of things) and [Antumbra](http://www.antumbra.eu/).
The original project README is preserved in
[README.upstream.md](README.upstream.md). A generic display fix from this fork
was upstreamed as [PR #29](https://github.com/ctag-fh-kiel/ctag-straempler/pull/29).

**Licenses** (inherited from upstream, unchanged):
- Hardware: [CC BY-NC-SA 4.0](https://creativecommons.org/licenses/by-nc-sa/4.0/)
- Software: see the [LICENSE](LICENSE) file; vendored components keep their
  own licenses ([shine](components/shine/COPYING) is LGPL, libxmp is MIT)
- Freesound: [API terms](https://freesound.org/docs/api/terms_of_use.html) —
  and mind the license of each sound you use (shown in the sound browser)
