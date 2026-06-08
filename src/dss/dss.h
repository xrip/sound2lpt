//=========================================================
//  dss.h
//
//  Disney Sound Source: a small FIFO-buffered DAC stream.
//
//  Pure data path: the module is just the ring buffer. Bytes
//  are pushed by the producer and drained at a fixed rate by
//  the consumer. It performs no I/O and owns no handshake
//  pins; the caller drives BUSY/ACK and the DAC hardware.
//=========================================================

#pragma once

#include <stdbool.h>
#include <stdint.h>

#define DSS_SAMPLE_RATE 7000u

typedef struct Dss Dss;

Dss *dss_create(void);
void dss_destroy(Dss *dss);
void dss_reset(Dss *dss);

// Producer side: returns false when the FIFO is full.
bool dss_write(Dss *dss, uint8_t sample);

bool dss_full(Dss *dss);
bool dss_empty(Dss *dss);

// Consumer side: drains one sample into *out. On underrun the
// last played sample is held.
void dss_sample(Dss *dss, uint8_t *out);
