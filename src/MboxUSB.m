#import "MboxUSB.h"

#import "MboxFormat.h"
#import "MboxLog.h"
#import "MboxProtocol.h"

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/IOMessage.h>
#import <IOUSBHost/IOUSBHost.h>
#import <errno.h>
#import <mach/mach_time.h>
#import <pthread.h>
#import <string.h>
#import <unistd.h>

static char kMboxQueueKey;
static MboxPresenceCallback gPresenceFn;
static void *gPresenceCtx;

static void copy_error(NSError *error, const char *fallback, char *buffer, size_t length) {
    if (buffer == NULL || length == 0) {
        return;
    }
    const char *text = error.localizedDescription.UTF8String;
    if (text == NULL) {
        text = fallback != NULL ? fallback : "errore USB";
    }
    snprintf(buffer, length, "%s", text);
}

static io_service_t copy_device(uint16_t product) {
    CFMutableDictionaryRef match = [IOUSBHostDevice createMatchingDictionaryWithVendorID:@(kMboxVendorID)
                                                                                productID:@(product)
                                                                                bcdDevice:nil
                                                                              deviceClass:nil
                                                                           deviceSubclass:nil
                                                                           deviceProtocol:nil
                                                                                    speed:nil
                                                                           productIDArray:nil];
    if (match == NULL) {
        return IO_OBJECT_NULL;
    }
    return IOServiceGetMatchingService(kIOMainPortDefault, match);
}

/* On Sonoma, IOServiceGetMatchingService does not honor property matches against
   IOUSBHostInterface, even with the vendor, product and interface number that
   ioreg shows on the nub. Matching the parent device and walking its children works. */
static io_service_t copy_audio_interface(void) {
    io_service_t device = copy_device(kMboxProductID);
    if (device == IO_OBJECT_NULL) {
        return IO_OBJECT_NULL;
    }
    io_iterator_t children = IO_OBJECT_NULL;
    kern_return_t result = IORegistryEntryGetChildIterator(device, kIOServicePlane, &children);
    IOObjectRelease(device);
    if (result != KERN_SUCCESS || children == IO_OBJECT_NULL) {
        return IO_OBJECT_NULL;
    }
    io_service_t child = IO_OBJECT_NULL;
    io_service_t found = IO_OBJECT_NULL;
    while ((child = IOIteratorNext(children)) != IO_OBJECT_NULL) {
        int interfaceNumber = -1;
        CFTypeRef property = IORegistryEntryCreateCFProperty(child, CFSTR("bInterfaceNumber"), kCFAllocatorDefault, 0);
        if (property != NULL) {
            CFNumberGetValue(property, kCFNumberIntType, &interfaceNumber);
            CFRelease(property);
        }
        if (found == IO_OBJECT_NULL && interfaceNumber == (int)kMboxInterfaceNumber &&
            IOObjectConformsTo(child, "IOUSBHostInterface")) {
            found = child;
        } else {
            IOObjectRelease(child);
        }
    }
    IOObjectRelease(children);
    return found;
}

int MboxEngineScan(uint16_t *productOut) {
    const uint16_t candidates[] = {kMboxProductID, kMbox2ProductID, kMbox3ProductID};
    for (size_t i = 0; i < sizeof candidates / sizeof candidates[0]; i++) {
        io_service_t service = copy_device(candidates[i]);
        if (service != IO_OBJECT_NULL) {
            IOObjectRelease(service);
            if (productOut != NULL) {
                *productOut = candidates[i];
            }
            return candidates[i] == kMboxProductID ? 1 : -1;
        }
    }
    return 0;
}

bool MboxEngineIsPresent(void) {
    uint16_t product = 0;
    return MboxEngineScan(&product) == 1;
}

static void presence_drain(void *context, io_iterator_t iterator) {
    (void)context;
    io_service_t service;
    while ((service = IOIteratorNext(iterator)) != IO_OBJECT_NULL) {
        IOObjectRelease(service);
    }
    MboxPresenceCallback callback = gPresenceFn;
    if (callback != NULL) {
        callback(MboxEngineIsPresent(), gPresenceCtx);
    }
}

static void *presence_thread(void *context) {
    (void)context;
    IONotificationPortRef port = IONotificationPortCreate(kIOMainPortDefault);
    if (port == NULL) {
        return NULL;
    }
    CFRunLoopSourceRef source = IONotificationPortGetRunLoopSource(port);
    CFRunLoopAddSource(CFRunLoopGetCurrent(), source, kCFRunLoopDefaultMode);

    io_iterator_t appeared = IO_OBJECT_NULL;
    io_iterator_t disappeared = IO_OBJECT_NULL;
    CFMutableDictionaryRef matchAppear = [IOUSBHostDevice createMatchingDictionaryWithVendorID:@(kMboxVendorID)
                                                                                      productID:@(kMboxProductID)
                                                                                      bcdDevice:nil
                                                                                    deviceClass:nil
                                                                                 deviceSubclass:nil
                                                                                 deviceProtocol:nil
                                                                                          speed:nil
                                                                                 productIDArray:nil];
    CFMutableDictionaryRef matchGone = [IOUSBHostDevice createMatchingDictionaryWithVendorID:@(kMboxVendorID)
                                                                                    productID:@(kMboxProductID)
                                                                                    bcdDevice:nil
                                                                                  deviceClass:nil
                                                                               deviceSubclass:nil
                                                                               deviceProtocol:nil
                                                                                        speed:nil
                                                                               productIDArray:nil];
    if (matchAppear != NULL) {
        IOServiceAddMatchingNotification(port, kIOFirstMatchNotification, matchAppear, presence_drain, NULL, &appeared);
        presence_drain(NULL, appeared);
    }
    if (matchGone != NULL) {
        IOServiceAddMatchingNotification(port, kIOTerminatedNotification, matchGone, presence_drain, NULL, &disappeared);
        presence_drain(NULL, disappeared);
    }
    CFRunLoopRun();
    return NULL;
}

void MboxEngineWatchPresence(MboxPresenceCallback callback, void *context) {
    gPresenceFn = callback;
    gPresenceCtx = context;
    static int started = 0;
    if (started) {
        return;
    }
    started = 1;
    pthread_t thread;
    pthread_create(&thread, NULL, presence_thread, NULL);
    pthread_detach(thread);
}

@interface MboxTransfer : NSObject
@property(nonatomic, strong) NSMutableData *data;
@property(nonatomic, assign) IOUSBHostIsochronousTransaction *txns;
@property(nonatomic, assign) uint64_t firstFrame;
@property(nonatomic, assign) BOOL input;
@end

@implementation MboxTransfer

- (instancetype)init {
    self = [super init];
    if (self != nil) {
        _txns = calloc(kMboxPacketsPerURB, sizeof(IOUSBHostIsochronousTransaction));
    }
    return self;
}

- (void)dealloc {
    free(_txns);
}

@end

@interface MboxUSBDriver : NSObject
@end

@implementation MboxUSBDriver {
    dispatch_queue_t _queue;
    IOUSBHostInterface *_interface;
    IOUSBHostPipe *_inPipe;
    IOUSBHostPipe *_outPipe;
    NSMutableArray<MboxTransfer *> *_inputs;
    NSMutableArray<MboxTransfer *> *_outputs;
    MboxRing *_playback;
    MboxRing *_capture;
    MboxSRC _playbackSRC;
    MboxConfig _config;
    MboxInfo _info;
    dispatch_semaphore_t _stopSem;
    uint64_t _nextInFrame;
    uint64_t _nextOutFrame;
    uint64_t _lastErrorLog;
    int _inFlight;
    BOOL _streaming;
    BOOL _open;
}

- (instancetype)init {
    self = [super init];
    if (self != nil) {
        dispatch_queue_attr_t attributes = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        _queue = dispatch_queue_create("mbox1.usb", attributes);
        dispatch_queue_set_specific(_queue, &kMboxQueueKey, &kMboxQueueKey, NULL);
        _inputs = [NSMutableArray array];
        _outputs = [NSMutableArray array];
        _config.sampleRate = kMboxRate48000;
        mbox_src_reset(&_playbackSRC);
    }
    return self;
}

- (void)sync:(void (^)(void))block {
    if (dispatch_get_specific(&kMboxQueueKey) != NULL) {
        block();
    } else {
        dispatch_sync(_queue, block);
    }
}

- (BOOL)controlWithRecipient:(tIOUSBDeviceRequestRecipientValue)recipient
                       index:(uint16_t)index
                     request:(uint8_t)request
                       value:(uint16_t)value
                        data:(NSMutableData *)data
                     inbound:(BOOL)inbound
                       error:(NSError **)error {
    IOUSBDeviceRequest setup = {
        .bmRequestType = IOUSBHostDeviceRequestType(inbound ? kIOUSBDeviceRequestDirectionValueIn
                                                             : kIOUSBDeviceRequestDirectionValueOut,
                                                     kIOUSBDeviceRequestTypeValueClass,
                                                     recipient),
        .bRequest = request,
        .wValue = value,
        .wIndex = index,
        .wLength = (uint16_t)data.length,
    };
    NSUInteger transferred = 0;
    return [_interface sendDeviceRequest:setup
                                     data:data
                         bytesTransferred:&transferred
                        completionTimeout:1.0
                                    error:error];
}

- (BOOL)writeRate:(uint32_t)rate endpoint:(uint8_t)endpoint error:(NSError **)error {
    NSMutableData *data = [NSMutableData dataWithLength:3];
    uint8_t *bytes = data.mutableBytes;
    bytes[0] = (uint8_t)(rate & 0xff);
    bytes[1] = (uint8_t)((rate >> 8) & 0xff);
    bytes[2] = (uint8_t)((rate >> 16) & 0xff);
    return [self controlWithRecipient:kIOUSBDeviceRequestRecipientValueEndpoint
                                 index:endpoint
                               request:kMboxRequestSet
                                 value:kMboxClockValue
                                  data:data
                               inbound:NO
                                 error:error];
}

- (BOOL)readClock:(uint32_t *)rate isSPDIF:(BOOL *)isSPDIF error:(NSError **)error {
    NSMutableData *data = [NSMutableData dataWithLength:3];
    if (![self controlWithRecipient:kIOUSBDeviceRequestRecipientValueEndpoint
                               index:kMboxEndpointIn
                             request:kMboxRequestGet
                               value:kMboxClockValue
                                data:data
                             inbound:YES
                               error:error]) {
        return NO;
    }
    const uint8_t *bytes = data.bytes;
    uint32_t value = (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) | ((uint32_t)bytes[2] << 16);
    if (rate != NULL) {
        *rate = value;
    }
    if (isSPDIF != NULL) {
        *isSPDIF = value == 0;
    }
    return YES;
}

- (BOOL)writeInputSPDIF:(BOOL)spdif error:(NSError **)error {
    NSMutableData *data = [NSMutableData dataWithLength:1];
    uint8_t *bytes = data.mutableBytes;
    bytes[0] = spdif ? kMboxSelectorSPDIF : kMboxSelectorAnalog;
    return [self controlWithRecipient:kIOUSBDeviceRequestRecipientValueInterface
                                 index:kMboxSelectorIndex
                               request:kMboxRequestSet
                                 value:kMboxSelectorValue
                                  data:data
                               inbound:NO
                                 error:error];
}

- (BOOL)readInputSPDIF:(BOOL *)spdif error:(NSError **)error {
    NSMutableData *data = [NSMutableData dataWithLength:1];
    if (![self controlWithRecipient:kIOUSBDeviceRequestRecipientValueInterface
                               index:kMboxSelectorIndex
                             request:kMboxRequestGet
                               value:kMboxSelectorValue
                                data:data
                             inbound:YES
                               error:error]) {
        return NO;
    }
    const uint8_t *bytes = data.bytes;
    if (spdif != NULL) {
        *spdif = bytes[0] == kMboxSelectorSPDIF;
    }
    return YES;
}

- (BOOL)applyRouting:(NSError **)error {
    NSError *inputError = nil;
    if (![self writeInputSPDIF:_config.inputSPDIF error:&inputError]) {
        mbox_log("selezione ingresso non applicata: %s", inputError.localizedDescription.UTF8String ?: "errore");
    }
    uint32_t clockWord = _config.clockSPDIF ? 0u : _config.sampleRate;
    NSError *clockError = nil;
    if (![self writeRate:clockWord endpoint:kMboxEndpointIn error:&clockError]) {
        mbox_log("clock non programmato: %s", clockError.localizedDescription.UTF8String ?: "errore");
    }
    if (!_config.clockSPDIF) {
        NSError *playbackError = nil;
        if (![self writeRate:_config.sampleRate endpoint:kMboxEndpointOut error:&playbackError]) {
            mbox_log("sample rate di uscita non programmato: %s", playbackError.localizedDescription.UTF8String ?: "errore");
        }
    }
    BOOL clockSPDIF = _config.clockSPDIF;
    uint32_t clockRate = _config.sampleRate;
    [self readClock:&clockRate isSPDIF:&clockSPDIF error:nil];
    BOOL inputSPDIF = _config.inputSPDIF;
    [self readInputSPDIF:&inputSPDIF error:nil];
    _info.clockRate = clockRate;
    _info.clockSPDIF = clockSPDIF;
    _info.inputSPDIF = inputSPDIF;
    mbox_log("routing: ingresso %s, clock %s, rate letto %u",
             inputSPDIF ? "S/PDIF" : "analogico",
             clockSPDIF ? "S/PDIF" : "interno",
             clockRate);
    if (error != NULL && inputError != nil && clockError != nil) {
        *error = clockError;
        return NO;
    }
    return YES;
}

- (BOOL)configureDevice:(NSError **)error {
    io_service_t service = copy_device(kMboxProductID);
    if (service == IO_OBJECT_NULL) {
        return NO;
    }
    IOUSBHostDevice *device = [[IOUSBHostDevice alloc] initWithIOService:service
                                                                  options:IOUSBHostObjectInitOptionsNone
                                                                    queue:_queue
                                                                    error:error
                                                          interestHandler:nil];
    IOObjectRelease(service);
    if (device == nil) {
        return NO;
    }
    BOOL configured = [device configureWithValue:1 matchInterfaces:YES error:error];
    [device destroy];
    return configured;
}

- (void)readDescriptor {
    memset(&_info, 0, sizeof _info);
    const IOUSBDeviceDescriptor *descriptor = _interface.deviceDescriptor;
    if (descriptor == NULL) {
        return;
    }
    uint16_t bcd = 0;
    memcpy(&bcd, (const uint8_t *)descriptor + 12, sizeof bcd);
    _info.bcdDevice = bcd;
    _info.firmwareOK = bcd >= kMboxFirmwareQuiet;
    snprintf(_info.firmware, sizeof _info.firmware, "%x.%02x", (bcd >> 8) & 0xff, bcd & 0xff);
    if (descriptor->iProduct != 0) {
        const NSString *product = [_interface stringWithIndex:descriptor->iProduct error:nil];
        if (product != nil) {
            snprintf(_info.product, sizeof _info.product, "%s", product.UTF8String);
        }
    }
    if (_info.product[0] == '\0') {
        snprintf(_info.product, sizeof _info.product, "Mbox");
    }
}

- (BOOL)prepareTransfers:(NSError **)error {
    [_inputs removeAllObjects];
    [_outputs removeAllObjects];
    NSUInteger bytes = kMboxPacketsPerURB * kMboxMaxPacket;
    for (NSUInteger i = 0; i < kMboxURBCount; i++) {
        for (int direction = 0; direction < 2; direction++) {
            MboxTransfer *transfer = [[MboxTransfer alloc] init];
            if (transfer.txns == NULL) {
                return NO;
            }
            NSError *dataError = nil;
            NSMutableData *data = [_interface ioDataWithCapacity:bytes error:&dataError];
            if (data == nil) {
                data = [NSMutableData dataWithLength:bytes];
            }
            transfer.data = data;
            transfer.input = direction == 0;
            if (transfer.input) {
                [_inputs addObject:transfer];
            } else {
                [_outputs addObject:transfer];
            }
            (void)error;
        }
    }
    return _inputs.count == kMboxURBCount && _outputs.count == kMboxURBCount;
}

- (BOOL)openLocked:(NSError **)error {
    if (_open) {
        return YES;
    }
    io_service_t service = copy_audio_interface();
    if (service == IO_OBJECT_NULL) {
        [self configureDevice:error];
        for (int attempt = 0; attempt < 20 && service == IO_OBJECT_NULL; attempt++) {
            usleep(50 * 1000);
            service = copy_audio_interface();
        }
    }
    if (service == IO_OBJECT_NULL) {
        if (error != NULL && *error == nil) {
            *error = [NSError errorWithDomain:NSPOSIXErrorDomain
                                          code:ENODEV
                                      userInfo:@{NSLocalizedDescriptionKey: @"Mbox 1 non trovata o interfaccia audio occupata"}];
        }
        return NO;
    }

    __weak MboxUSBDriver *weakSelf = self;
    IOUSBHostInterface *interface = [[IOUSBHostInterface alloc] initWithIOService:service
                                                                          options:IOUSBHostObjectInitOptionsNone
                                                                            queue:_queue
                                                                            error:error
                                                                  interestHandler:^(IOUSBHostObject *object, uint32_t message, void *argument) {
        (void)object;
        (void)argument;
        if (message != kIOMessageServiceIsTerminated) {
            return;
        }
        MboxUSBDriver *strong = weakSelf;
        if (strong != nil) {
            strong->_streaming = NO;
        }
        MboxPresenceCallback callback = gPresenceFn;
        void *context = gPresenceCtx;
        if (callback != NULL) {
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                callback(false, context);
            });
        }
    }];
    IOObjectRelease(service);
    if (interface == nil) {
        return NO;
    }
    _interface = interface;
    if (![interface selectAlternateSetting:kMboxAltSettingStreaming error:error]) {
        [_interface destroy];
        _interface = nil;
        return NO;
    }
    _outPipe = [interface copyPipeWithAddress:kMboxEndpointOut error:error];
    _inPipe = [interface copyPipeWithAddress:kMboxEndpointIn error:error];
    if (_outPipe == nil || _inPipe == nil) {
        [_interface destroy];
        _interface = nil;
        _outPipe = nil;
        _inPipe = nil;
        return NO;
    }
    if (![self prepareTransfers:error]) {
        [_interface destroy];
        _interface = nil;
        return NO;
    }
    [self readDescriptor];
    _open = YES;
    if (_info.bcdDevice != 0 && !_info.firmwareOK) {
        mbox_log("firmware %s: le versioni prima della 0.22 possono produrre rumore bianco. Serve l'aggiornamento Avid originale.",
                 _info.firmware);
    }
    mbox_log("aperta %s, firmware %s", _info.product, _info.firmware[0] ? _info.firmware : "?");
    [self applyRouting:nil];
    return YES;
}

- (void)fillOutput:(MboxTransfer *)transfer {
    uint8_t *base = transfer.data.mutableBytes;
    mbox_src_update_step(&_playbackSRC, _playback, kMboxTargetFill);
    for (uint32_t i = 0; i < kMboxPacketsPerURB; i++) {
        uint32_t frames = MboxFramesInPacket(transfer.firstFrame + i, _config.sampleRate);
        float samples[kMboxMaxFramesPerPacket * kMboxChannels];
        mbox_src_produce(&_playbackSRC, _playback, samples, frames);
        uint8_t *packet = base + (size_t)i * kMboxMaxPacket;
        for (uint32_t frame = 0; frame < frames; frame++) {
            MboxPackS24_3BE(packet + frame * kMboxBytesPerFrame, samples[frame * 2u]);
            MboxPackS24_3BE(packet + frame * kMboxBytesPerFrame + 3u, samples[frame * 2u + 1u]);
        }
        transfer.txns[i].status = kIOReturnInvalid;
        transfer.txns[i].requestCount = frames * kMboxBytesPerFrame;
        transfer.txns[i].offset = i * kMboxMaxPacket;
        transfer.txns[i].completeCount = 0;
        transfer.txns[i].timeStamp = 0;
        transfer.txns[i].options = IOUSBHostIsochronousTransactionOptionsNone;
    }
}

- (void)prepareInput:(MboxTransfer *)transfer {
    for (uint32_t i = 0; i < kMboxPacketsPerURB; i++) {
        transfer.txns[i].status = kIOReturnInvalid;
        transfer.txns[i].requestCount = kMboxMaxPacket;
        transfer.txns[i].offset = i * kMboxMaxPacket;
        transfer.txns[i].completeCount = 0;
        transfer.txns[i].timeStamp = 0;
        transfer.txns[i].options = IOUSBHostIsochronousTransactionOptionsNone;
    }
}

- (void)consumeInput:(MboxTransfer *)transfer {
    const uint8_t *base = transfer.data.bytes;
    for (uint32_t i = 0; i < kMboxPacketsPerURB; i++) {
        IOReturn status = transfer.txns[i].status;
        if (status != kIOReturnSuccess && status != kIOReturnUnderrun) {
            continue;
        }
        uint32_t bytes = transfer.txns[i].completeCount;
        if (bytes > kMboxMaxPacket) {
            bytes = kMboxMaxPacket;
        }
        uint32_t frames = bytes / kMboxBytesPerFrame;
        if (frames == 0) {
            continue;
        }
        float samples[kMboxMaxFramesPerPacket * kMboxChannels];
        const uint8_t *packet = base + transfer.txns[i].offset;
        for (uint32_t frame = 0; frame < frames; frame++) {
            samples[frame * 2u] = MboxUnpackS24_3BE(packet + frame * kMboxBytesPerFrame);
            samples[frame * 2u + 1u] = MboxUnpackS24_3BE(packet + frame * kMboxBytesPerFrame + 3u);
        }
        mbox_ring_write(_capture, samples, frames);
    }
}

- (void)noteStatus:(IOReturn)status input:(BOOL)input {
    if (status == kIOReturnSuccess || status == kIOReturnUnderrun || status == kIOReturnAborted) {
        return;
    }
    uint64_t now = mach_absolute_time();
    if (now - _lastErrorLog < 1000000000ull) {
        return;
    }
    _lastErrorLog = now;
    mbox_log("transfer %s terminato con 0x%08x", input ? "IN" : "OUT", status);
}

- (void)signalStopIfDrained {
    if (!_streaming && _inFlight == 0 && _stopSem != NULL) {
        dispatch_semaphore_signal(_stopSem);
        _stopSem = nil;
    }
}

- (BOOL)enqueue:(MboxTransfer *)transfer error:(NSError **)error {
    IOUSBHostPipe *pipe = transfer.input ? _inPipe : _outPipe;
    if (pipe == nil) {
        return NO;
    }
    uint64_t now = [_interface frameNumberWithTime:NULL];
    uint64_t *cursor = transfer.input ? &_nextInFrame : &_nextOutFrame;
    if (*cursor < now + 2ull) {
        *cursor = now + kMboxScheduleLeadFrames;
    }
    transfer.firstFrame = *cursor;
    *cursor += kMboxPacketsPerURB;
    if (transfer.input) {
        [self prepareInput:transfer];
    } else {
        [self fillOutput:transfer];
    }

    __weak MboxUSBDriver *weakSelf = self;
    BOOL queued = [pipe enqueueIORequestWithData:transfer.data
                                  transactionList:transfer.txns
                             transactionListCount:kMboxPacketsPerURB
                                 firstFrameNumber:transfer.firstFrame
                                          options:IOUSBHostIsochronousTransferOptionsNone
                                            error:error
                                completionHandler:^(IOReturn status, IOUSBHostIsochronousTransaction *transactions) {
        (void)transactions;
        MboxUSBDriver *strong = weakSelf;
        if (strong == nil) {
            return;
        }
        [strong complete:transfer status:status];
    }];
    if (queued) {
        _inFlight += 1;
    }
    return queued;
}

- (void)complete:(MboxTransfer *)transfer status:(IOReturn)status {
    @autoreleasepool {
        if (_inFlight > 0) {
            _inFlight -= 1;
        }
        [self noteStatus:status input:transfer.input];
        if (!_streaming || status == kIOReturnAborted) {
            [self signalStopIfDrained];
            return;
        }
        if (transfer.input && (status == kIOReturnSuccess || status == kIOReturnUnderrun)) {
            [self consumeInput:transfer];
        }
        NSError *error = nil;
        if (![self enqueue:transfer error:&error]) {
            mbox_log("reinvio USB fallito: %s", error.localizedDescription.UTF8String ?: "errore");
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_MSEC), _queue, ^{
                if (!self->_streaming) {
                    [self signalStopIfDrained];
                    return;
                }
                NSError *retry = nil;
                if (![self enqueue:transfer error:&retry]) {
                    mbox_log("reinvio USB ancora fallito: %s", retry.localizedDescription.UTF8String ?: "errore");
                }
            });
        }
    }
}

- (BOOL)openWithConfig:(const MboxConfig *)config error:(NSError **)error {
    __block BOOL opened = NO;
    __block NSError *localError = nil;
    [self sync:^{
        _config = *config;
        if (!MboxRateIsValid(_config.sampleRate)) {
            _config.sampleRate = kMboxRate48000;
        }
        opened = [self openLocked:&localError];
    }];
    if (error != NULL) {
        *error = localError;
    }
    return opened;
}

- (void)close {
    [self stop];
    [self sync:^{
        _streaming = NO;
        if (_interface != nil) {
            [_interface selectAlternateSetting:kMboxAltSettingIdle error:nil];
            [_interface destroy];
        }
        _interface = nil;
        _inPipe = nil;
        _outPipe = nil;
        [_inputs removeAllObjects];
        [_outputs removeAllObjects];
        _open = NO;
        _playback = NULL;
        _capture = NULL;
    }];
}

- (BOOL)isOpen {
    __block BOOL open = NO;
    [self sync:^{
        open = _open;
    }];
    return open;
}

- (BOOL)copyInfo:(MboxInfo *)info {
    if (info == NULL) {
        return NO;
    }
    __block BOOL ok = NO;
    [self sync:^{
        if (_open) {
            *info = _info;
            ok = YES;
        }
    }];
    return ok;
}

- (BOOL)setSampleRate:(uint32_t)sampleRate error:(NSError **)error {
    if (!MboxRateIsValid(sampleRate)) {
        if (error != NULL) {
            *error = [NSError errorWithDomain:NSPOSIXErrorDomain
                                          code:EINVAL
                                      userInfo:@{NSLocalizedDescriptionKey: @"sample rate non supportato"}];
        }
        return NO;
    }
    __block BOOL ok = YES;
    __block NSError *localError = nil;
    [self sync:^{
        _config.sampleRate = sampleRate;
        if (_open) {
            ok = [self applyRouting:&localError];
        }
    }];
    if (error != NULL) {
        *error = localError;
    }
    return ok;
}

- (BOOL)setRoutingInput:(BOOL)inputSPDIF clock:(BOOL)clockSPDIF error:(NSError **)error {
    __block BOOL ok = YES;
    __block NSError *localError = nil;
    [self sync:^{
        _config.inputSPDIF = inputSPDIF;
        _config.clockSPDIF = clockSPDIF;
        if (_open) {
            ok = [self applyRouting:&localError];
        }
    }];
    if (error != NULL) {
        *error = localError;
    }
    return ok;
}

- (BOOL)startPlayback:(MboxRing *)playback capture:(MboxRing *)capture error:(NSError **)error {
    __block BOOL started = NO;
    __block NSError *localError = nil;
    [self sync:^{
        if (!_open || playback == NULL || capture == NULL) {
            localError = [NSError errorWithDomain:NSPOSIXErrorDomain
                                              code:ENODEV
                                          userInfo:@{NSLocalizedDescriptionKey: @"la Mbox non è aperta"}];
            return;
        }
        _playback = playback;
        _capture = capture;
        mbox_src_reset(&_playbackSRC);
        _nextInFrame = 0;
        _nextOutFrame = 0;
        _streaming = YES;
        started = YES;
        for (MboxTransfer *transfer in _outputs) {
            if (![self enqueue:transfer error:&localError]) {
                started = NO;
                break;
            }
        }
        if (started) {
            for (MboxTransfer *transfer in _inputs) {
                if (![self enqueue:transfer error:&localError]) {
                    started = NO;
                    break;
                }
            }
        }
        if (!started) {
            _streaming = NO;
            [_inPipe abortWithOption:IOUSBHostAbortOptionAsynchronous error:nil];
            [_outPipe abortWithOption:IOUSBHostAbortOptionAsynchronous error:nil];
            return;
        }
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_MSEC), _queue, ^{
            if (self->_streaming) {
                [self applyRouting:nil];
            }
        });
        mbox_log("stream avviato a %u Hz", _config.sampleRate);
    }];
    if (error != NULL) {
        *error = localError;
    }
    return started;
}

- (void)stop {
    if (_queue == nil) {
        return;
    }
    dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
    dispatch_async(_queue, ^{
        _streaming = NO;
        if (_inFlight == 0) {
            dispatch_semaphore_signal(semaphore);
            return;
        }
        _stopSem = semaphore;
        [_inPipe abortWithOption:IOUSBHostAbortOptionAsynchronous error:nil];
        [_outPipe abortWithOption:IOUSBHostAbortOptionAsynchronous error:nil];
    });
    if (dispatch_semaphore_wait(semaphore, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) != 0) {
        mbox_log("timeout in chiusura dello stream USB");
    }
}

@end

static MboxUSBDriver *driver_from(MboxEngineRef engine) {
    return (__bridge MboxUSBDriver *)(void *)engine;
}

MboxEngineRef MboxEngineCreate(void) {
    return (MboxEngineRef)(__bridge_retained void *)[[MboxUSBDriver alloc] init];
}

void MboxEngineDestroy(MboxEngineRef engine) {
    if (engine == NULL) {
        return;
    }
    MboxUSBDriver *driver = (__bridge_transfer MboxUSBDriver *)(void *)engine;
    [driver close];
}

bool MboxEngineOpen(MboxEngineRef engine, const MboxConfig *config, char *error, size_t errorLen) {
    if (error != NULL && errorLen > 0) {
        error[0] = '\0';
    }
    if (engine == NULL || config == NULL) {
        copy_error(nil, "argomento mancante", error, errorLen);
        return false;
    }
    NSError *nsError = nil;
    BOOL opened = [driver_from(engine) openWithConfig:config error:&nsError];
    if (!opened) {
        copy_error(nsError, "apertura Mbox fallita", error, errorLen);
        mbox_log("apertura fallita: %s", error != NULL && error[0] ? error : "errore");
    }
    return opened;
}

void MboxEngineClose(MboxEngineRef engine) {
    if (engine != NULL) {
        [driver_from(engine) close];
    }
}

bool MboxEngineIsOpen(MboxEngineRef engine) {
    return engine != NULL && [driver_from(engine) isOpen];
}

bool MboxEngineCopyInfo(MboxEngineRef engine, MboxInfo *info) {
    return engine != NULL && [driver_from(engine) copyInfo:info];
}

bool MboxEngineSetSampleRate(MboxEngineRef engine, uint32_t sampleRate, char *error, size_t errorLen) {
    if (error != NULL && errorLen > 0) {
        error[0] = '\0';
    }
    NSError *nsError = nil;
    BOOL ok = engine != NULL && [driver_from(engine) setSampleRate:sampleRate error:&nsError];
    if (!ok) {
        copy_error(nsError, "sample rate non applicato", error, errorLen);
    }
    return ok;
}

bool MboxEngineSetRouting(MboxEngineRef engine, bool inputSPDIF, bool clockSPDIF, char *error, size_t errorLen) {
    if (error != NULL && errorLen > 0) {
        error[0] = '\0';
    }
    NSError *nsError = nil;
    BOOL ok = engine != NULL && [driver_from(engine) setRoutingInput:inputSPDIF clock:clockSPDIF error:&nsError];
    if (!ok) {
        copy_error(nsError, "routing non applicato", error, errorLen);
    }
    return ok;
}

bool MboxEngineStart(MboxEngineRef engine, MboxRing *playback, MboxRing *capture, char *error, size_t errorLen) {
    if (error != NULL && errorLen > 0) {
        error[0] = '\0';
    }
    NSError *nsError = nil;
    BOOL started = engine != NULL && [driver_from(engine) startPlayback:playback capture:capture error:&nsError];
    if (!started) {
        copy_error(nsError, "avvio stream fallito", error, errorLen);
        mbox_log("avvio stream fallito: %s", error != NULL && error[0] ? error : "errore");
    }
    return started;
}

void MboxEngineStop(MboxEngineRef engine) {
    if (engine != NULL) {
        [driver_from(engine) stop];
    }
}
