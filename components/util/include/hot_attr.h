// MACHINE_HOT for code below the machine layer (the shared effects): see machine.h for what it is and why.
#pragma once
#ifndef MACHINE_HOT
#if defined(ESP_PLATFORM)
#include "sdkconfig.h"
#endif
// On BOTH images since 12-31. It used to be the rev 3 image only: with the old chips' PSRAM workaround on, Groove's
// engines left no room. The all-chips image has no Groove (machine_registry.c), so its hot code fits with ~25 KB over,
// and without it Synth with one effect plus reverb ran late there (732 us of 726, measured on both chips).
#if defined(ESP_PLATFORM)
#include "esp_attr.h"
#define MACHINE_HOT IRAM_ATTR
#else
#define MACHINE_HOT
#endif
#endif
