#pragma once

#include <stdbool.h>
#include <stdint.h>

#define DSS_SAMPLE_RATE 7000u

typedef struct Dss Dss;

Dss *dss_create(void);
void dss_reset(Dss *dss);

void dss_write(Dss *dss, uint8_t sample);

bool dss_full(Dss *dss);
bool dss_empty(Dss *dss);

void dss_sample(Dss *dss, uint8_t *out);
