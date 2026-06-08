#pragma once

#include <stdbool.h>
#include <stdint.h>

#define DSS_SAMPLE_RATE 7000u
#define DSS_BUFFER_SIZE 16u
#define DSS_BUFFER_MASK (DSS_BUFFER_SIZE - 1u)
#define DSS_SILENCE     128u
#define DSS_FORCE_INLINE static inline __attribute__((always_inline))

typedef struct {
    volatile uint32_t writeIndex;
    volatile uint32_t readIndex;
    volatile uint8_t buffer[DSS_BUFFER_SIZE];
    uint8_t lastSample;
} Dss;

Dss *dss_init(void);

DSS_FORCE_INLINE void dss_reset(Dss *dss) {
    dss->writeIndex = 0;
    dss->readIndex = 0;
    dss->lastSample = DSS_SILENCE;
}

DSS_FORCE_INLINE bool dss_full(Dss *dss) {
    return (dss->writeIndex - dss->readIndex) >= DSS_BUFFER_SIZE;
}

DSS_FORCE_INLINE bool dss_empty(Dss *dss) {
    return dss->readIndex == dss->writeIndex;
}

DSS_FORCE_INLINE void dss_write(Dss *dss, const uint8_t sample) {
    const uint32_t head = dss->writeIndex;

    if ((head - dss->readIndex) >= DSS_BUFFER_SIZE) {
        return;
    }

    dss->buffer[head & DSS_BUFFER_MASK] = sample;
    dss->writeIndex = head + 1;
}

DSS_FORCE_INLINE void dss_sample(Dss *dss, uint8_t *out) {
    const uint32_t tail = dss->readIndex;

    if (tail != dss->writeIndex) {
        dss->lastSample = dss->buffer[tail & DSS_BUFFER_MASK];
        dss->readIndex = tail + 1;
    }

    *out = dss->lastSample;
}

#undef DSS_FORCE_INLINE
