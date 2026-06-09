#pragma once

#include <stdint.h>
#include <string.h>

#include "config.h"

#ifndef CMS_MASTER_CLOCK
#define CMS_MASTER_CLOCK 7159090
#endif

#define CMS_SAMPLERATE PICO_SOUND_SAMPLE_FREQ
#define CMS_FORCE_INLINE static inline __attribute__((always_inline))
#define CMS_CHIPS 2
#define CMS_VOICES 6
#define CMS_NOISES 2
#define CMS_REGISTERS 32

#define CMS_NOISE_FREQ_256  (CMS_MASTER_CLOCK / 256)
#define CMS_NOISE_FREQ_512  (CMS_MASTER_CLOCK / 512)
#define CMS_NOISE_FREQ_1024 (CMS_MASTER_CLOCK / 1024)

// SAA1099 noise LFSR: x^18 + x^11 + x (taps 17/10, plain XOR), all-ones seed,
// per MAME saa1099.cpp and DREAMM/square.cpp.
#define CMS_NOISE_LFSR_SEED 0x3ffffu

typedef struct {
    uint8_t selectedRegister[CMS_CHIPS];
    uint8_t registers[CMS_CHIPS][CMS_REGISTERS];

    uint16_t frequencyLatch[CMS_CHIPS][CMS_VOICES];
    int voiceFrequency[CMS_CHIPS][CMS_VOICES];
    int voiceCounter[CMS_CHIPS][CMS_VOICES];

    uint8_t voiceVolume[CMS_CHIPS][CMS_VOICES][2];
    uint8_t voiceState[CMS_CHIPS][CMS_VOICES];

    uint8_t noiseType[CMS_CHIPS][CMS_NOISES];
    uint32_t noiseShiftRegister[CMS_CHIPS][CMS_NOISES];
    int noiseCounter[CMS_CHIPS][CMS_NOISES];

    uint8_t latchedData;
} Cms;

extern Cms cms;

CMS_FORCE_INLINE void cms_reset(void) {
    memset(&cms, 0, sizeof(cms));

    // The noise XOR polynomial locks at zero from an all-zero state, so seed
    // both LFSRs non-zero (MAME initialises to all ones).
    for (int chip = 0; chip < CMS_CHIPS; chip++) {
        for (int noise = 0; noise < CMS_NOISES; noise++) {
            cms.noiseShiftRegister[chip][noise] = CMS_NOISE_LFSR_SEED;
        }
    }
}

CMS_FORCE_INLINE void cms_init(void) {
    cms_reset();
}

CMS_FORCE_INLINE void cms_sample(int32_t output[2]) {
    static constexpr uint16_t cmsNoiseFrequencyTable[4] = {
        CMS_NOISE_FREQ_256,
        CMS_NOISE_FREQ_512,
        CMS_NOISE_FREQ_1024,
        0
    };

    static const int16_t cmsVolumeTable[16] = {
        0,    96,   192,  288,
        384,  480,  576,  672,
        768,  864,  960,  1056,
        1152, 1248, 1344, 1440
    };

    for (int chip = 0; chip < CMS_CHIPS; chip++) {
        if (!(cms.registers[chip][0x1c] & 1)) {
            continue;
        }

        for (int noise = 0; noise < CMS_NOISES; noise++) {
            const uint16_t noiseFrequency = cms.noiseType[chip][noise] < 3
                ? cmsNoiseFrequencyTable[cms.noiseType[chip][noise]]
                : cms.voiceFrequency[chip][noise ? 3 : 0];

            cms.noiseCounter[chip][noise] += noiseFrequency;

            while (cms.noiseCounter[chip][noise] >= CMS_SAMPLERATE) {
                cms.noiseCounter[chip][noise] -= CMS_SAMPLERATE;

                // x^18 + x^11 + x: feedback = bit17 XOR bit10.
                cms.noiseShiftRegister[chip][noise] =
                    (cms.noiseShiftRegister[chip][noise] << 1) |
                    (((cms.noiseShiftRegister[chip][noise] >> 17) ^
                      (cms.noiseShiftRegister[chip][noise] >> 10)) & 1);
            }
        }

        for (int voice = 0; voice < CMS_VOICES; voice++) {
            const uint8_t voiceMask = 1u << voice;
            const int16_t volumeLeft =
                cmsVolumeTable[cms.voiceVolume[chip][voice][0]];

            const int16_t volumeRight =
                cmsVolumeTable[cms.voiceVolume[chip][voice][1]];

            const uint8_t toneEnabled = cms.registers[chip][0x14] & voiceMask;
            const uint8_t noiseEnabled = cms.registers[chip][0x15] & voiceMask;

            // Advance the tone oscillator whenever it is enabled.
            if (toneEnabled) {
                cms.voiceCounter[chip][voice] += cms.voiceFrequency[chip][voice];

                if (cms.voiceCounter[chip][voice] >= CMS_SAMPLERATE) {
                    cms.voiceCounter[chip][voice] -= CMS_SAMPLERATE;
                    cms.voiceState[chip][voice] ^= 1;
                }
            }

            const int toneHigh = toneEnabled && cms.voiceState[chip][voice];
            const int noiseHigh =
                noiseEnabled && (cms.noiseShiftRegister[chip][voice >= 3] & 1);

            // DREAMM/square.cpp mixing: with both sources enabled the output is
            // gated by the tone wave and doubled when the noise bit is also high;
            // otherwise a single enabled source contributes at unit level.
            const int level = (toneEnabled && noiseEnabled)
                ? (toneHigh ? (noiseHigh ? 2 : 1) : 0)
                : ((toneHigh || noiseHigh) ? 1 : 0);

            if (level) {
                output[0] += volumeLeft * level;
                output[1] += volumeRight * level;
            }
        }
    }
}

CMS_FORCE_INLINE void cms_out(const uint16_t address, const uint8_t value) {
    const int chip = (address & 2) >> 1;
    int voice;

    switch (address & 0x0f) {
        case 0x01:
            cms.selectedRegister[0] = value & 31;
            break;

        case 0x03:
            cms.selectedRegister[1] = value & 31;
            break;

        case 0x00:
        case 0x02:
            cms.registers[chip][cms.selectedRegister[chip] & 31] = value;

            switch (cms.selectedRegister[chip] & 31) {
                case 0x00 ... 0x05:
                    voice = cms.selectedRegister[chip] & 7;

                    cms.voiceVolume[chip][voice][0] = value & 0x0f;
                    cms.voiceVolume[chip][voice][1] = value >> 4;
                    break;

                case 0x08 ... 0x0d:
                    voice = cms.selectedRegister[chip] & 7;

                    cms.frequencyLatch[chip][voice] =
                        (cms.frequencyLatch[chip][voice] & 0x700) | value;

                    // square output toggles voiceState, halving the rate, so the
                    // numerator is master/256 (not /512) to land on the SAA1099
                    // tone frequency master/512 * 2^octave / (511 - freq).
                    cms.voiceFrequency[chip][voice] =
                        ((CMS_MASTER_CLOCK / 256) <<
                            (cms.frequencyLatch[chip][voice] >> 8)) /
                        (511 - (cms.frequencyLatch[chip][voice] & 255));
                    break;

                case 0x10 ... 0x12:
                    voice = (cms.selectedRegister[chip] & 3) << 1;

                    cms.frequencyLatch[chip][voice] =
                        (cms.frequencyLatch[chip][voice] & 0x0ff) |
                        ((value & 0x07) << 8);

                    cms.frequencyLatch[chip][voice + 1] =
                        (cms.frequencyLatch[chip][voice + 1] & 0x0ff) |
                        ((value & 0x70) << 4);

                    cms.voiceFrequency[chip][voice] =
                        ((CMS_MASTER_CLOCK / 256) <<
                            (cms.frequencyLatch[chip][voice] >> 8)) /
                        (511 - (cms.frequencyLatch[chip][voice] & 255));

                    cms.voiceFrequency[chip][voice + 1] =
                        ((CMS_MASTER_CLOCK / 256) <<
                            (cms.frequencyLatch[chip][voice + 1] >> 8)) /
                        (511 - (cms.frequencyLatch[chip][voice + 1] & 255));
                    break;

                case 0x16:
                    cms.noiseType[chip][0] = value & 3;
                    cms.noiseType[chip][1] = (value >> 4) & 3;
                    break;
            }
            break;

        case 0x06:
        case 0x07:
            cms.latchedData = value;
            break;
    }
}

CMS_FORCE_INLINE uint8_t cms_in(const uint16_t address) {
    switch (address & 0x0f) {
        case 0x01:
            return cms.selectedRegister[0];

        case 0x03:
            return cms.selectedRegister[1];

        case 0x04:
            return 0x7f;

        case 0x0a:
        case 0x0b:
            return cms.latchedData;
        default:
            return 0xff;
    }
}

#undef CMS_FORCE_INLINE
