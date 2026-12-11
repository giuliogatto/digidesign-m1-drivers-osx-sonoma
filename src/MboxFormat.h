#ifndef MBOX_FORMAT_H
#define MBOX_FORMAT_H

#include <stdint.h>

void MboxPackS24_3BE(uint8_t out[3], float sample);
float MboxUnpackS24_3BE(const uint8_t in[3]);

#endif
