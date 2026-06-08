//=========================================================
//  covox.h
//
//  Covox Speech Thing / Disney-style parallel-port DAC and
//  Stereo-on-1 ("stereo on a single port") channel routing.
//
//  Pure state: the module only tracks the current 8-bit
//  level of each channel. It performs no I/O; the caller
//  reads the levels back and drives the hardware.
//=========================================================

#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct Covox Covox;

Covox *covox_create(void);
void covox_destroy(Covox *covox);
void covox_reset(Covox *covox);

// Mono Covox: the byte updates both channels.
void covox_write_mono(Covox *covox, uint8_t data);

// Stereo-on-1: STROBE selects which channel the byte updates;
// the other channel keeps its previous level.
void covox_write_channel(Covox *covox, uint8_t data, bool right_channel);

// Current 8-bit levels: out[0] = left, out[1] = right.
void covox_sample(Covox *covox, uint8_t out[2]);
