# Building the firmware

How the firmware is built today, written down from the working setup on the
development Mac (checked 2026-12-29 against the tree at `ac5fa37`). It is a
record of what is in use, including the parts that are awkward.

## At a glance

| | |
|---|---|
| Framework | ESP-IDF **v4.3.7**, unmodified checkout at `~/esp/esp-idf-v4.3` |
| Compiler | `xtensa-esp32-elf-gcc` 8.4.0, crosstool-NG **esp-2021r2-patch3** |
| ULP assembler | `esp32ulp-elf` binutils **2.28.51-esp-20191205** |
| Python | 3.9.6, the virtualenv `~/.espressif/python_env/idf4.3_py3.9_env` |
| CMake / Ninja | Homebrew's: CMake 4.4.5, Ninja 1.13.2 (IDF 4.3 was written for CMake 3.16) |
| Host | macOS 27.3 on Apple silicon |
| Target | ESP32 (WROVER class, PSRAM), 240 MHz, `-O2` ("optimize for performance") |
| Output | `build/ctag-straempler.bin`, about 2.49 MB in a 3 MB slot |
| Install | over WiFi with `tools/ota.sh`; by cable only for recovery and the bootloader |

## The build command

```sh
export IDF_PATH="$HOME/esp/esp-idf-v4.3"
export PATH="$HOME/.espressif/python_env/idf4.3_py3.9_env/bin:\
$HOME/.espressif/tools/xtensa-esp32-elf/esp-2021r2-patch3-8.4.0/xtensa-esp32-elf/bin:\
$HOME/.espressif/tools/esp32ulp-elf/2.28.51-esp-20191205/esp32ulp-elf-binutils/bin:\
$IDF_PATH/tools:$PATH"
python "$IDF_PATH/tools/idf.py" build -DCMAKE_POLICY_VERSION_MINIMUM=3.5
```

Every part of that is there for a reason:

- **`IDF_PATH` and the paths are set by hand; `export.sh` is not used.** IDF
  4.3's `export.sh` picks its virtualenv from whichever `python3` it finds
  first. Homebrew's is 3.15, for which no IDF 4.3 environment exists, so the
  export fails quietly and `idf.py` dies with `env: python: No such file or
  directory`. Putting the 3.9 virtualenv's `bin` first makes `python` the right
  one whatever Homebrew or Xcode install later.
- **Both toolchains must be on `PATH` before CMake configures.** The ULP
  program is a CMake subproject. If `esp32ulp-elf-nm` is missing it falls back
  to `/usr/bin/nm`, whose output has an extra column, and
  `esp32ulp_mapgen.py` stops with `ValueError: invalid literal for int()`.
- **`-DCMAKE_POLICY_VERSION_MINIMUM=3.5`** because CMake 4 refuses projects
  that ask for a minimum below 3.5, and IDF 4.3's mbedtls does.
- There is no `idf.py` on the normal `PATH`. The `idf.py` a bare shell would
  find through `~/esp/esp-idf` is IDF 6.x and fails on this project
  ("Failed to resolve component 'json'").

### What else is installed and not used

| Path | What | Status |
|---|---|---|
| `~/esp/esp-idf-v4.4` | IDF v4.4.8, with a local patch to `components/ulp/esp32ulp_mapgen.py` | not used; see "Why IDF 4.3" |
| `~/esp/esp-idf` | IDF 6.1-dev | not used by this project |
| `xtensa-esp32-elf/esp-2021r2-patch5-8.4.0` | the compiler IDF 4.4 asks for (same GCC 8.4.0) | not used |
| `xtensa-esp-elf/esp-16.1.0_20260609` | GCC 16.1, for IDF 6 | not used |
| `esp32ulp-elf/2.35_20220830`, `2.38_20240113` | newer ULP binutils | not used |

## Inventory: where each piece comes from

Everything a firmware build runs or compiles in, and what it can be checked
against. Taken on 2026-12-31.

| Piece | Version | Where it lives | Comes from | Reference |
|---|---|---|---|---|
| ESP-IDF | v4.3.7, commit `1bdf0a866907ccfcb6e6c1f82470d6fbebf8f37c` | `~/esp/esp-idf-v4.3` | `git clone` of `github.com/espressif/esp-idf`, 28 submodules | the `v4.3.7` tag on GitHub |
| Compiler | `xtensa-esp32-elf` esp-2021r2-patch3, GCC 8.4.0 | `~/.espressif/tools/xtensa-esp32-elf/esp-2021r2-patch3-8.4.0` | IDF's `tools/idf_tools.py`, archive kept in `~/.espressif/dist` | sha256 `dda3d7a43efd995d9a51d5a5741626dbf915df46078aef0b5aea7163ac82398b` in IDF's `tools/tools.json` |
| ULP binutils | 2.28.51-esp-20191205 | `~/.espressif/tools/esp32ulp-elf/2.28.51-esp-20191205` | same | sha256 `a35d9e7a0445247c7fc9dccd3fbc35682f0fafc28beeb10c94b59466317190c4`, same file |
| Python | 3.9.6 | virtualenv `~/.espressif/python_env/idf4.3_py3.9_env`; its `python` is a link to the Python inside Xcode | Xcode (Apple-signed) | `codesign --verify` |
| Python packages | 47, from PyPI (kconfiglib 13.7.1, pyserial 3.5, pyparsing 2.3.1, cryptography 3.4.8, ...; `pip freeze` in the virtualenv lists them) | the virtualenv's `site-packages` | `pip` at install time, June 2026, from IDF 4.3's `requirements.txt` | each package's own `RECORD` hashes (shows a later change, not a bad download) |
| esptool | 3.3.4-dev | `~/esp/esp-idf-v4.3/components/esptool_py/esptool` | an IDF submodule | covered by the IDF check |
| CMake, Ninja | 4.4.5, 1.13.2 | `/opt/homebrew/bin` | Homebrew | not checked |
| git | 2.54.0 | `/usr/bin/git` | Xcode command line tools | not checked |
| TFT library | loboris ESP32_TFT_library with this project's changes | `components/tft/ESP32_TFT_library`, a copy inside this repository (see `VENDORED.md` there) | copied in 2026-12-31 from the project's fork at `8f2201c` | this repository's history |
| Vendored code | libxmp, helix MP3, shine | inside `components/` | copied into this repository | this repository's history |

The compiler and ULP tools for IDF 4.3 are Intel binaries and run under
Rosetta on this Mac; Espressif published no Apple-silicon build of that
release. The 4.4 tools are native.

Nothing is fetched at build time: no component manager manifest, no managed
components, no network access during `idf.py build`.

### Checking it

```sh
/usr/bin/python3 -I tools/toolchain_check.py --online
```

`tools/toolchain_check.py` reads only. It confirms that the IDF checkout sits
on its release tag and that GitHub has the tag at the same commit, rehashes
every tracked file in IDF and its submodules against that commit, compares
the two tool archives with the checksums in `tools.json`, unpacks them and
compares the installed tools file by file, and checks every Python package
file against its `RECORD`. `--idf ~/esp/esp-idf-v4.4` runs the same against
another IDF.

Result on 2026-12-31:

- **IDF 4.3.7: all checks pass.** 16,872 tracked files in 29 repositories
  match the commit; both archives match; 1,825 compiler files and 156 ULP
  files are identical to the archives; 3,058 package files match.
- **IDF 4.4.8: one difference, the known one.** `components/ulp/esp32ulp_mapgen.py`
  carries the local patch from June (two lines, `int(addr_str.split()[0], 16)`).
  Everything else matches. The patch was a workaround for the ULP build
  picking up `/usr/bin/nm`; with the ULP tools on `PATH` it should not be
  needed, so reverting it before a 4.4 test build would make that tree
  pristine too (`git -C ~/esp/esp-idf-v4.4 checkout components/ulp/esp32ulp_mapgen.py`).

What this does not cover: Homebrew's CMake and Ninja, Xcode itself, the
shell environment, and the firmware repository's own contents (that is what
`git status` and the remote are for). The `RECORD` check proves the packages
have not changed since they were installed, not that PyPI served good ones.

### Rebuilding the toolchain from nothing

If the Mac's copy is ever in doubt, the whole thing can be thrown away and
fetched again; none of it is hand-made.

```sh
git clone -b v4.3.7 --recursive https://github.com/espressif/esp-idf.git ~/esp/esp-idf-v4.3
cd ~/esp/esp-idf-v4.3
# with Xcode's python3 (3.9) first on PATH, so the environment is idf4.3_py3.9_env:
PATH="/usr/bin:$PATH" ./install.sh esp32
```

`install.sh` downloads the archives into `~/.espressif/dist`, checks them
against `tools.json`, unpacks them and builds the virtualenv. Then run the
check above.

Three things a fresh machine needs beyond that, all in this repository:

- **`sdkconfig.bench`** is a copy of the development Mac's git-ignored
  `sdkconfig` (the revision 3, workaround-off configuration the bench unit
  runs; see the next section). On a fresh clone, `cp sdkconfig.bench sdkconfig`
  before the first build, or the build falls back to `sdkconfig.defaults` and
  makes the slower image. Refresh the copy whenever a setting changes.
- **`docs/idf4.3-pip-freeze.txt`** is the exact package set of the working
  virtualenv. IDF 4.3's `requirements.txt` does not pin versions, so a new
  install may pick newer ones; if it misbehaves, install this list into the
  virtualenv with `pip install -r`.
- **Host prerequisites:** Xcode (for Python 3.9 and git), Rosetta (the 4.3
  tools are Intel binaries), and Homebrew `cmake` and `ninja`. A plain
  clone is enough to build: the only submodule left holds the original
  hardware files, which the build does not use.

This recipe is written from how the current install was made. It has not
been run from scratch on a clean machine.

## Configuration: two files that disagree

- **`sdkconfig.defaults`** is tracked. It is a full configuration dump, not a
  short list of overrides. It says `CONFIG_ESP32_REV_MIN_0` and
  `CONFIG_SPIRAM_CACHE_WORKAROUND=y`.
- **`sdkconfig`** is git-ignored and is what a build really uses. On the
  development Mac it has said `CONFIG_ESP32_REV_MIN_3` since 2026-12-14, which
  switches the PSRAM cache workaround off.

That one difference changes the image a great deal:

- The workaround exists for ESP32 silicon before revision 3. With it on, the
  compiler is run with `-mfix-esp32-psram-cache-issue` (extra instructions
  around memory access), the C library is swapped for a workaround build, and
  about 17 KB of fast memory (IRAM) is spent on it.
- With it off, that fast memory is free for `MACHINE_HOT` code
  (`components/util/include/hot_attr.h`, which is `IRAM_ATTR` in both
  builds): the per-block code of Groove's engines, Synth and the shared
  effects runs from IRAM instead of flash. With the workaround on, Groove
  does not fit and is left out of the roster (`main/machine_registry.c`); the
  rest does.
- **An image built with `REV_MIN_3` refuses to boot on a chip older than
  revision 3**, and a unit refuses one sent over WiFi. The bench unit is
  revision 3.1; the first prototype is revision 1.0.

A release therefore carries both, each from a tracked configuration:

| Image | Configuration | Chips | Machines |
|---|---|---|---|
| rev 3 | `sdkconfig.bench` | revision 3 and later | all twelve |
| all chips | `sdkconfig.allchips` | any | all but Groove |

`sdkconfig.allchips` is `sdkconfig.bench` with `CONFIG_ESP32_REV_MIN_0`. The
version string says which one an image is. A fresh clone, which gets its
`sdkconfig` from the defaults, builds the all-chips kind.

Other settings that matter and are in the defaults: custom partition table
(`partitions.csv`), FreeRTOS tick 100 Hz, WiFi transmit power capped at 10
(the boot loop with the antenna attached), long file names on the heap,
`CONFIG_FATFS_FS_LOCK=8`, HTTP server websocket support, the certificate
bundle for HTTPS, flash size 16 MB with detect on (the chips are 8 MB, hence
`--flash_size detect` in every cable flash).

`sdkconfig` is regenerated from the defaults only when it is missing. Changing
a setting means editing both files, or the next fresh clone loses it.

## What the project adds to a stock IDF build

- **`CMakeLists.txt` (top level)**
  - excludes `machine_sampler2` and `machine_deck` from the build unless the
    caller passes its own `-DEXCLUDE_COMPONENTS`;
  - maps `$HOME` to `~` in every compiled-in path
    (`-fmacro-prefix-map`, `-fdebug-prefix-map`), for the app and, through
    `EXTRA_CMAKE_ARGS`, for the bootloader. The bootloader's flags repeat the
    toolchain's base flags (`-mlongcalls -Wno-frame-address`) by hand, copied
    from IDF 4.3's `tools/cmake/toolchain-esp32.cmake`;
  - takes the version string from `version.txt` and generates
    `strampler_version.h`. No `;` or `#` in `version.txt`, and keep it under
    about 140 characters.
- **`components/bootloader`** is the project's own copy of IDF v4.3's
  bootloader component, overriding IDF's. The additions are
  `subproject/main/panel_early.c` and two calls in `bootloader_start.c` that
  wake the display at power-on. The image is 28,528 bytes of the 28,672
  available before the partition table.
- **`components/tft/ESP32_TFT_library`** is a copy of the display library
  kept in this repository (a submodule until 2026-12-31; only the two
  folders the build compiles were kept). It pokes the SPI
  peripheral's registers directly. `tft_noiram.h` is force-included to switch
  the library's own `IRAM_ATTR`s off.
- **`components/drivers/ulp/spi-bb.S`** is a ULP coprocessor program
  (bit-banged SPI for the CV inputs), embedded with `ulp_embed_binary`. This
  is why the ULP toolchain is needed at all.
- **`components/rest-api/html/convert.sh`** turns `index.html` into
  `include/index.html.h`. CMake does not run it. Edit the page, run the
  script, check that the byte count it prints moved, then build.
- **`main/CMakeLists.txt`** lists every machine component in `REQUIRES`, and
  `main/machine_registry.c` lists the machines. A new machine goes in both,
  and in the exclude list of `tools/proof_build.sh`.
- `hardware/ctag/esp32-eurorack-audio` is a submodule with the original
  hardware files. The build does not use it.

Driver interfaces the code is written against, all the IDF 4.x forms:
`driver/i2s.h` (44.1 kHz, APLL, 4 x 96 frame DMA), `tcpip_adapter`,
`esp_event_loop`, `esp32/ulp.h`, SDMMC host, `esp_http_server` in 17 files,
`esp_ota_ops`, mDNS as a built-in component.

## What comes out

| File | Size | Goes to |
|---|---|---|
| `build/bootloader/bootloader.bin` | 28.5 KB | 0x1000, by cable only |
| `build/partition_table/partition-table.bin` | 3 KB | 0x8000 |
| `build/ota_data_initial.bin` | 8 KB | 0xf000 |
| `build/ctag-straempler.bin` | 2.49 MB | 0x20000 (`ota_0`) or the other slot by OTA |

`partitions.csv`: nvs, otadata, phy_init, then two 3 MB app slots `ota_0` and
`ota_1`. No factory partition.

## Getting it onto a unit

- **Over WiFi (the normal way):** `tools/ota.sh <address>`. It posts the image
  to `/ota`, the unit writes it to the inactive slot and reboots into it,
  about 14 seconds. Check `"recording":false` in `/status` first. Pass the
  address, not the `.local` name: the name takes about 5 seconds to resolve
  from the Mac, which is the script's own timeout. `tools/reboot.sh` is the
  soft reboot it falls back on when internal RAM is too fragmented to start
  an update.
- **By cable (recovery, a new unit, a partition change):** esptool with
  `--flash_mode dio --flash_size detect --flash_freq 80m` and the four offsets
  above. `bin/<archive>/flash.sh` holds a ready command for each archived
  image. Opening the serial port resets the unit.
- **The bootloader is never updated over WiFi.** A unit only has the
  display-waking bootloader if it was flashed by cable at 0x1000.

## Checks that go with a build

- **`tools/proof_build.sh`** builds into `build_proof/` with every machine
  excluded and a stub registry, to prove the core does not depend on any
  machine. Run it after touching the core or the registry. Never run two at
  once: it swaps two files in `main/` and restores them on exit.
- **hostsim** (`~/claude09/hostsim`, its own private repository) compiles the
  same machine sources for the Mac with the system `cc` and runs their test
  programs. After a firmware header change, delete `out/obj` first.
- **`tools/bench/`** holds the scripts that drive a unit over REST and, with
  the audio interface patched in, capture and measure its output.
  `tools/bench/sweep_dma.py` still sources `export.sh`, which no longer works
  on this Mac (see the Python note above); it needs the explicit paths before
  it is used again.

## Cutting a release

As done for v0.10-beta5: bump `version.txt`, then build both images clean
from the release commit, each in its own build directory:

```
idf.py -B build_rel5 -DSDKCONFIG=sdkconfig.allchips -DCMAKE_POLICY_VERSION_MINIMUM=3.5 build
idf.py -B build_rel6 -DSDKCONFIG=sdkconfig.bench    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 build
```

Check both apps for home-directory strings (`strings ... | grep -c /Users`
must be 0). The assets are `ctag-straempler-allchips.bin`,
`ctag-straempler-rev3.bin`, one `bootloader.bin` (the all-chips build's: it
runs on every chip), `partition-table.bin`, `ota_data_initial.bin`,
`flash.sh` and `update.sh` from `tools/release/` (they read the chip revision
and pick the app), `SHA256SUMS.txt`, a zip of the images and scripts, and
`starter-card.zip` (`tools/make_card.sh`). Install each image on a unit with
the release's own scripts before publishing. After publishing, download the
assets back and `cmp` them against the build.

The custom bootloader (`components/bootloader`) ships; it can only be
installed over USB, so a unit updated over WiFi keeps the one it has.

## Why IDF 4.3

In June 2026 the then-current source (upstream v0.9, before any of the machine
work) was built with IDF 4.4 and crackled on both voices. The same source
built with IDF 4.3 was clean, and so was upstream's prebuilt binary. The cause
was not found, and the project has stayed on 4.3 since. The archived
`overhaul` work (tag `overhaul-broken-audio`) is from that attempt.

What is known now that was not known then:

- IDF 4.3 and 4.4 use the same compiler, GCC 8.4.0, one crosstool patch level
  apart. The difference was in the IDF libraries and in where code landed, not
  in code generation.
- That build had the PSRAM cache workaround on, and the I2S output had only
  2.9 ms of buffered audio (now 8.7 ms). Both were later found to cause audio
  faults on their own on IDF 4.3.

### Flash test of IDF 4.4.8 (2026-12-31): audio is broken, stay on 4.3

The tree at `2a13b3a` was built against a pristine IDF 4.4.8 (same
`sdkconfig`, stock 4.4 bootloader not flashed) and sent to the bench unit by
OTA. Same unit, same patch (Synth with a looped sample, a held MIDI note),
measured from the unit's counters and from 25 s analog captures:

| | IDF 4.3.7 | IDF 4.4.8 |
|---|---|---|
| Audio blocks per second | 1378.2 | 1368.9 |
| Underrun model, audio lost | 0 | about 5.4 ms every second, all the time, idle included |
| Line input meter with nothing patched | 0 | 180-255 of 255 |
| Held note, pitch | 370.85 Hz, steady | 340.8 Hz in one capture, 416.5 Hz in another |
| Held note, discontinuities in 25 s | 0 | 85 dry (steps of 0.35 full scale) |
| Held note, time near silence | 0 % | 43 % dry, 77 % with effects |
| Per-block cost, dry note | 125 us | 125 us |

So it is not a load problem and not a subtle crackle: both directions of the
audio stream are wrong, while CPU cost, CV inputs, the display and the web
interface are fine. The firmware runs I2S as a full-duplex SLAVE to the codec
(`components/drivers/i2s_per.c`), and the I2S driver was rewritten around a
HAL between 4.3 and 4.4, including how a slave's clock inputs are routed. That
is the lead; the cause was not pinned down. The earlier suspects (the PSRAM
workaround, the shallow I2S buffer) are ruled out, since both were already
fixed in this build.

The unit was returned to the 4.3 image and checked (1378.2 blocks a second,
nothing lost, input meter 0). Moving to 4.4 would mean fixing or replacing
the I2S setup first.

### Trial compile against IDF 4.4.8 (2026-12-29, compile only, never flashed)

A copy of the tree at `ac5fa37`, with the development Mac's `sdkconfig`, was
built against `~/esp/esp-idf-v4.4`:

```sh
export IDF_PATH="$HOME/esp/esp-idf-v4.4"
export PATH="$HOME/.espressif/python_env/idf4.4_py3.9_env/bin:\
$HOME/.espressif/tools/xtensa-esp32-elf/esp-2021r2-patch5-8.4.0/xtensa-esp32-elf/bin:\
$HOME/.espressif/tools/esp32ulp-elf/2.35_20220830/esp32ulp-elf/bin:\
$HOME/.espressif/tools/esp32ulp-elf/2.35_20220830/esp32ulp-elf-binutils/bin:\
$IDF_PATH/tools:$PATH"
python "$IDF_PATH/tools/idf.py" build -DCMAKE_POLICY_VERSION_MINIMUM=3.5
```

- **The application compiles and links with no source changes**, 17 warnings,
  none new in kind (unused variables, the `tcpip_adapter` deprecation).
- **`components/bootloader` does not build under 4.4.** It is a copy of 4.3's
  bootloader and 4.4's build expects its own
  (`invalid literal ... 'CONFIG_BOOTLOADER_OFFSET_IN_FLASH'`). With that
  directory set aside, IDF 4.4's stock bootloader builds. An update over WiFi
  replaces only the application, so a unit would keep whatever bootloader it
  has.
- The settings carried over: revision 3 minimum, workaround off, WiFi power
  cap, eight open files, 100 Hz tick.

| | IDF 4.3.7 | IDF 4.4.8 |
|---|---|---|
| Application image | 2,490,400 bytes | 2,506,224 bytes |
| IRAM used / free | 130,102 / 970 | 129,654 / 1,418 |
| Static DRAM used / free | 143,964 / 36,772 | 141,916 / 38,820 |
| Flash code + constants | 2,336,674 | 2,348,879 |

IRAM is nearly full on both, so any IDF that puts more of its own code there
will not link without making room.
