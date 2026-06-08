#include "cms.h"

#include <stdlib.h>
#include <string.h>

#pragma GCC optimize("Ofast")

#ifndef CMS_MASTER_CLOCK
#define CMS_MASTER_CLOCK 7159090
#endif

#ifndef CMS_DEFAULT_SAMPLE_RATE
#define CMS_DEFAULT_SAMPLE_RATE 24000
#endif

#define CMS_CHIPS 2
#define CMS_VOICES 6
#define CMS_NOISES 2
#define CMS_REGISTERS 32

#define CMS_NOISE_FREQ_256  (CMS_MASTER_CLOCK / 256)
#define CMS_NOISE_FREQ_512  (CMS_MASTER_CLOCK / 512)
#define CMS_NOISE_FREQ_1024 (CMS_MASTER_CLOCK / 1024)

static const uint16_t cmsNoiseFrequencyTable[4] = {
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

struct Cms {
    int sampleRate;

    uint8_t selectedRegister[CMS_CHIPS];
    uint8_t registers[CMS_CHIPS][CMS_REGISTERS];

    uint16_t frequencyLatch[CMS_CHIPS][CMS_VOICES];
    int voiceFrequency[CMS_CHIPS][CMS_VOICES];
    int voiceCounter[CMS_CHIPS][CMS_VOICES];

    uint8_t voiceVolume[CMS_CHIPS][CMS_VOICES][2];
    uint8_t voiceState[CMS_CHIPS][CMS_VOICES];

    uint8_t noiseType[CMS_CHIPS][CMS_NOISES];
    uint16_t noiseShiftRegister[CMS_CHIPS][CMS_NOISES];
    uint16_t noiseFrequency[CMS_CHIPS][CMS_NOISES];
    int noiseCounter[CMS_CHIPS][CMS_NOISES];

    uint8_t latchedData;
};

Cms *cms_create(int sample_rate) {
    Cms *cms = calloc(1, sizeof(*cms));

    if (!cms) {
        return NULL;
    }

    cms->sampleRate = sample_rate > 0 ? sample_rate : CMS_DEFAULT_SAMPLE_RATE;
    return cms;
}

void cms_destroy(Cms *cms) {
    free(cms);
}

void cms_reset(Cms *cms) {
    if (!cms) {
        return;
    }

    const int sampleRate = cms->sampleRate;

    memset(cms, 0, sizeof(*cms));
    cms->sampleRate = sampleRate;
}

void cms_sample(Cms *cms, int32_t output[2]) {
    if (!cms) {
        return;
    }

    for (int chip = 0; chip < CMS_CHIPS; chip++) {
        if (!(cms->registers[chip][0x1c] & 1)) {
            continue;
        }

        for (int noise = 0; noise < CMS_NOISES; noise++) {
            if (cms->noiseType[chip][noise] < 3) {
                cms->noiseFrequency[chip][noise] =
                    cmsNoiseFrequencyTable[cms->noiseType[chip][noise]];
            } else {
                cms->noiseFrequency[chip][noise] =
                    cms->voiceFrequency[chip][noise ? 3 : 0];
            }

            cms->noiseCounter[chip][noise] += cms->noiseFrequency[chip][noise];

            while (cms->noiseCounter[chip][noise] >= cms->sampleRate) {
                cms->noiseCounter[chip][noise] -= cms->sampleRate;

                cms->noiseShiftRegister[chip][noise] =
                    (cms->noiseShiftRegister[chip][noise] << 1) |
                    !(((cms->noiseShiftRegister[chip][noise] & 0x4000) >> 8) ^
                      (cms->noiseShiftRegister[chip][noise] & 0x0040));
            }
        }

        for (int voice = 0; voice < CMS_VOICES; voice++) {
            const int16_t volumeLeft =
                cmsVolumeTable[cms->voiceVolume[chip][voice][0]];

            const int16_t volumeRight =
                cmsVolumeTable[cms->voiceVolume[chip][voice][1]];

            if (cms->registers[chip][0x14] & (1 << voice)) {
                if (cms->voiceState[chip][voice]) {
                    output[0] += volumeLeft;
                    output[1] += volumeRight;
                }

                cms->voiceCounter[chip][voice] += cms->voiceFrequency[chip][voice];

                if (cms->voiceCounter[chip][voice] >= cms->sampleRate) {
                    cms->voiceCounter[chip][voice] -= cms->sampleRate;
                    cms->voiceState[chip][voice] ^= 1;
                }
            }

            if (cms->registers[chip][0x15] & (1 << voice)) {
                const int noise = voice / 3;

                if (cms->noiseShiftRegister[chip][noise] & 1) {
                    output[0] += volumeLeft;
                    output[1] += volumeRight;
                }
            }
        }
    }
}

void cms_out(Cms *cms, uint16_t address, uint8_t value) {
    if (!cms) {
        return;
    }

    const int chip = (address & 2) >> 1;
    int voice;

    switch (address & 0x0f) {
        case 0x01:
            cms->selectedRegister[0] = value & 31;
            break;

        case 0x03:
            cms->selectedRegister[1] = value & 31;
            break;

        case 0x00:
        case 0x02:
            cms->registers[chip][cms->selectedRegister[chip] & 31] = value;

            switch (cms->selectedRegister[chip] & 31) {
                case 0x00 ... 0x05:
                    voice = cms->selectedRegister[chip] & 7;

                    cms->voiceVolume[chip][voice][0] = value & 0x0f;
                    cms->voiceVolume[chip][voice][1] = value >> 4;
                    break;

                case 0x08 ... 0x0d:
                    voice = cms->selectedRegister[chip] & 7;

                    cms->frequencyLatch[chip][voice] =
                        (cms->frequencyLatch[chip][voice] & 0x700) | value;

                    cms->voiceFrequency[chip][voice] =
                        ((CMS_MASTER_CLOCK / 512) <<
                            (cms->frequencyLatch[chip][voice] >> 8)) /
                        (511 - (cms->frequencyLatch[chip][voice] & 255));
                    break;

                case 0x10 ... 0x12:
                    voice = (cms->selectedRegister[chip] & 3) << 1;

                    cms->frequencyLatch[chip][voice] =
                        (cms->frequencyLatch[chip][voice] & 0x0ff) |
                        ((value & 0x07) << 8);

                    cms->frequencyLatch[chip][voice + 1] =
                        (cms->frequencyLatch[chip][voice + 1] & 0x0ff) |
                        ((value & 0x70) << 4);

                    cms->voiceFrequency[chip][voice] =
                        ((CMS_MASTER_CLOCK / 512) <<
                            (cms->frequencyLatch[chip][voice] >> 8)) /
                        (511 - (cms->frequencyLatch[chip][voice] & 255));

                    cms->voiceFrequency[chip][voice + 1] =
                        ((CMS_MASTER_CLOCK / 512) <<
                            (cms->frequencyLatch[chip][voice + 1] >> 8)) /
                        (511 - (cms->frequencyLatch[chip][voice + 1] & 255));
                    break;

                case 0x16:
                    cms->noiseType[chip][0] = value & 3;
                    cms->noiseType[chip][1] = (value >> 4) & 3;
                    break;
            }
            break;

        case 0x06:
        case 0x07:
            cms->latchedData = value;
            break;
    }
}

uint8_t cms_in(Cms *cms, uint16_t address) {
    if (!cms) {
        return 0xff;
    }

    switch (address & 0x0f) {
        case 0x01:
            return cms->selectedRegister[0];

        case 0x03:
            return cms->selectedRegister[1];

        case 0x04:
            return 0x7f;

        case 0x0a:
        case 0x0b:
            return cms->latchedData;
    }

    return 0xff;
}
