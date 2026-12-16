#pragma once

#include <math.h>

static inline float ntc_mv_to_celsius(float mv) {
    // R17 feeds J3 in parallel with R29. Open J3 gives about 1048 mV.
    // Leave margin for ADC noise at both ends of the divider.
    if (!(mv > 10.0f && mv < 1020.0f)) return NAN;
    float parallel = 37400.0f * mv / (3300.0f - mv);
    float ohms = 17400.0f * parallel / (17400.0f - parallel);
    // Retain the previous sensor characteristic, 10 kOhm at 25 C, B=3625 K.
    return 1.0f / (1.0f / 298.15f + logf(ohms / 10000.0f) / 3625.0f) - 273.15f;
}
