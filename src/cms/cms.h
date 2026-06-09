#pragma once

#include <stdint.h>

#include "config.h"

#define CMS_SAMPLERATE PICO_SOUND_SAMPLE_FREQ

void cms_init(void);
void cms_reset(void);

void cms_sample(int32_t output[2]);
void cms_out(uint16_t address, uint8_t value);
uint8_t cms_in(uint16_t address);
