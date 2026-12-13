#pragma once
#include <stdbool.h>

void initSpiPer(xQueueHandle queueui);
void codec_set_input(bool use_mic);
void codec_dac_mute(bool on);     // on before a restart, off by the audio task after it (see spi_per.c)
