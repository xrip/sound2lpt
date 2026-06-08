//=========================================================
//  covox.c
//
//  Covox / Stereo-on-1 channel-level tracking.
//=========================================================

#include "covox.h"

#include <stdlib.h>

#pragma GCC optimize("Ofast")

#define COVOX_SILENCE 128u

struct Covox {
    uint8_t left;
    uint8_t right;
};

Covox *covox_create(void) {
    Covox *covox = calloc(1, sizeof(*covox));

    if (!covox) {
        return NULL;
    }

    covox_reset(covox);

    return covox;
}

void covox_destroy(Covox *covox) {
    free(covox);
}

void covox_reset(Covox *covox) {
    if (!covox) {
        return;
    }

    covox->left = COVOX_SILENCE;
    covox->right = COVOX_SILENCE;
}

void covox_write_mono(Covox *covox, const uint8_t data) {
    if (!covox) {
        return;
    }

    covox->left = data;
    covox->right = data;
}

void covox_write_channel(Covox *covox, const uint8_t data, const bool right_channel) {
    if (!covox) {
        return;
    }

    if (right_channel) {
        covox->right = data;
    } else {
        covox->left = data;
    }
}

void covox_sample(Covox *covox, uint8_t out[2]) {
    if (!covox) {
        out[0] = COVOX_SILENCE;
        out[1] = COVOX_SILENCE;
        return;
    }

    out[0] = covox->left;
    out[1] = covox->right;
}
