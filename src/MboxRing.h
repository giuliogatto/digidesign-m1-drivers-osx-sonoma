#ifndef MBOX_RING_H
#define MBOX_RING_H

#include <stdbool.h>
#include <stdint.h>

typedef struct MboxRing MboxRing;

typedef struct MboxSRC {
    float left[64];
    float right[64];
    uint32_t count;
    double position;
    double step;
    int primed;
} MboxSRC;

MboxRing *mbox_ring_create(uint32_t capacity);
void mbox_ring_destroy(MboxRing *ring);
void mbox_ring_reset(MboxRing *ring);
uint32_t mbox_ring_fill(const MboxRing *ring);
uint32_t mbox_ring_write(MboxRing *ring, const float *interleaved, uint32_t frames);
uint32_t mbox_ring_read(MboxRing *ring, float *interleaved, uint32_t frames);
void mbox_ring_prefill_silence(MboxRing *ring, uint32_t frames);
uint32_t mbox_ring_underruns(const MboxRing *ring);
uint32_t mbox_ring_overruns(const MboxRing *ring);

void mbox_src_reset(MboxSRC *src);
void mbox_src_update_step(MboxSRC *src, const MboxRing *ring, uint32_t targetFill);
uint32_t mbox_src_produce(MboxSRC *src, MboxRing *ring, float *interleaved, uint32_t frames);

#endif
