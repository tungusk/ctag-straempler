#pragma once
#include <stdbool.h>

void initSpiPer(xQueueHandle queueui);
void codec_set_input(bool use_mic);
void codec_dac_mute(bool on);     // just before a restart only (see spi_per.c)
