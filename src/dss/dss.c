#include "dss.h"

#include <stdlib.h>

#pragma GCC optimize("Ofast")

#define DSS_BUFFER_SIZE 16u
#define DSS_BUFFER_MASK (DSS_BUFFER_SIZE - 1u)
#define DSS_SILENCE     128u

struct Dss {
    volatile uint32_t writeIndex;
    volatile uint32_t readIndex;
    volatile uint8_t buffer[DSS_BUFFER_SIZE];
    uint8_t lastSample;
};

Dss *dss_create(void) {
    Dss *dss = calloc(1, sizeof(*dss));

    if (!dss) {
        return NULL;
    }

    dss_reset(dss);

    return dss;
}

void dss_reset(Dss *dss) {
    dss->writeIndex = 0;
    dss->readIndex = 0;
    dss->lastSample = DSS_SILENCE;
}

bool dss_full(Dss *dss) {
    return (dss->writeIndex - dss->readIndex) >= DSS_BUFFER_SIZE;
}

bool dss_empty(Dss *dss) {
    return dss->readIndex == dss->writeIndex;
}

void dss_write(Dss *dss, const uint8_t sample) {
    const uint32_t head = dss->writeIndex;

    if ((head - dss->readIndex) >= DSS_BUFFER_SIZE) {
        return;
    }

    dss->buffer[head & DSS_BUFFER_MASK] = sample;
    dss->writeIndex = head + 1;
}

void dss_sample(Dss *dss, uint8_t *out) {
    const uint32_t tail = dss->readIndex;

    if (tail != dss->writeIndex) {
        dss->lastSample = dss->buffer[tail & DSS_BUFFER_MASK];
        dss->readIndex = tail + 1;
    }

    *out = dss->lastSample;
}
