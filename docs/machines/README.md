# Strämpler Machines

The Strämpler firmware hosts swappable **machines** — independent instruments
sharing one core (SD sample pool, TFT + encoder, WiFi/REST, 8 CV in, 2 trig
in, stereo line in/out). One machine runs at a time; switch via
the **Machine** affordance (top right of any Setup page) on the device, or the
web page. Each machine
remembers its settings independently (autosave) across switches and reboots.

Shared conventions live in **[Common concepts](common.md)** — the CV matrix,
the module-wide clock, the sample pool, the browser, knob takeover, the web
page, and the broadcast/bounce services.

| Machine | One-liner |
|---|---|
| [Sampler](sampler.md) | Two-voice clock-synced loop recorder with CV matrix and crop windows |
| [Slicer](slicer.md) | Any-length sample slicer: grid, transient or `.ot` slices, streamed tails, clocked break play |
| [4Track](fourtrack.md) | Four-track recorder that records to the card |
| [Drums](drums.md) | 4 pads × 2 choke layers, one-shot drum sampler with master filter and kits |
| [Deck](deck.md) | Tempo-syncing track player that can grow a second deck, a track or the line input |
| [Tracker](tracker.md) | MOD/XM/IT module player (libxmp) with live loop, scrub and recording into a MOD |
| [Freesound](freesound.md) | Freesound.org search / preview / download, on the panel or the web |
| [Radio](radio.md) | Internet radio: icecast MP3 streams, any rate, resampled |
| [Synth](synth.md) | One voice, its source chosen per patch: oscillators (VA / FM / wavetable) or a pitched sample |
| [Tape](tape.md) | Single-track tape recorder/editor: big-waveform crop UI, FX in the path |
| [Editor](editor.md) | Sample editor: normalize / reverse / fade / trim, audition with TR1 |
| [Groove](groove.md) | 808 / 909 drum machine plus two generated 303 / pad lines: patterns, arranger, mixer, master (rev 3 image only) |

Groove is in the **rev 3** image only; the **all chips** image has the other
eleven (see [Firmware images](common.md#firmware-images)). Looper, Granular
and Glitch are off the roster; their code is still in the tree.

*Screenshots are read back from the live device's display
(`/screenshot`). Refresh them any time with `tools/capture_docs.sh <ip>`.*
