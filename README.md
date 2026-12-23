# **CTAG Strämpler** — multi-machine fork

A fork of [ctag-fh-kiel/ctag-straempler](https://github.com/ctag-fh-kiel/ctag-straempler)
that turns the Strämpler eurorack module into a **multi-machine instrument**:
one core owns the hardware (audio transport, 8 CV in, 2 gates, SD sample pool,
display, WiFi/REST) and hosts swappable "machines" selected at runtime.
Active development is on the [`v09-machines`](../../tree/v09-machines) branch.

## 📖 Machine documentation

**[docs/machines](docs/machines/README.md)** — one page per machine with live
screenshots, feature breakdowns, and control tables, plus the
[common concepts](docs/machines/common.md) (the CV matrix and knob takeover,
the module-wide clock, the shared button line and knob strip, the sample
pool, encoder grammar, the web page and its lock, broadcast/bounce, boot and
the starter card).

| Machine | One-liner |
|---|---|
| [Sampler](docs/machines/sampler.md) | Two-voice clock-synced loop recorder — CV matrix, quantized crop windows |
| [Looper](docs/machines/looper.md) | 4-track clock-synced RAM looper |
| [Slicer](docs/machines/slicer.md) | Any-length slicer (grid / transient / `.ot`), streamed tails |
| [Granular](docs/machines/granular.md) | 16-grain cloud |
| [Glitch](docs/machines/glitch.md) | Live-input stutter / beat-repeat |
| [Drums](docs/machines/drums.md) | 4 pads × 2 choke layers, master DJ filter, per-pad reverb sends |
| [Deck](docs/machines/deck.md) | Tempo-syncing track player — one deck of the DoubleDecker engine, clock-locked varispeed, BPM analysis on load |
| [DoubleDecker](docs/machines/dualdeck.md) | Two synced decks + crossfader + per-deck DJ filters (the same engine as Deck) |
| [Tracker](docs/machines/tracker.md) | MOD/XM/IT module player (libxmp) with performance loop + scrub |
| [Freesound](docs/machines/freesound.md) | freesound.org search / preview / download, from the panel or the web page |
| [Radio](docs/machines/radio.md) | Internet radio (icecast MP3, any rate, live-resampled) |
| [Synth](docs/machines/synth.md) | Mono VA/FM/wavetable voice — 1V/oct, ADSR, filter, LFO, patches |
| [Keys](docs/machines/keys.md) | Tonal instrument sampler — pitched playback with sustain loop |
| [Tape](docs/machines/tape.md) | Single-track tape recorder/editor — big-waveform crop UI, FX printed to tape |
| [Editor](docs/machines/editor.md) | Sample editor on the panel or the web page (normalize / reverse / fade / trim / crop / slice), audition with TR1 |
| [Groove](docs/machines/groove.md) | Drum machine (808 / 909) plus two 303-style bass lines |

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
- **OTA updates**: `tools/ota.sh` flashes over WiFi in ~14 s, with rollback.
- **Starter card**: [`card/`](card/README.md) is what goes on a blank SD card
  (`tools/make_card.sh` zips it); the firmware makes the folders itself. A
  `bootlogo.bmp` on the card is shown as the boot screen; without one the
  module shows a text boot screen.

Build and hardware notes live in [CLAUDE.md](CLAUDE.md); flashable snapshots
of every milestone are in [`bin/`](bin/).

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
