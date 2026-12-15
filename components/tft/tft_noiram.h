// Force-included ahead of every file of the vendored display library (see CMakeLists.txt).
// The library marks its SPI transfer and pixel functions IRAM_ATTR: 6.7 KB of IRAM. None of it runs in an
// interrupt or with the flash cache off, and it runs on the UI task, whose core has its own cache, so in flash it
// costs the audio task nothing. IRAM is what the audio task's per-block code needs (machine.h, MACHINE_HOT).
#pragma once
#include "esp_attr.h"
#undef IRAM_ATTR
#define IRAM_ATTR
