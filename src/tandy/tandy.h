//=========================================================
//  tandy.h
//
//  Tandy/PCjr SN76496-compatible PSG emulation, extracted
//  from square.h/square.cpp by Aaron Giles / DREAMM.
//
//  Original code is BSD 3-clause licensed.
//=========================================================

#pragma once

#include <stdint.h>

#include "config.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TANDY_SAMPLERATE PICO_SOUND_SAMPLE_FREQ

void tandy_init(void);
void tandy_reset(void);

void tandy_out(uint16_t address, uint8_t data);
void tandy_generate(int32_t *output, uint32_t frames);
void tandy_sample(int32_t output[2]);

#ifdef __cplusplus
}
#endif
