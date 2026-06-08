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

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Tandy Tandy;

Tandy *tandy_create(uint32_t sample_rate);
void tandy_destroy(Tandy *tandy);
void tandy_reset(Tandy *tandy);

void tandy_out(Tandy *tandy, uint16_t address, uint8_t data);
void tandy_generate(Tandy *tandy, int32_t *output, uint32_t frames);
void tandy_sample(Tandy *tandy, int32_t output[2]);

#ifdef __cplusplus
}
#endif
