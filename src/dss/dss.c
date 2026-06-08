#include "dss.h"

#pragma GCC optimize("Ofast")

static Dss dssInstance;

Dss *dss_init(void) {
    dss_reset(&dssInstance);

    return &dssInstance;
}
