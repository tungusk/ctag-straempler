#pragma once
#include <stdbool.h>

void initSpiPer(xQueueHandle queueui);
void codec_set_input(bool use_mic);
void codec_dac_mute(bool on);     // ONLY just before a restart (see spi_per.c)
