//=========================================================
//  dss.c
//
//  Disney Sound Source FIFO ring buffer.
//=========================================================

#include "dss.h"

#include <stdlib.h>

#pragma GCC optimize("Ofast")

#define DSS_BUFFER_SIZE 16u
#define DSS_BUFFER_MASK (DSS_BUFFER_SIZE - 1u)
#define DSS_SILENCE     128u

// Indices are written from one context and read from another
// (producer vs. consumer), so keep them volatile and order the
// payload store ahead of the index publish.
struct Dss {
    volatile uint32_t writeIndex;
    volatile uint32_t readIndex;
    uint8_t buffer[DSS_BUFFER_SIZE];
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

void dss_destroy(Dss *dss) {
    free(dss);
}

void dss_reset(Dss *dss) {
    if (!dss) {
        return;
    }

    dss->readIndex = dss->writeIndex;
    dss->lastSample = DSS_SILENCE;
}

bool dss_full(Dss *dss) {
    return dss && (dss->writeIndex - dss->readIndex) >= DSS_BUFFER_SIZE;
}

bool dss_empty(Dss *dss) {
    return !dss || dss->readIndex == dss->writeIndex;
}

bool dss_write(Dss *dss, const uint8_t sample) {
    if (!dss) {
        return false;
    }

    const uint32_t head = dss->writeIndex;

    if ((head - dss->readIndex) >= DSS_BUFFER_SIZE) {
        return false;
    }

    dss->buffer[head & DSS_BUFFER_MASK] = sample;
    __sync_synchronize();
    dss->writeIndex = head + 1;

    return true;
}

void dss_sample(Dss *dss, uint8_t *out) {
    if (!dss) {
        *out = DSS_SILENCE;
        return;
    }

    const uint32_t tail = dss->readIndex;

    if (tail != dss->writeIndex) {
        dss->lastSample = dss->buffer[tail & DSS_BUFFER_MASK];
        dss->readIndex = tail + 1;
    }

    *out = dss->lastSample;
}
