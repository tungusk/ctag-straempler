// MACHINE_HOT for code below the machine layer (the shared effects): see machine.h for what it is and why.
#pragma once
#ifndef MACHINE_HOT
#if defined(ESP_PLATFORM)
#include "sdkconfig.h"
#endif
#if defined(ESP_PLATFORM) && !defined(CONFIG_SPIRAM_CACHE_WORKAROUND)
#include "esp_attr.h"
#define MACHINE_HOT IRAM_ATTR
#else
#define MACHINE_HOT
#endif
#endif
