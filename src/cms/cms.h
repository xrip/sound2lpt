#pragma once

#include <stdint.h>

typedef struct Cms Cms;

Cms *cms_create(int sample_rate);
void cms_destroy(Cms *cms);
void cms_reset(Cms *cms);

void cms_sample(Cms *cms, int32_t output[2]);
void cms_out(Cms *cms, uint16_t address, uint8_t value);
uint8_t cms_in(Cms *cms, uint16_t address);
