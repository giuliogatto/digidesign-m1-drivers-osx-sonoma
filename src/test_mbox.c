#include "MboxFormat.h"
#include "MboxProtocol.h"
#include "MboxRing.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

static void expect(int condition, const char *message) {
    if (!condition) {
        fprintf(stderr, "FAIL %s\n", message);
        failures += 1;
    }
}

static void test_packets(void) {
    uint64_t sum44100 = 0;
    uint64_t sum48000 = 0;
    uint32_t max44100 = 0;
    for (uint64_t frame = 0; frame < 10000; frame++) {
        uint32_t at44100 = MboxFramesInPacket(frame, 44100);
        uint32_t at48000 = MboxFramesInPacket(frame, 48000);
        sum44100 += at44100;
        sum48000 += at48000;
        if (at44100 > max44100) {
            max44100 = at44100;
        }
        expect(at48000 == 48, "48 kHz produces 48 frames per millisecond");
        expect(at44100 * 6u <= kMboxMaxPacket, "44.1 kHz packet fits");
    }
    expect(sum44100 == 441000, "44.1 kHz stays exact over 10 seconds");
    expect(sum48000 == 480000, "48 kHz stays exact over 10 seconds");
    expect(max44100 <= 45, "44.1 kHz packets are 44 or 45 frames");
}

static void test_format(void) {
    const float samples[] = {-1.f, -0.5f, 0.f, 0.5f, 1.f};
    for (size_t i = 0; i < sizeof samples / sizeof samples[0]; i++) {
        uint8_t packed[3];
        MboxPackS24_3BE(packed, samples[i]);
        float unpacked = MboxUnpackS24_3BE(packed);
        float expected = samples[i];
        if (expected > 8388607.f / 8388608.f) {
            expected = 8388607.f / 8388608.f;
        }
        expect(fabsf(unpacked - expected) < 0.00001f, "24-bit round trip");
    }
    uint8_t silence[3] = {0, 0, 0};
    expect(MboxUnpackS24_3BE(silence) == 0.f, "silence unpacks to zero");
    uint8_t negative[3] = {0x80, 0x00, 0x00};
    expect(MboxUnpackS24_3BE(negative) == -1.f, "most negative 24-bit sample");
}

static void test_ring_and_src(void) {
    MboxRing *ring = mbox_ring_create(1024);
    expect(ring != NULL, "ring allocates");
    float input[400];
    for (int i = 0; i < 200; i++) {
        input[i * 2] = (float)i;
        input[i * 2 + 1] = (float)i + 0.25f;
    }
    expect(mbox_ring_write(ring, input, 200) == 200, "ring accepts 200 frames");
    expect(mbox_ring_fill(ring) == 200, "fill matches the write");

    MboxSRC src;
    mbox_src_reset(&src);
    float output[360];
    mbox_src_produce(&src, ring, output, 180);
    int matches = 1;
    for (int i = 0; i < 180; i++) {
        if (fabsf(output[i * 2] - (float)i) > 0.001f || fabsf(output[i * 2 + 1] - ((float)i + 0.25f)) > 0.001f) {
            matches = 0;
            fprintf(stderr, "sample %d is %f/%f\n", i, output[i * 2], output[i * 2 + 1]);
            break;
        }
    }
    expect(matches, "resampler at ratio 1 copies frames");
    expect(mbox_ring_fill(ring) < 200, "resampler consumes input");

    mbox_ring_reset(ring);
    expect(mbox_ring_read(ring, output, 4) == 0, "empty ring underruns");
    mbox_ring_destroy(ring);

    MboxRing *small = mbox_ring_create(8);
    float block[16];
    memset(block, 0, sizeof block);
    expect(mbox_ring_write(small, block, 8) == 7, "ring keeps one slot empty");
    mbox_ring_destroy(small);
}

int main(void) {
    test_packets();
    test_format();
    test_ring_and_src();
    if (failures != 0) {
        fprintf(stderr, "%d test falliti\n", failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
