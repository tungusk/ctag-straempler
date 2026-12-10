# X0X engine sources (vendored)

Unmodified files from **X0X** by Charles Vestal — https://github.com/charlesvestal/fm1-x0x
at commit 37dbb026c7445a04f01b1c77e23fbdf8d362450e — licensed **GPL-3.0-only** (see LICENSE here).

- `drum808.c/.h` — the TR-808 part: a C99 float port of 8W8 (athousanddetails and Gustavo Lima,
  GPL-3.0); the rim shot is Yoshinosuke Horiuchi's sc808 (MIT); metal-bank speed-ups after
  Optimist (w0ts, GPL-3.0-only). The credits are in each file's header.
- `drum909.c/.h`, `drum909_dsp.h` — the TR-909 part: ported from 9W9 (athousanddetails, GPL-3.0),
  itself after ER-99 (Matthew Cieplak, GPL-3.0).
- `assets909/` — the 909 hi-hat, ride and crash recordings (ER-99 via 9W9, GPL-3.0; see its README).
  To use other cymbals, replace these three WAVs and regenerate.
- `tools/gen_drum_samples.py` — X0X's generator. `gen/x0x_drum_samples.h` and `gen/x0x_drum_tables.h`
  are its output, checked in so the firmware builds without Python. It reads `<its folder>/../assets/909`,
  so to regenerate, run it from an X0X checkout with the WAVs in place:
  `python3 tools/gen_drum_samples.py <this folder>/gen/x0x_drum_samples.h`
- `fastmath.h`, `x0x_param.h` — support headers.

Keep these files as they are upstream, so a later X0X version drops in. Strämpler-side code
lives one folder up.
