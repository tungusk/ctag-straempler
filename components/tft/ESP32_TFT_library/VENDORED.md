# Vendored copy

This directory is a copy of the parts of the ESP32 TFT library that the
firmware compiles: `components/tft` and `components/spidriver`, plus the
library's own `README.md`.

- Original library: `loboris/ESP32_TFT_library`, as used by the CTAG Strämpler.
- Taken from this project's working fork (branch `shadow-framebuffer`,
  commit `8f2201c0ac42669db5536923c582b56ef50b35f7`), which carries the
  project's changes to `tftspi.c`, `tftspi.h`, `tft.c` and the SPI driver.
- Until 2026-12-31 this path was a git submodule. Firmware commits before
  that date point at commits of that fork.
- Left out: the library's demo program, SPIFFS tools and images, datasheet
  PDFs and editor settings. The build never used them.

Changes to the display driver are made here from now on.
