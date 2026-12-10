# X0X engine sources (vendored)

Unmodified files from **X0X** by Charles Vestal — https://github.com/charlesvestal/fm1-x0x
at commit 37dbb026c7445a04f01b1c77e23fbdf8d362450e — licensed **GPL-3.0-only** (see LICENSE here).

- `bass303.c/.h` — the TB-303 voice (credits and lineage in the file header).
- `tb3po.c/.h`, `pattern.h` — the TB-3PO acid line generator and the step format it writes.
- The support headers `fastmath.h` and `x0x_param.h` are NOT duplicated here: this component takes them
  from `../machine_beats/x0x` (one copy, so a machine hosting both engines sees one definition).

Keep these files as they are upstream, so a later X0X version drops in. Strämpler-side code
lives one folder up.
