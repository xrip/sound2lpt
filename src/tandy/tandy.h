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
#define TANDY_FORCE_INLINE static inline __attribute__((always_inline))
#define TANDY_FRAC_BITS      28u
#define TANDY_FRAC_ONE       (1u << TANDY_FRAC_BITS)
#define TANDY_FRAC_HALF      (TANDY_FRAC_ONE >> 1)
#define TANDY_INTERNAL_CLOCK (3579545u / 32u)
#define TANDY_PRNG_INITIAL   0x4000u

typedef struct {
    int16_t volume;
    uint16_t frequency;
    uint32_t step;
    uint32_t position;
} TandyVoice;

typedef struct {
    uint8_t lastFrequencyChannel;
    uint8_t noiseControl;
    uint16_t prng;
    TandyVoice voice[4];
} Tandy;

extern Tandy tandy;

TANDY_FORCE_INLINE uint32_t tandy_step_from_divisor(const uint16_t divisor) {
    return (uint32_t)(
        ((uint64_t)TANDY_INTERNAL_CLOCK << TANDY_FRAC_BITS) /
        ((uint64_t)TANDY_SAMPLERATE * (divisor ? divisor : 0x400u))
    );
}

TANDY_FORCE_INLINE void tandy_reset(void) {
    tandy.lastFrequencyChannel = 0;
    tandy.noiseControl = 0;
    tandy.prng = TANDY_PRNG_INITIAL;

    for (uint32_t voice = 0; voice < 4; voice++) {
        tandy.voice[voice].volume = 0;
        tandy.voice[voice].frequency = 0;
        tandy.voice[voice].step = 0;
        tandy.voice[voice].position = 0;
    }
}

TANDY_FORCE_INLINE void tandy_init(void) {
    tandy_reset();
}

TANDY_FORCE_INLINE void tandy_out(const uint16_t address, const uint8_t data) {
    static const int16_t tandyVolumeTable[16] = {
        8191, 6506, 5168, 4105,
        3261, 2590, 2057, 1634,
        1298, 1031, 819,  651,
        517,  411,  326,  0
    };

    (void)address;

    uint8_t reg = (data >> 4) & 7;

    if (!(data & 0x80)) {
        if (tandy.lastFrequencyChannel > 2) {
            return;
        }

        reg = tandy.lastFrequencyChannel * 2;
    }

    const uint8_t channel = (reg >> 1) & 3;
    TandyVoice *voice = &tandy.voice[channel];

    switch (reg) {
        case 0:
        case 2:
        case 4:
            tandy.lastFrequencyChannel = channel;

            if (data & 0x80) {
                voice->frequency = (voice->frequency & 0x3f0u) | (data & 0x00fu);
            } else {
                voice->frequency = (voice->frequency & 0x00fu) | ((uint16_t)data << 4u & 0x3f0u);
            }

            voice->step = tandy_step_from_divisor(voice->frequency);

            if (channel == 2 && (tandy.noiseControl & 3) == 3) {
                tandy.voice[3].step = voice->step;
            }
            break;

        case 1:
        case 3:
        case 5:
        case 7:
            voice->volume = tandyVolumeTable[data & 0x0f];
            break;

        case 6:
            tandy.lastFrequencyChannel = 3;

            // Some SN76496 variants reset PRNG on every noise-register write,
            // but that breaks Maniac Mansion drums. Keep DREAMM/PicoGUS behavior:
            // reset only when white/periodic noise bit changes.
            if ((data ^ tandy.noiseControl) & 0x04) {
                tandy.prng = TANDY_PRNG_INITIAL;
            }

            tandy.noiseControl = data & 0x07;

            if ((tandy.noiseControl & 3) == 3) {
                voice->step = tandy.voice[2].step;
            } else {
                voice->step = tandy_step_from_divisor(16u << (tandy.noiseControl & 3));
            }
            break;
    }
}

TANDY_FORCE_INLINE void tandy_sample(int32_t output[2]) {
    int32_t result = 0;

    tandy.voice[0].position += tandy.voice[0].step;
    if (tandy.voice[0].position & TANDY_FRAC_HALF) {
        result += tandy.voice[0].volume;
    }

    tandy.voice[1].position += tandy.voice[1].step;
    if (tandy.voice[1].position & TANDY_FRAC_HALF) {
        result += tandy.voice[1].volume;
    }

    tandy.voice[2].position += tandy.voice[2].step;
    if (tandy.voice[2].position & TANDY_FRAC_HALF) {
        result += tandy.voice[2].volume;
    }

    tandy.voice[3].position += tandy.voice[3].step;
    while (tandy.voice[3].position >= TANDY_FRAC_ONE) {
        tandy.voice[3].position -= TANDY_FRAC_ONE;

        if (!(tandy.noiseControl & 4)) {
            tandy.prng = (tandy.prng >> 1) | ((tandy.prng & 1) << 14);
        } else {
            tandy.prng = (tandy.prng >> 1) |
                (((tandy.prng ^ (~tandy.prng >> 4)) & 1) << 14);
        }
    }

    if (tandy.prng & 1) {
        result += tandy.voice[3].volume;
    }

    // DREAMM/PicoGUS output is inverted.
    output[0] -= result;
    output[1] -= result;
}

TANDY_FORCE_INLINE void tandy_generate(int32_t *output, const uint32_t frames) {
    for (uint32_t frame = 0; frame < frames; frame++) {
        tandy_sample(output);
        output += 2;
    }
}

#undef TANDY_FORCE_INLINE

#ifdef __cplusplus
}
#endif
