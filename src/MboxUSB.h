#ifndef MBOX_USB_H
#define MBOX_USB_H

#include "MboxRing.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct MboxEngineOpaque *MboxEngineRef;

typedef struct MboxConfig {
    uint32_t sampleRate;
    bool inputSPDIF;
    bool clockSPDIF;
} MboxConfig;

typedef struct MboxInfo {
    uint16_t bcdDevice;
    uint32_t clockRate;
    bool clockSPDIF;
    bool inputSPDIF;
    int firmwareOK;
    char product[128];
    char firmware[16];
} MboxInfo;

typedef void (*MboxPresenceCallback)(bool present, void *context);

/* 1 = Mbox 1, 0 = niente, -1 = un'altra Mbox Digidesign (il pid è in productOut). */
int MboxEngineScan(uint16_t *productOut);
bool MboxEngineIsPresent(void);
void MboxEngineWatchPresence(MboxPresenceCallback callback, void *context);

MboxEngineRef MboxEngineCreate(void);
void MboxEngineDestroy(MboxEngineRef engine);

bool MboxEngineOpen(MboxEngineRef engine, const MboxConfig *config, char *error, size_t errorLen);
void MboxEngineClose(MboxEngineRef engine);
bool MboxEngineIsOpen(MboxEngineRef engine);
bool MboxEngineCopyInfo(MboxEngineRef engine, MboxInfo *info);

bool MboxEngineSetSampleRate(MboxEngineRef engine, uint32_t sampleRate, char *error, size_t errorLen);
bool MboxEngineSetRouting(MboxEngineRef engine, bool inputSPDIF, bool clockSPDIF, char *error, size_t errorLen);

bool MboxEngineStart(MboxEngineRef engine, MboxRing *playback, MboxRing *capture, char *error, size_t errorLen);
void MboxEngineStop(MboxEngineRef engine);

#endif
