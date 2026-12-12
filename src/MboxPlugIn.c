#include "MboxLog.h"
#include "MboxProtocol.h"
#include "MboxRing.h"
#include "MboxUSB.h"

#include <CoreAudio/AudioHardware.h>
#include <CoreAudio/AudioServerPlugIn.h>
#include <math.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

enum {
    kObjectID_Plugin = kAudioObjectPlugInObject,
    kObjectID_Device = 2,
    kObjectID_StreamInput = 3,
    kObjectID_StreamOutput = 4,
    kObjectID_Clock = 5,
    kObjectID_InputSource = 6,
    kObjectID_Box = 7
};

enum {
    kChangeNone = 0,
    kChangeSampleRate = 1,
    kChangeBuffer = 2
};

static AudioServerPlugInHostRef gHost = NULL;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static MboxEngineRef gUSB = NULL;
static MboxRing *gPlayback = NULL;
static MboxRing *gCapture = NULL;
static MboxSRC gCaptureSRC;
static int gPresent = 0;
static int gIOCount = 0;
static int gInitialized = 0;
static UInt32 gRefCount = 0;
static UInt32 gSampleRate = kMboxRate48000;
static UInt32 gBufferFrames = kMboxBufferDefault;
static UInt32 gInputItem = kMboxItemAnalog;
static UInt32 gClockItem = kMboxItemInternal;
static UInt64 gClockSeed = 1;
static Float64 gTicksPerFrame = 0;
static UInt64 gAnchorHost = 0;
static Float64 gAnchorSample = 0;
static atomic_bool gRunning = false;
static bool gCaptureReady = false;
static Float64 gPendingRate = kMboxRate48000;
static UInt32 gPendingBuffer = kMboxBufferDefault;

static struct MboxPlugIn {
    AudioServerPlugInDriverInterface *vtable;
} gPlugIn;

static void update_ticks(void) {
    mach_timebase_info_data_t info;
    mach_timebase_info(&info);
    double ticksPerSecond = 1e9 * ((double)info.denom / (double)info.numer);
    gTicksPerFrame = ticksPerSecond / (double)gSampleRate;
}

static bool input_is_spdif(void) {
    return gInputItem == kMboxItemSPDIF;
}

static bool clock_is_spdif(void) {
    return gClockItem == kMboxItemSPDIF;
}

static UInt32 latency_frames(void) {
    return (kMboxURBCount * kMboxPacketsPerURB * gSampleRate) / 1000u + kMboxTargetFill;
}

static void save_settings(void) {
    if (gHost == NULL || gHost->WriteToStorage == NULL) {
        return;
    }
    int rate = (int)gSampleRate;
    int buffer = (int)gBufferFrames;
    CFNumberRef rateNumber = CFNumberCreate(NULL, kCFNumberIntType, &rate);
    CFNumberRef bufferNumber = CFNumberCreate(NULL, kCFNumberIntType, &buffer);
    const void *keys[] = {CFSTR("sampleRate"), CFSTR("bufferFrames"), CFSTR("inputSPDIF"), CFSTR("clockSPDIF")};
    const void *values[] = {
        rateNumber,
        bufferNumber,
        input_is_spdif() ? kCFBooleanTrue : kCFBooleanFalse,
        clock_is_spdif() ? kCFBooleanTrue : kCFBooleanFalse
    };
    CFDictionaryRef settings = CFDictionaryCreate(NULL, keys, values, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    gHost->WriteToStorage(gHost, CFSTR("settings"), settings);
    CFRelease(settings);
    CFRelease(rateNumber);
    CFRelease(bufferNumber);
}

static void load_settings(void) {
    if (gHost == NULL || gHost->CopyFromStorage == NULL) {
        return;
    }
    CFPropertyListRef data = NULL;
    if (gHost->CopyFromStorage(gHost, CFSTR("settings"), &data) != kAudioHardwareNoError || data == NULL) {
        return;
    }
    if (CFGetTypeID(data) == CFDictionaryGetTypeID()) {
        CFDictionaryRef settings = (CFDictionaryRef)data;
        CFNumberRef rateNumber = CFDictionaryGetValue(settings, CFSTR("sampleRate"));
        CFNumberRef bufferNumber = CFDictionaryGetValue(settings, CFSTR("bufferFrames"));
        int rate = 0;
        int buffer = 0;
        if (rateNumber != NULL && CFNumberGetValue(rateNumber, kCFNumberIntType, &rate) && MboxRateIsValid((uint32_t)rate)) {
            gSampleRate = (UInt32)rate;
        }
        if (bufferNumber != NULL && CFNumberGetValue(bufferNumber, kCFNumberIntType, &buffer) &&
            buffer >= (int)kMboxBufferMin && buffer <= (int)kMboxBufferMax) {
            gBufferFrames = (UInt32)buffer;
        }
        CFBooleanRef input = CFDictionaryGetValue(settings, CFSTR("inputSPDIF"));
        CFBooleanRef clock = CFDictionaryGetValue(settings, CFSTR("clockSPDIF"));
        if (input != NULL) {
            gInputItem = CFBooleanGetValue(input) ? kMboxItemSPDIF : kMboxItemAnalog;
        }
        if (clock != NULL) {
            gClockItem = CFBooleanGetValue(clock) ? kMboxItemSPDIF : kMboxItemInternal;
        }
    }
    CFRelease(data);
}

static void notify_plugin_devices(void) {
    if (gHost == NULL) {
        return;
    }
    AudioObjectPropertyAddress address = {
        kAudioPlugInPropertyDeviceList,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    gHost->PropertiesChanged(gHost, kObjectID_Plugin, 1, &address);
}

static void on_presence(bool present, void *context) {
    (void)context;
    MboxEngineRef doomed = NULL;
    int changed = 0;
    pthread_mutex_lock(&gLock);
    int next = present ? 1 : 0;
    if (gPresent != next) {
        gPresent = next;
        changed = 1;
        if (!present) {
            doomed = gUSB;
            gUSB = NULL;
            gIOCount = 0;
            atomic_store(&gRunning, false);
        }
    }
    pthread_mutex_unlock(&gLock);
    if (doomed != NULL) {
        mbox_log("Mbox scollegata");
        MboxEngineStop(doomed);
        MboxEngineClose(doomed);
        MboxEngineDestroy(doomed);
    } else if (present && changed) {
        mbox_log("Mbox collegata");
    }
    if (changed) {
        notify_plugin_devices();
    }
}

static HRESULT Mbox_QueryInterface(void *driver, REFIID uuid, LPVOID *interface) {
    HRESULT result = E_NOINTERFACE;
    CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(kCFAllocatorDefault, uuid);
    if (requested != NULL) {
        if (CFEqual(requested, IUnknownUUID) || CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID)) {
            *interface = driver;
            gRefCount += 1;
            result = S_OK;
        }
        CFRelease(requested);
    }
    return result;
}

static ULONG Mbox_AddRef(void *driver) {
    (void)driver;
    gRefCount += 1;
    return gRefCount;
}

static ULONG Mbox_Release(void *driver) {
    (void)driver;
    if (gRefCount > 0) {
        gRefCount -= 1;
    }
    return gRefCount;
}

static OSStatus Mbox_Initialize(AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef host) {
    (void)driver;
    gHost = host;
    update_ticks();
    mbox_src_reset(&gCaptureSRC);
    if (gPlayback == NULL) {
        gPlayback = mbox_ring_create(kMboxRingFrames);
    }
    if (gCapture == NULL) {
        gCapture = mbox_ring_create(kMboxRingFrames);
    }
    if (gPlayback == NULL || gCapture == NULL) {
        return kAudioHardwareUnspecifiedError;
    }
    load_settings();
    pthread_mutex_lock(&gLock);
    gPresent = MboxEngineIsPresent() ? 1 : 0;
    pthread_mutex_unlock(&gLock);
    MboxEngineWatchPresence(on_presence, NULL);
    gInitialized = 1;
    mbox_log("driver inizializzato, Mbox %s", gPresent ? "presente" : "non collegata");
    return kAudioHardwareNoError;
}

static OSStatus Mbox_CreateDevice(AudioServerPlugInDriverRef driver, CFDictionaryRef description,
                                  const AudioServerPlugInClientInfo *clientInfo, AudioObjectID *deviceID) {
    (void)driver;
    (void)description;
    (void)clientInfo;
    (void)deviceID;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus Mbox_DestroyDevice(AudioServerPlugInDriverRef driver, AudioObjectID deviceID) {
    (void)driver;
    (void)deviceID;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus Mbox_AddDeviceClient(AudioServerPlugInDriverRef driver, AudioObjectID deviceID,
                                     const AudioServerPlugInClientInfo *clientInfo) {
    (void)driver;
    (void)deviceID;
    (void)clientInfo;
    return kAudioHardwareNoError;
}

static OSStatus Mbox_RemoveDeviceClient(AudioServerPlugInDriverRef driver, AudioObjectID deviceID,
                                        const AudioServerPlugInClientInfo *clientInfo) {
    (void)driver;
    (void)deviceID;
    (void)clientInfo;
    return kAudioHardwareNoError;
}

static OSStatus Mbox_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef driver, AudioObjectID deviceID,
                                                      UInt64 changeAction, void *changeInfo) {
    (void)driver;
    (void)deviceID;
    (void)changeInfo;
    if (changeAction == kChangeSampleRate) {
        UInt32 rate = (UInt32)llround(gPendingRate);
        if (!MboxRateIsValid(rate)) {
            return kAudioDeviceUnsupportedFormatError;
        }
        gSampleRate = rate;
        update_ticks();
        gAnchorHost = mach_absolute_time();
        gAnchorSample = 0;
        gClockSeed += 1;
        pthread_mutex_lock(&gLock);
        MboxEngineRef usb = gUSB;
        pthread_mutex_unlock(&gLock);
        if (usb != NULL) {
            char error[256];
            if (!MboxEngineSetSampleRate(usb, gSampleRate, error, sizeof error)) {
                mbox_log("sample rate non applicato all'hardware: %s", error);
            }
        }
        mbox_log("sample rate %u", gSampleRate);
    } else if (changeAction == kChangeBuffer) {
        if (gPendingBuffer < kMboxBufferMin || gPendingBuffer > kMboxBufferMax) {
            return kAudioHardwareIllegalOperationError;
        }
        gBufferFrames = gPendingBuffer;
    } else {
        return kAudioHardwareIllegalOperationError;
    }
    save_settings();
    return kAudioHardwareNoError;
}

static OSStatus Mbox_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef driver, AudioObjectID deviceID,
                                                    UInt64 changeAction, void *changeInfo) {
    (void)driver;
    (void)deviceID;
    (void)changeAction;
    (void)changeInfo;
    return kAudioHardwareNoError;
}

static CFStringRef retained(CFStringRef string) {
    return (CFStringRef)CFRetain(string);
}

static int class_requested(AudioClassID cls, AudioClassID base, const AudioClassID *list, UInt32 count) {
    if (count == 0) {
        return 1;
    }
    for (UInt32 i = 0; i < count; i++) {
        AudioClassID item = list[i];
        if (item == cls || item == base || item == kAudioObjectClassID) {
            return 1;
        }
        if ((cls == kAudioClockSourceControlClassID || cls == kAudioDataSourceControlClassID) &&
            (item == kAudioControlClassID || item == kAudioSelectorControlClassID)) {
            return 1;
        }
    }
    return 0;
}

static OSStatus write_bytes(const void *value, UInt32 valueSize, UInt32 inSize, UInt32 *outSize, void *out) {
    if (outSize != NULL) {
        *outSize = valueSize;
    }
    if (out == NULL) {
        return kAudioHardwareNoError;
    }
    if (inSize < valueSize) {
        return kAudioHardwareBadPropertySizeError;
    }
    if (valueSize > 0 && value != NULL) {
        memcpy(out, value, valueSize);
    }
    return kAudioHardwareNoError;
}

static OSStatus write_u32(UInt32 value, UInt32 inSize, UInt32 *outSize, void *out) {
    return write_bytes(&value, sizeof value, inSize, outSize, out);
}

static OSStatus write_f64(Float64 value, UInt32 inSize, UInt32 *outSize, void *out) {
    return write_bytes(&value, sizeof value, inSize, outSize, out);
}

static OSStatus write_string(CFStringRef string, UInt32 inSize, UInt32 *outSize, void *out) {
    if (outSize != NULL) {
        *outSize = (UInt32)sizeof(CFStringRef);
    }
    if (out == NULL) {
        return kAudioHardwareNoError;
    }
    if (inSize < sizeof(CFStringRef)) {
        return kAudioHardwareBadPropertySizeError;
    }
    *(CFStringRef *)out = retained(string);
    return kAudioHardwareNoError;
}

static Boolean plugin_has(const AudioObjectPropertyAddress *address) {
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyName:
        case kAudioPlugInPropertyDeviceList:
        case kAudioPlugInPropertyTranslateUIDToDevice:
        case kAudioPlugInPropertyBoxList:
        case kAudioPlugInPropertyTranslateUIDToBox:
        case kAudioPlugInPropertyClockDeviceList:
        case kAudioPlugInPropertyTranslateUIDToClockDevice:
        case kAudioPlugInPropertyBundleID:
        case kAudioObjectPropertyOwnedObjects:
            return true;
        default:
            return false;
    }
}

static Boolean device_has(const AudioObjectPropertyAddress *address) {
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyModelName:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioObjectPropertyControlList:
        case kAudioObjectPropertyElementName:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyRelatedDevices:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertyStreams:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyNominalSampleRate:
        case kAudioDevicePropertyAvailableNominalSampleRates:
        case kAudioDevicePropertyIsHidden:
            return true;
        case kAudioDevicePropertyPreferredChannelsForStereo:
        case kAudioDevicePropertyPreferredChannelLayout:
            return address->mScope == kAudioObjectPropertyScopeInput ||
                   address->mScope == kAudioObjectPropertyScopeOutput;
        case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyStreamConfiguration:
        case kAudioDevicePropertyBufferFrameSize:
        case kAudioDevicePropertyBufferFrameSizeRange:
            return true;
        default:
            return false;
    }
}

static Boolean stream_has(const AudioObjectPropertyAddress *address) {
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
        case kAudioObjectPropertyOwnedObjects:
            return true;
        default:
            return false;
    }
}

static Boolean box_has(const AudioObjectPropertyAddress *address) {
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyModelName:
        case kAudioBoxPropertyBoxUID:
        case kAudioBoxPropertyTransportType:
        case kAudioBoxPropertyHasAudio:
        case kAudioBoxPropertyHasVideo:
        case kAudioBoxPropertyHasMIDI:
        case kAudioBoxPropertyIsProtected:
        case kAudioBoxPropertyAcquired:
        case kAudioBoxPropertyAcquisitionFailed:
        case kAudioBoxPropertyDeviceList:
        case kAudioBoxPropertyClockDeviceList:
            return true;
        default:
            return false;
    }
}

static Boolean control_has(const AudioObjectPropertyAddress *address) {
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioSelectorControlPropertyCurrentItem:
        case kAudioSelectorControlPropertyAvailableItems:
        case kAudioSelectorControlPropertyItemName:
        case kAudioSelectorControlPropertyItemKind:
            return true;
        default:
            return false;
    }
}

static Boolean Mbox_HasProperty(AudioServerPlugInDriverRef driver, AudioObjectID objectID, pid_t client,
                                const AudioObjectPropertyAddress *address) {
    (void)driver;
    (void)client;
    if (objectID == kObjectID_Plugin) {
        return plugin_has(address);
    }
    if (objectID == kObjectID_Device) {
        return device_has(address);
    }
    if (objectID == kObjectID_StreamInput || objectID == kObjectID_StreamOutput) {
        return stream_has(address);
    }
    if (objectID == kObjectID_Clock || objectID == kObjectID_InputSource) {
        return control_has(address);
    }
    if (objectID == kObjectID_Box) {
        return box_has(address);
    }
    return false;
}

static OSStatus Mbox_IsPropertySettable(AudioServerPlugInDriverRef driver, AudioObjectID objectID, pid_t client,
                                        const AudioObjectPropertyAddress *address, Boolean *settable) {
    (void)driver;
    (void)client;
    if (!Mbox_HasProperty(driver, objectID, client, address)) {
        return kAudioHardwareUnknownPropertyError;
    }
    *settable = false;
    if (objectID == kObjectID_Device &&
        (address->mSelector == kAudioDevicePropertyNominalSampleRate ||
         address->mSelector == kAudioDevicePropertyBufferFrameSize)) {
        *settable = true;
    }
    if ((objectID == kObjectID_Clock || objectID == kObjectID_InputSource) &&
        address->mSelector == kAudioSelectorControlPropertyCurrentItem) {
        *settable = true;
    }
    return kAudioHardwareNoError;
}

static void stream_format(AudioStreamBasicDescription *format) {
    memset(format, 0, sizeof *format);
    format->mSampleRate = gSampleRate;
    format->mFormatID = kAudioFormatLinearPCM;
    format->mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    format->mBytesPerPacket = kMboxChannels * sizeof(Float32);
    format->mFramesPerPacket = 1;
    format->mBytesPerFrame = kMboxChannels * sizeof(Float32);
    format->mChannelsPerFrame = kMboxChannels;
    format->mBitsPerChannel = 32;
}

static UInt32 owned_collect(AudioObjectID objectID, AudioObjectPropertyScope scope, const AudioClassID *list,
                            UInt32 count, AudioObjectID *destination, UInt32 capacity) {
    AudioObjectID found[8];
    UInt32 foundCount = 0;
    if (objectID == kObjectID_Plugin) {
        if (class_requested(kAudioBoxClassID, kAudioBoxClassID, list, count)) {
            found[foundCount++] = kObjectID_Box;
        }
        if (gPresent && class_requested(kAudioDeviceClassID, kAudioDeviceClassID, list, count)) {
            found[foundCount++] = kObjectID_Device;
        }
    } else if (objectID == kObjectID_Device) {
        int wantInput = scope == kAudioObjectPropertyScopeGlobal || scope == kAudioObjectPropertyScopeInput;
        int wantOutput = scope == kAudioObjectPropertyScopeGlobal || scope == kAudioObjectPropertyScopeOutput;
        if (wantInput && class_requested(kAudioStreamClassID, kAudioStreamClassID, list, count)) {
            found[foundCount++] = kObjectID_StreamInput;
        }
        if (wantOutput && class_requested(kAudioStreamClassID, kAudioStreamClassID, list, count)) {
            found[foundCount++] = kObjectID_StreamOutput;
        }
        if ((scope == kAudioObjectPropertyScopeGlobal || scope == kAudioObjectPropertyScopeOutput) &&
            class_requested(kAudioClockSourceControlClassID, kAudioSelectorControlClassID, list, count)) {
            found[foundCount++] = kObjectID_Clock;
        }
        if ((scope == kAudioObjectPropertyScopeGlobal || scope == kAudioObjectPropertyScopeInput) &&
            class_requested(kAudioDataSourceControlClassID, kAudioSelectorControlClassID, list, count)) {
            found[foundCount++] = kObjectID_InputSource;
        }
    }
    if (destination != NULL) {
        UInt32 copy = foundCount < capacity ? foundCount : capacity;
        memcpy(destination, found, copy * sizeof(AudioObjectID));
    }
    return foundCount;
}

static OSStatus plugin_get(const AudioObjectPropertyAddress *address, UInt32 qualifierSize, const void *qualifier,
                           UInt32 inSize, UInt32 *outSize, void *out) {
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass:
            return write_u32(kAudioObjectClassID, inSize, outSize, out);
        case kAudioObjectPropertyClass:
            return write_u32(kAudioPlugInClassID, inSize, outSize, out);
        case kAudioObjectPropertyOwner:
            return write_u32(kAudioObjectUnknown, inSize, outSize, out);
        case kAudioObjectPropertyManufacturer:
            return write_string(CFSTR("Digidesign"), inSize, outSize, out);
        case kAudioObjectPropertyName:
            return write_string(CFSTR("Mbox 1"), inSize, outSize, out);
        case kAudioPlugInPropertyBundleID:
            return write_string(CFSTR("com.globalbit.mbox1.driver"), inSize, outSize, out);
        case kAudioPlugInPropertyDeviceList: {
            AudioObjectID device = kObjectID_Device;
            UInt32 count = gPresent ? 1u : 0u;
            return write_bytes(gPresent ? &device : NULL, count * sizeof device, inSize, outSize, out);
        }
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            AudioObjectID device = kAudioObjectUnknown;
            if (qualifier != NULL && qualifierSize >= sizeof(CFStringRef)) {
                CFStringRef uid = *(CFStringRef *)qualifier;
                if (uid != NULL && CFGetTypeID(uid) == CFStringGetTypeID() &&
                    CFStringCompare(uid, CFSTR("com.globalbit.mbox1"), 0) == kCFCompareEqualTo && gPresent) {
                    device = kObjectID_Device;
                }
            }
            return write_u32(device, inSize, outSize, out);
        }
        case kAudioPlugInPropertyBoxList: {
            AudioObjectID box = kObjectID_Box;
            return write_bytes(&box, sizeof box, inSize, outSize, out);
        }
        case kAudioPlugInPropertyTranslateUIDToBox: {
            AudioObjectID box = kAudioObjectUnknown;
            if (qualifier != NULL && qualifierSize >= sizeof(CFStringRef)) {
                CFStringRef uid = *(CFStringRef *)qualifier;
                if (uid != NULL && CFGetTypeID(uid) == CFStringGetTypeID() &&
                    CFStringCompare(uid, CFSTR("com.globalbit.mbox1.box"), 0) == kCFCompareEqualTo) {
                    box = kObjectID_Box;
                }
            }
            return write_u32(box, inSize, outSize, out);
        }
        case kAudioPlugInPropertyClockDeviceList:
            return write_bytes(NULL, 0, inSize, outSize, out);
        case kAudioPlugInPropertyTranslateUIDToClockDevice:
            return write_u32(kAudioObjectUnknown, inSize, outSize, out);
        case kAudioObjectPropertyOwnedObjects: {
            const AudioClassID *list = (const AudioClassID *)qualifier;
            UInt32 count = qualifierSize / (UInt32)sizeof(AudioClassID);
            AudioObjectID ids[4];
            UInt32 found = owned_collect(kObjectID_Plugin, address->mScope, list, count, ids, 4);
            return write_bytes(ids, found * sizeof(AudioObjectID), inSize, outSize, out);
        }
        default:
            return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus device_get(const AudioObjectPropertyAddress *address, UInt32 qualifierSize, const void *qualifier,
                           UInt32 inSize, UInt32 *outSize, void *out) {
    (void)qualifierSize;
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass:
            return write_u32(kAudioObjectClassID, inSize, outSize, out);
        case kAudioObjectPropertyClass:
            return write_u32(kAudioDeviceClassID, inSize, outSize, out);
        case kAudioObjectPropertyOwner:
            return write_u32(kObjectID_Plugin, inSize, outSize, out);
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyElementName:
            if (address->mElement == 1) {
                return write_string(CFSTR("Sinistra"), inSize, outSize, out);
            }
            if (address->mElement == 2) {
                return write_string(CFSTR("Destra"), inSize, outSize, out);
            }
            return write_string(CFSTR("Digidesign Mbox"), inSize, outSize, out);
        case kAudioObjectPropertyManufacturer:
            return write_string(CFSTR("Digidesign"), inSize, outSize, out);
        case kAudioObjectPropertyModelName:
            return write_string(CFSTR("Mbox"), inSize, outSize, out);
        case kAudioDevicePropertyDeviceUID:
            return write_string(CFSTR("com.globalbit.mbox1"), inSize, outSize, out);
        case kAudioDevicePropertyModelUID:
            return write_string(CFSTR("Digidesign Mbox 1"), inSize, outSize, out);
        case kAudioDevicePropertyTransportType:
            return write_u32(kAudioDeviceTransportTypeUSB, inSize, outSize, out);
        case kAudioDevicePropertyRelatedDevices:
            return write_u32(kObjectID_Device, inSize, outSize, out);
        case kAudioDevicePropertyClockDomain:
            return write_u32('mbox', inSize, outSize, out);
        case kAudioDevicePropertyDeviceIsAlive:
            return write_u32(gPresent ? 1u : 0u, inSize, outSize, out);
        case kAudioDevicePropertyDeviceIsRunning:
            return write_u32(atomic_load(&gRunning) ? 1u : 0u, inSize, outSize, out);
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            return write_u32(1u, inSize, outSize, out);
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            return write_u32(address->mScope == kAudioObjectPropertyScopeInput ? 0u : 1u, inSize, outSize, out);
        case kAudioDevicePropertyLatency:
            return write_u32(latency_frames(), inSize, outSize, out);
        case kAudioDevicePropertySafetyOffset:
            return write_u32(kMboxSafetyOffset, inSize, outSize, out);
        case kAudioDevicePropertyZeroTimeStampPeriod:
            return write_u32(kMboxZeroTimestampPeriod, inSize, outSize, out);
        case kAudioDevicePropertyIsHidden:
            return write_u32(0u, inSize, outSize, out);
        case kAudioDevicePropertyNominalSampleRate:
            return write_f64(gSampleRate, inSize, outSize, out);
        case kAudioDevicePropertyBufferFrameSize:
            return write_u32(gBufferFrames, inSize, outSize, out);
        case kAudioDevicePropertyBufferFrameSizeRange: {
            AudioValueRange range = {kMboxBufferMin, kMboxBufferMax};
            return write_bytes(&range, sizeof range, inSize, outSize, out);
        }
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            AudioValueRange rates[2] = {{kMboxRate44100, kMboxRate44100}, {kMboxRate48000, kMboxRate48000}};
            return write_bytes(rates, sizeof rates, inSize, outSize, out);
        }
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            UInt32 channels[2] = {1u, 2u};
            return write_bytes(channels, sizeof channels, inSize, outSize, out);
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            AudioChannelLayout layout;
            UInt32 layoutSize = (UInt32)offsetof(AudioChannelLayout, mChannelDescriptions);
            memset(&layout, 0, sizeof layout);
            layout.mChannelLayoutTag = kAudioChannelLayoutTag_Stereo;
            return write_bytes(&layout, layoutSize, inSize, outSize, out);
        }
        case kAudioDevicePropertyStreams: {
            AudioObjectID ids[2];
            UInt32 count = 0;
            if (address->mScope == kAudioObjectPropertyScopeInput) {
                ids[count++] = kObjectID_StreamInput;
            } else if (address->mScope == kAudioObjectPropertyScopeOutput) {
                ids[count++] = kObjectID_StreamOutput;
            } else {
                ids[count++] = kObjectID_StreamOutput;
                ids[count++] = kObjectID_StreamInput;
            }
            return write_bytes(ids, count * sizeof(AudioObjectID), inSize, outSize, out);
        }
        case kAudioDevicePropertyStreamConfiguration: {
            AudioBufferList buffers;
            memset(&buffers, 0, sizeof buffers);
            buffers.mNumberBuffers = 1;
            buffers.mBuffers[0].mNumberChannels = kMboxChannels;
            return write_bytes(&buffers, sizeof buffers, inSize, outSize, out);
        }
        case kAudioObjectPropertyOwnedObjects:
        case kAudioObjectPropertyControlList: {
            const AudioClassID *list = address->mSelector == kAudioObjectPropertyControlList ? NULL : (const AudioClassID *)qualifier;
            UInt32 count = address->mSelector == kAudioObjectPropertyControlList ? 0 : qualifierSize / (UInt32)sizeof(AudioClassID);
            if (address->mSelector == kAudioObjectPropertyControlList) {
                list = (const AudioClassID[]){kAudioControlClassID};
                count = 1;
            }
            AudioObjectID ids[4];
            UInt32 found = owned_collect(kObjectID_Device, address->mScope, list, count, ids, 4);
            return write_bytes(ids, found * sizeof(AudioObjectID), inSize, outSize, out);
        }
        default:
            return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus stream_get(AudioObjectID objectID, const AudioObjectPropertyAddress *address, UInt32 inSize,
                           UInt32 *outSize, void *out) {
    int input = objectID == kObjectID_StreamInput;
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass:
            return write_u32(kAudioObjectClassID, inSize, outSize, out);
        case kAudioObjectPropertyClass:
            return write_u32(kAudioStreamClassID, inSize, outSize, out);
        case kAudioObjectPropertyOwner:
            return write_u32(kObjectID_Device, inSize, outSize, out);
        case kAudioObjectPropertyName:
            return write_string(input ? CFSTR("Ingresso") : CFSTR("Uscita"), inSize, outSize, out);
        case kAudioStreamPropertyIsActive:
            return write_u32(atomic_load(&gRunning) ? 1u : 0u, inSize, outSize, out);
        case kAudioStreamPropertyDirection:
            return write_u32(input ? 1u : 0u, inSize, outSize, out);
        case kAudioStreamPropertyTerminalType:
            return write_u32(input ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeHeadphones, inSize, outSize, out);
        case kAudioStreamPropertyStartingChannel:
            return write_u32(1u, inSize, outSize, out);
        case kAudioStreamPropertyLatency:
            return write_u32(0u, inSize, outSize, out);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: {
            AudioStreamBasicDescription format;
            stream_format(&format);
            return write_bytes(&format, sizeof format, inSize, outSize, out);
        }
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            AudioStreamRangedDescription ranges[2];
            UInt32 rates[2] = {kMboxRate44100, kMboxRate48000};
            memset(ranges, 0, sizeof ranges);
            for (int i = 0; i < 2; i++) {
                stream_format(&ranges[i].mFormat);
                ranges[i].mFormat.mSampleRate = rates[i];
                ranges[i].mSampleRateRange.mMinimum = rates[i];
                ranges[i].mSampleRateRange.mMaximum = rates[i];
            }
            return write_bytes(ranges, sizeof ranges, inSize, outSize, out);
        }
        case kAudioObjectPropertyOwnedObjects:
            return write_bytes(NULL, 0, inSize, outSize, out);
        default:
            return kAudioHardwareUnknownPropertyError;
    }
}

static CFStringRef item_name(AudioObjectID objectID, UInt32 item) {
    if (objectID == kObjectID_Clock) {
        return item == kMboxItemSPDIF ? CFSTR("S/PDIF") : CFSTR("Interno");
    }
    return item == kMboxItemSPDIF ? CFSTR("S/PDIF") : CFSTR("Analogico");
}

static OSStatus box_get(const AudioObjectPropertyAddress *address, UInt32 inSize, UInt32 *outSize, void *out) {
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass:
            return write_u32(kAudioObjectClassID, inSize, outSize, out);
        case kAudioObjectPropertyClass:
            return write_u32(kAudioBoxClassID, inSize, outSize, out);
        case kAudioObjectPropertyOwner:
            return write_u32(kObjectID_Plugin, inSize, outSize, out);
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyModelName:
            return write_string(CFSTR("Digidesign Mbox"), inSize, outSize, out);
        case kAudioObjectPropertyManufacturer:
            return write_string(CFSTR("Digidesign"), inSize, outSize, out);
        case kAudioBoxPropertyBoxUID:
            return write_string(CFSTR("com.globalbit.mbox1.box"), inSize, outSize, out);
        case kAudioBoxPropertyTransportType:
            return write_u32(kAudioDeviceTransportTypeUSB, inSize, outSize, out);
        case kAudioBoxPropertyHasAudio:
            return write_u32(1u, inSize, outSize, out);
        case kAudioBoxPropertyHasVideo:
        case kAudioBoxPropertyHasMIDI:
        case kAudioBoxPropertyIsProtected:
        case kAudioBoxPropertyAcquisitionFailed:
            return write_u32(0u, inSize, outSize, out);
        case kAudioBoxPropertyAcquired:
            return write_u32(gPresent ? 1u : 0u, inSize, outSize, out);
        case kAudioBoxPropertyDeviceList: {
            AudioObjectID device = kObjectID_Device;
            UInt32 count = gPresent ? 1u : 0u;
            return write_bytes(gPresent ? &device : NULL, count * sizeof device, inSize, outSize, out);
        }
        case kAudioBoxPropertyClockDeviceList:
            return write_bytes(NULL, 0, inSize, outSize, out);
        default:
            return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus control_get(AudioObjectID objectID, const AudioObjectPropertyAddress *address, UInt32 qualifierSize,
                            const void *qualifier, UInt32 inSize, UInt32 *outSize, void *out) {
    int clock = objectID == kObjectID_Clock;
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass:
            return write_u32(kAudioSelectorControlClassID, inSize, outSize, out);
        case kAudioObjectPropertyClass:
            return write_u32(clock ? kAudioClockSourceControlClassID : kAudioDataSourceControlClassID, inSize, outSize, out);
        case kAudioObjectPropertyOwner:
            return write_u32(kObjectID_Device, inSize, outSize, out);
        case kAudioObjectPropertyName:
            return write_string(clock ? CFSTR("Clock") : CFSTR("Ingresso"), inSize, outSize, out);
        case kAudioControlPropertyScope:
            return write_u32(clock ? kAudioObjectPropertyScopeGlobal : kAudioObjectPropertyScopeInput, inSize, outSize, out);
        case kAudioControlPropertyElement:
            return write_u32(kAudioObjectPropertyElementMain, inSize, outSize, out);
        case kAudioSelectorControlPropertyCurrentItem:
            return write_u32(clock ? gClockItem : gInputItem, inSize, outSize, out);
        case kAudioSelectorControlPropertyAvailableItems: {
            UInt32 items[2] = {clock ? kMboxItemInternal : kMboxItemAnalog, kMboxItemSPDIF};
            return write_bytes(items, sizeof items, inSize, outSize, out);
        }
        case kAudioSelectorControlPropertyItemName: {
            if (qualifier == NULL || qualifierSize < sizeof(UInt32)) {
                return kAudioHardwareBadPropertySizeError;
            }
            return write_string(item_name(objectID, *(const UInt32 *)qualifier), inSize, outSize, out);
        }
        case kAudioSelectorControlPropertyItemKind: {
            if (qualifier == NULL || qualifierSize < sizeof(UInt32)) {
                return kAudioHardwareBadPropertySizeError;
            }
            UInt32 item = *(const UInt32 *)qualifier;
            UInt32 kind = kAudioSelectorControlItemKindSpacer;
            if (clock && item == kMboxItemInternal) {
                kind = kAudioClockSourceItemKindInternal;
            } else if (item == kMboxItemSPDIF) {
                kind = 'spdf';
            } else {
                kind = 'anlg';
            }
            return write_u32(kind, inSize, outSize, out);
        }
        default:
            return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus Mbox_GetPropertyData(AudioServerPlugInDriverRef driver, AudioObjectID objectID, pid_t client,
                                     const AudioObjectPropertyAddress *address, UInt32 qualifierSize,
                                     const void *qualifier, UInt32 inSize, UInt32 *outSize, void *out);

static OSStatus Mbox_GetPropertyDataSize(AudioServerPlugInDriverRef driver, AudioObjectID objectID, pid_t client,
                                         const AudioObjectPropertyAddress *address, UInt32 qualifierSize,
                                         const void *qualifier, UInt32 *outSize) {
    (void)driver;
    (void)client;
    if (!Mbox_HasProperty(driver, objectID, client, address)) {
        static atomic_int missing = 0;
        if (atomic_fetch_add(&missing, 1) < 16) {
            UInt32 selector = address->mSelector;
            mbox_log("manca obj %u %c%c%c%c scope %u",
                     objectID, (int)((selector >> 24) & 0xff), (int)((selector >> 16) & 0xff),
                     (int)((selector >> 8) & 0xff), (int)(selector & 0xff), address->mScope);
        }
        return kAudioHardwareUnknownPropertyError;
    }
    return Mbox_GetPropertyData(driver, objectID, client, address, qualifierSize, qualifier, 0, outSize, NULL);
}

static OSStatus Mbox_GetPropertyData(AudioServerPlugInDriverRef driver, AudioObjectID objectID, pid_t client,
                                     const AudioObjectPropertyAddress *address, UInt32 qualifierSize,
                                     const void *qualifier, UInt32 inSize, UInt32 *outSize, void *out) {
    (void)driver;
    (void)client;
    OSStatus status = kAudioHardwareBadObjectError;
    if (objectID == kObjectID_Plugin) {
        status = plugin_get(address, qualifierSize, qualifier, inSize, outSize, out);
    } else if (objectID == kObjectID_Device) {
        status = device_get(address, qualifierSize, qualifier, inSize, outSize, out);
    } else if (objectID == kObjectID_StreamInput || objectID == kObjectID_StreamOutput) {
        status = stream_get(objectID, address, inSize, outSize, out);
    } else if (objectID == kObjectID_Clock || objectID == kObjectID_InputSource) {
        status = control_get(objectID, address, qualifierSize, qualifier, inSize, outSize, out);
    } else if (objectID == kObjectID_Box) {
        status = box_get(address, inSize, outSize, out);
    }
    if (status != kAudioHardwareNoError && status != kAudioHardwareUnknownPropertyError) {
        UInt32 selector = address->mSelector;
        mbox_log("property %c%c%c%c oggetto %u scope %u -> %d",
                 (int)((selector >> 24) & 0xff), (int)((selector >> 16) & 0xff),
                 (int)((selector >> 8) & 0xff), (int)(selector & 0xff),
                 objectID, address->mScope, (int)status);
    }
    return status;
}

static OSStatus request_change(UInt64 action) {
    if (gHost == NULL) {
        return kAudioHardwareIllegalOperationError;
    }
    return gHost->RequestDeviceConfigurationChange(gHost, kObjectID_Device, action, NULL);
}

static void apply_routing_live(void) {
    pthread_mutex_lock(&gLock);
    MboxEngineRef usb = gUSB;
    pthread_mutex_unlock(&gLock);
    if (usb != NULL) {
        char error[256];
        if (!MboxEngineSetRouting(usb, input_is_spdif(), clock_is_spdif(), error, sizeof error)) {
            mbox_log("routing non applicato: %s", error);
        }
    }
    save_settings();
    if (gHost != NULL) {
        AudioObjectPropertyAddress address = {
            kAudioSelectorControlPropertyCurrentItem,
            kAudioObjectPropertyScopeGlobal,
            kAudioObjectPropertyElementMain
        };
        gHost->PropertiesChanged(gHost, kObjectID_Clock, 1, &address);
        address.mScope = kAudioObjectPropertyScopeInput;
        gHost->PropertiesChanged(gHost, kObjectID_InputSource, 1, &address);
    }
}

static OSStatus Mbox_SetPropertyData(AudioServerPlugInDriverRef driver, AudioObjectID objectID, pid_t client,
                                     const AudioObjectPropertyAddress *address, UInt32 qualifierSize,
                                     const void *qualifier, UInt32 inSize, const void *inData) {
    (void)driver;
    (void)client;
    (void)qualifierSize;
    (void)qualifier;
    if (objectID == kObjectID_Device && address->mSelector == kAudioDevicePropertyNominalSampleRate) {
        if (inSize < sizeof(Float64) || inData == NULL) {
            return kAudioHardwareBadPropertySizeError;
        }
        Float64 rate = *(const Float64 *)inData;
        UInt32 rounded = (UInt32)llround(rate);
        if (!MboxRateIsValid(rounded)) {
            return kAudioDeviceUnsupportedFormatError;
        }
        if (rounded == gSampleRate) {
            return kAudioHardwareNoError;
        }
        gPendingRate = rounded;
        return request_change(kChangeSampleRate);
    }
    if (objectID == kObjectID_Device && address->mSelector == kAudioDevicePropertyBufferFrameSize) {
        if (inSize < sizeof(UInt32) || inData == NULL) {
            return kAudioHardwareBadPropertySizeError;
        }
        UInt32 frames = *(const UInt32 *)inData;
        if (frames < kMboxBufferMin || frames > kMboxBufferMax) {
            return kAudioHardwareIllegalOperationError;
        }
        if (frames == gBufferFrames) {
            return kAudioHardwareNoError;
        }
        gPendingBuffer = frames;
        return request_change(kChangeBuffer);
    }
    if ((objectID == kObjectID_Clock || objectID == kObjectID_InputSource) &&
        address->mSelector == kAudioSelectorControlPropertyCurrentItem) {
        if (inSize < sizeof(UInt32) || inData == NULL) {
            return kAudioHardwareBadPropertySizeError;
        }
        UInt32 item = *(const UInt32 *)inData;
        if (item != kMboxItemInternal && item != kMboxItemSPDIF && !(objectID == kObjectID_InputSource && item == kMboxItemAnalog)) {
            return kAudioHardwareIllegalOperationError;
        }
        if (objectID == kObjectID_InputSource && item != kMboxItemAnalog && item != kMboxItemSPDIF) {
            return kAudioHardwareIllegalOperationError;
        }
        if (objectID == kObjectID_Clock) {
            gClockItem = item == kMboxItemSPDIF ? kMboxItemSPDIF : kMboxItemInternal;
        } else {
            gInputItem = item == kMboxItemSPDIF ? kMboxItemSPDIF : kMboxItemAnalog;
        }
        apply_routing_live();
        return kAudioHardwareNoError;
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus start_hardware(void) {
    char error[256] = {0};
    MboxConfig config = {
        .sampleRate = gSampleRate,
        .inputSPDIF = input_is_spdif(),
        .clockSPDIF = clock_is_spdif()
    };
    MboxEngineRef usb = MboxEngineCreate();
    if (usb == NULL) {
        return kAudioHardwareUnspecifiedError;
    }
    if (!MboxEngineOpen(usb, &config, error, sizeof error) ||
        !MboxEngineStart(usb, gPlayback, gCapture, error, sizeof error)) {
        mbox_log("hardware non avviato: %s", error[0] ? error : "errore");
        MboxEngineClose(usb);
        MboxEngineDestroy(usb);
        return kAudioHardwareUnspecifiedError;
    }
    pthread_mutex_lock(&gLock);
    if (!gPresent) {
        pthread_mutex_unlock(&gLock);
        MboxEngineStop(usb);
        MboxEngineClose(usb);
        MboxEngineDestroy(usb);
        return kAudioHardwareUnspecifiedError;
    }
    gUSB = usb;
    pthread_mutex_unlock(&gLock);
    atomic_store(&gRunning, true);
    return kAudioHardwareNoError;
}

static void stop_hardware(void) {
    atomic_store(&gRunning, false);
    pthread_mutex_lock(&gLock);
    MboxEngineRef usb = gUSB;
    gUSB = NULL;
    pthread_mutex_unlock(&gLock);
    if (usb != NULL) {
        MboxEngineStop(usb);
        MboxEngineClose(usb);
        MboxEngineDestroy(usb);
    }
}

static OSStatus Mbox_StartIO(AudioServerPlugInDriverRef driver, AudioObjectID deviceID, UInt32 clientID) {
    (void)driver;
    (void)deviceID;
    (void)clientID;
    pthread_mutex_lock(&gLock);
    if (!gPresent) {
        pthread_mutex_unlock(&gLock);
        return kAudioHardwareUnspecifiedError;
    }
    gIOCount += 1;
    int needStart = gIOCount == 1;
    pthread_mutex_unlock(&gLock);
    if (!needStart) {
        return kAudioHardwareNoError;
    }
    mbox_ring_reset(gCapture);
    mbox_ring_prefill_silence(gPlayback, kMboxTargetFill);
    mbox_src_reset(&gCaptureSRC);
    gCaptureReady = false;
    gAnchorHost = mach_absolute_time();
    gAnchorSample = 0;
    gClockSeed += 1;
    update_ticks();
    OSStatus status = start_hardware();
    if (status != kAudioHardwareNoError) {
        pthread_mutex_lock(&gLock);
        if (gIOCount > 0) {
            gIOCount -= 1;
        }
        pthread_mutex_unlock(&gLock);
    }
    return status;
}

static OSStatus Mbox_StopIO(AudioServerPlugInDriverRef driver, AudioObjectID deviceID, UInt32 clientID) {
    (void)driver;
    (void)deviceID;
    (void)clientID;
    pthread_mutex_lock(&gLock);
    if (gIOCount > 0) {
        gIOCount -= 1;
    }
    int last = gIOCount == 0;
    pthread_mutex_unlock(&gLock);
    if (last) {
        stop_hardware();
    }
    return kAudioHardwareNoError;
}

static OSStatus Mbox_GetZeroTimeStamp(AudioServerPlugInDriverRef driver, AudioObjectID deviceID, UInt32 clientID,
                                      Float64 *sampleTime, UInt64 *hostTime, UInt64 *seed) {
    (void)driver;
    (void)deviceID;
    (void)clientID;
    UInt64 now = mach_absolute_time();
    UInt64 periodTicks = (UInt64)llround((double)kMboxZeroTimestampPeriod * gTicksPerFrame);
    if (periodTicks == 0 || gAnchorHost == 0 || now < gAnchorHost) {
        *sampleTime = gAnchorSample;
        *hostTime = gAnchorHost != 0 ? gAnchorHost : now;
        *seed = gClockSeed;
        return kAudioHardwareNoError;
    }
    UInt64 periods = (now - gAnchorHost) / periodTicks;
    *sampleTime = gAnchorSample + (Float64)(periods * kMboxZeroTimestampPeriod);
    *hostTime = gAnchorHost + periods * periodTicks;
    *seed = gClockSeed;
    return kAudioHardwareNoError;
}

static OSStatus Mbox_WillDoIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID deviceID, UInt32 clientID,
                                       UInt32 operationID, Boolean *willDo, Boolean *willDoInPlace) {
    (void)driver;
    (void)deviceID;
    (void)clientID;
    *willDo = false;
    *willDoInPlace = true;
    if (operationID == kAudioServerPlugInIOOperationReadInput || operationID == kAudioServerPlugInIOOperationWriteMix) {
        *willDo = true;
    }
    return kAudioHardwareNoError;
}

static OSStatus Mbox_BeginIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID deviceID, UInt32 clientID,
                                      UInt32 operationID, UInt32 frameCount, const AudioServerPlugInIOCycleInfo *cycle) {
    (void)driver;
    (void)deviceID;
    (void)clientID;
    (void)operationID;
    (void)frameCount;
    (void)cycle;
    return kAudioHardwareNoError;
}

static OSStatus Mbox_DoIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID deviceID, AudioObjectID streamID,
                                   UInt32 clientID, UInt32 operationID, UInt32 frameCount,
                                   const AudioServerPlugInIOCycleInfo *cycle, void *mainBuffer, void *secondaryBuffer) {
    (void)driver;
    (void)deviceID;
    (void)clientID;
    (void)cycle;
    (void)secondaryBuffer;
    if (mainBuffer == NULL || frameCount == 0) {
        return kAudioHardwareNoError;
    }
    int running = atomic_load(&gRunning);
    if (streamID == kObjectID_StreamOutput && operationID == kAudioServerPlugInIOOperationWriteMix) {
        if (running) {
            mbox_ring_write(gPlayback, (const float *)mainBuffer, frameCount);
        }
        return kAudioHardwareNoError;
    }
    if (streamID == kObjectID_StreamInput && operationID == kAudioServerPlugInIOOperationReadInput) {
        float *destination = (float *)mainBuffer;
        if (!running) {
            memset(destination, 0, (size_t)frameCount * kMboxChannels * sizeof(float));
            return kAudioHardwareNoError;
        }
        if (!gCaptureReady) {
            if (mbox_ring_fill(gCapture) >= kMboxTargetFill) {
                gCaptureReady = true;
            } else {
                memset(destination, 0, (size_t)frameCount * kMboxChannels * sizeof(float));
                return kAudioHardwareNoError;
            }
        }
        mbox_src_update_step(&gCaptureSRC, gCapture, kMboxTargetFill);
        mbox_src_produce(&gCaptureSRC, gCapture, destination, frameCount);
    }
    return kAudioHardwareNoError;
}

static OSStatus Mbox_EndIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID deviceID, UInt32 clientID,
                                    UInt32 operationID, UInt32 frameCount, const AudioServerPlugInIOCycleInfo *cycle) {
    (void)driver;
    (void)deviceID;
    (void)clientID;
    (void)operationID;
    (void)frameCount;
    (void)cycle;
    return kAudioHardwareNoError;
}

static AudioServerPlugInDriverInterface gVTable = {
    NULL,
    Mbox_QueryInterface,
    Mbox_AddRef,
    Mbox_Release,
    Mbox_Initialize,
    Mbox_CreateDevice,
    Mbox_DestroyDevice,
    Mbox_AddDeviceClient,
    Mbox_RemoveDeviceClient,
    Mbox_PerformDeviceConfigurationChange,
    Mbox_AbortDeviceConfigurationChange,
    Mbox_HasProperty,
    Mbox_IsPropertySettable,
    Mbox_GetPropertyDataSize,
    Mbox_GetPropertyData,
    Mbox_SetPropertyData,
    Mbox_StartIO,
    Mbox_StopIO,
    Mbox_GetZeroTimeStamp,
    Mbox_WillDoIOOperation,
    Mbox_BeginIOOperation,
    Mbox_DoIOOperation,
    Mbox_EndIOOperation
};

void *Mbox1Factory(CFAllocatorRef allocator, CFUUIDRef typeUUID) {
    (void)allocator;
    if (typeUUID == NULL || !CFEqual(typeUUID, kAudioServerPlugInTypeUUID)) {
        return NULL;
    }
    gPlugIn.vtable = &gVTable;
    if (gRefCount == 0) {
        gRefCount = 1;
    }
    return &gPlugIn.vtable;
}
