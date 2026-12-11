#ifndef MBOX_PROTOCOL_H
#define MBOX_PROTOCOL_H

#include <stdint.h>

/* Digidesign Mbox (2001), USB ID 0dba:1000.
   Interfaces are vendor-class, so AppleUSBAudio never claims the device.
   Alt setting 1 on interface 1 exposes two full-speed isochronous endpoints.
   Sample data is stereo 24-bit big-endian packed, the same layout ALSA uses. */

#define kMboxVendorID 0x0dbau
#define kMboxProductID 0x1000u
#define kMbox2ProductID 0x3000u
#define kMbox3ProductID 0x5000u

#define kMboxInterfaceNumber 1u
#define kMboxAltSettingStreaming 1u
#define kMboxAltSettingIdle 0u
#define kMboxEndpointIn 0x81u
#define kMboxEndpointOut 0x02u
#define kMboxMaxPacket 304u
#define kMboxBytesPerFrame 6u
#define kMboxChannels 2u
#define kMboxMaxFramesPerPacket (kMboxMaxPacket / kMboxBytesPerFrame)

#define kMboxRate44100 44100u
#define kMboxRate48000 48000u

/* Firmware older than 0.22 (bcdDevice 0x0022) has a known burst-noise bug. */
#define kMboxFirmwareQuiet 0x0022u

/* Class requests. wIndex 0x0500 is the input selector (1 = analog, 2 = S/PDIF).
   The clock is the standard audio-class sample-rate control on endpoint 0x81:
   three little-endian bytes, or 00 00 00 to lock to S/PDIF. */
#define kMboxRequestSet 0x01u
#define kMboxRequestGet 0x81u
#define kMboxSelectorValue 0x0000u
#define kMboxSelectorIndex 0x0500u
#define kMboxSelectorAnalog 0x01u
#define kMboxSelectorSPDIF 0x02u
#define kMboxClockValue 0x0100u

#define kMboxPacketsPerURB 8u
#define kMboxURBCount 4u
#define kMboxScheduleLeadFrames 10u

#define kMboxRingFrames 16384u
#define kMboxTargetFill 1024u
#define kMboxZeroTimestampPeriod 12288u
#define kMboxSafetyOffset 128u
#define kMboxBufferDefault 512u
#define kMboxBufferMin 128u
#define kMboxBufferMax 2048u

#define kMboxItemInternal 1u
#define kMboxItemSPDIF 2u
#define kMboxItemAnalog 1u

static inline uint32_t MboxFramesInPacket(uint64_t frameNumber, uint32_t sampleRate) {
    uint64_t start = (frameNumber * (uint64_t)sampleRate) / 1000ull;
    uint64_t end = ((frameNumber + 1ull) * (uint64_t)sampleRate) / 1000ull;
    uint32_t frames = (uint32_t)(end - start);
    if (frames < 1u) {
        frames = 1u;
    }
    if (frames > kMboxMaxFramesPerPacket) {
        frames = kMboxMaxFramesPerPacket;
    }
    return frames;
}

static inline int MboxRateIsValid(uint32_t rate) {
    return rate == kMboxRate44100 || rate == kMboxRate48000;
}

#endif
