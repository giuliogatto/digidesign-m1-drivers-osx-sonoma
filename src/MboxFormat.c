#include "MboxFormat.h"

#include <math.h>

void MboxPackS24_3BE(uint8_t out[3], float sample) {
    float x = sample;
    if (x > 1.f) {
        x = 1.f;
    } else if (x < -1.f) {
        x = -1.f;
    }
    int32_t value = (int32_t)lrintf(x * 8388608.f);
    if (value > 8388607) {
        value = 8388607;
    } else if (value < -8388608) {
        value = -8388608;
    }
    out[0] = (uint8_t)((value >> 16) & 0xff);
    out[1] = (uint8_t)((value >> 8) & 0xff);
    out[2] = (uint8_t)(value & 0xff);
}

float MboxUnpackS24_3BE(const uint8_t in[3]) {
    int32_t value = (int32_t)(((uint32_t)in[0] << 24) | ((uint32_t)in[1] << 16) | ((uint32_t)in[2] << 8));
    return (float)((double)value / 2147483648.0);
}
