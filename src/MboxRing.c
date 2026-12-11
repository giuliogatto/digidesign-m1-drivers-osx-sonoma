#include "MboxRing.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

struct MboxRing {
    float *samples;
    uint32_t capacity;
    uint32_t mask;
    atomic_uint write;
    atomic_uint read;
    atomic_uint underruns;
    atomic_uint overruns;
};

MboxRing *mbox_ring_create(uint32_t capacity) {
    if (capacity < 4u || (capacity & (capacity - 1u)) != 0u) {
        return NULL;
    }
    MboxRing *ring = calloc(1, sizeof *ring);
    if (ring == NULL) {
        return NULL;
    }
    ring->samples = calloc((size_t)capacity * 2u, sizeof(float));
    if (ring->samples == NULL) {
        free(ring);
        return NULL;
    }
    ring->capacity = capacity;
    ring->mask = capacity - 1u;
    return ring;
}

void mbox_ring_destroy(MboxRing *ring) {
    if (ring == NULL) {
        return;
    }
    free(ring->samples);
    free(ring);
}

void mbox_ring_reset(MboxRing *ring) {
    memset(ring->samples, 0, (size_t)ring->capacity * 2u * sizeof(float));
    atomic_store_explicit(&ring->write, 0u, memory_order_relaxed);
    atomic_store_explicit(&ring->read, 0u, memory_order_relaxed);
}

uint32_t mbox_ring_fill(const MboxRing *ring) {
    uint32_t write = atomic_load_explicit(&ring->write, memory_order_acquire);
    uint32_t read = atomic_load_explicit(&ring->read, memory_order_acquire);
    return write - read;
}

uint32_t mbox_ring_write(MboxRing *ring, const float *interleaved, uint32_t frames) {
    uint32_t write = atomic_load_explicit(&ring->write, memory_order_relaxed);
    uint32_t read = atomic_load_explicit(&ring->read, memory_order_acquire);
    uint32_t space = ring->capacity - (write - read) - 1u;
    uint32_t count = frames < space ? frames : space;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t index = (write + i) & ring->mask;
        ring->samples[index * 2u] = interleaved[i * 2u];
        ring->samples[index * 2u + 1u] = interleaved[i * 2u + 1u];
    }
    atomic_store_explicit(&ring->write, write + count, memory_order_release);
    if (count < frames) {
        atomic_fetch_add_explicit(&ring->overruns, frames - count, memory_order_relaxed);
    }
    return count;
}

uint32_t mbox_ring_read(MboxRing *ring, float *interleaved, uint32_t frames) {
    uint32_t read = atomic_load_explicit(&ring->read, memory_order_relaxed);
    uint32_t write = atomic_load_explicit(&ring->write, memory_order_acquire);
    uint32_t available = write - read;
    uint32_t count = frames < available ? frames : available;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t index = (read + i) & ring->mask;
        interleaved[i * 2u] = ring->samples[index * 2u];
        interleaved[i * 2u + 1u] = ring->samples[index * 2u + 1u];
    }
    for (uint32_t i = count; i < frames; i++) {
        interleaved[i * 2u] = 0.f;
        interleaved[i * 2u + 1u] = 0.f;
    }
    atomic_store_explicit(&ring->read, read + count, memory_order_release);
    if (count < frames) {
        atomic_fetch_add_explicit(&ring->underruns, frames - count, memory_order_relaxed);
    }
    return count;
}

void mbox_ring_prefill_silence(MboxRing *ring, uint32_t frames) {
    if (frames >= ring->capacity) {
        frames = ring->capacity - 1u;
    }
    mbox_ring_reset(ring);
    atomic_store_explicit(&ring->write, frames, memory_order_release);
}

uint32_t mbox_ring_underruns(const MboxRing *ring) {
    return atomic_load_explicit(&ring->underruns, memory_order_relaxed);
}

uint32_t mbox_ring_overruns(const MboxRing *ring) {
    return atomic_load_explicit(&ring->overruns, memory_order_relaxed);
}

void mbox_src_reset(MboxSRC *src) {
    memset(src, 0, sizeof *src);
    src->step = 1.0;
}

void mbox_src_update_step(MboxSRC *src, const MboxRing *ring, uint32_t targetFill) {
    if (targetFill == 0u) {
        return;
    }
    double error = ((double)mbox_ring_fill(ring) - (double)targetFill) / (double)targetFill;
    double limit = (error > 0.5 || error < -0.5) ? 0.01 : 0.0005;
    if (error > limit) {
        error = limit;
    } else if (error < -limit) {
        error = -limit;
    }
    double target = 1.0 + error;
    src->step += (target - src->step) * 0.1;
}

static void src_pull(MboxSRC *src, MboxRing *ring) {
    while (src->position > 16.0 && src->count > 16u) {
        uint32_t drop = (uint32_t)src->position;
        if (drop >= src->count) {
            drop = src->count;
        }
        uint32_t keep = src->count - drop;
        memmove(src->left, src->left + drop, keep * sizeof(float));
        memmove(src->right, src->right + drop, keep * sizeof(float));
        src->count = keep;
        src->position -= (double)drop;
    }
    while (src->count < 64u) {
        float frame[2];
        if (mbox_ring_read(ring, frame, 1u) != 1u) {
            break;
        }
        src->left[src->count] = frame[0];
        src->right[src->count] = frame[1];
        src->count += 1u;
        src->primed = 1;
    }
}

uint32_t mbox_src_produce(MboxSRC *src, MboxRing *ring, float *interleaved, uint32_t frames) {
    for (uint32_t i = 0; i < frames; i++) {
        src_pull(src, ring);
        uint32_t index = (uint32_t)src->position;
        if (!src->primed || index + 1u >= src->count) {
            interleaved[i * 2u] = 0.f;
            interleaved[i * 2u + 1u] = 0.f;
            atomic_fetch_add_explicit(&ring->underruns, 1u, memory_order_relaxed);
            continue;
        }
        float fraction = (float)(src->position - (double)index);
        float inverse = 1.f - fraction;
        interleaved[i * 2u] = src->left[index] * inverse + src->left[index + 1u] * fraction;
        interleaved[i * 2u + 1u] = src->right[index] * inverse + src->right[index + 1u] * fraction;
        src->position += src->step;
    }
    return frames;
}
