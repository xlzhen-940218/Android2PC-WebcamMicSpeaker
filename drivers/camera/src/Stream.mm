//
//  Stream.mm
//  CMIOVirtualCam
//
//  CMIOStream implementation: owns the CMSimpleQueue the host drains, a
//  CMIOStreamClock and a 30 fps timer that creates 32BGRA CVPixelBuffers and
//  wraps them in CMIOSampleBuffers.
//
//  Derived from elisescu/coremediaio-dal-minimal-example (MIT, John Boiles).
//

#import "Stream.h"

#import <CoreMediaIO/CMIOSampleBuffer.h>
#import <mach/mach_time.h>

#import "FrameSource.h"
#import "Logging.h"

@interface Stream () {
    CMSimpleQueueRef _queue;
    CFTypeRef _clock;
    CMVideoFormatDescriptionRef _formatDescription;
    FrameSource *_frameSource;
    dispatch_source_t _frameDispatchSource;
    uint64_t _frameIndex;
}

@property CMIODeviceStreamQueueAlteredProc alteredProc;
@property void *alteredRefCon;
@property (readonly) CMSimpleQueueRef queue;
@property (readonly) CFTypeRef clock;
@property (readonly) CMVideoFormatDescriptionRef formatDescription;
@property uint64_t sequenceNumber;

@end

@implementation Stream

#define FPS 30.0

- (instancetype)init {
    self = [super init];
    if (self) {
        _frameSource = [[FrameSource alloc] init];
        _frameDispatchSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                                                      dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));
        dispatch_source_set_timer(_frameDispatchSource,
                                  dispatch_time(DISPATCH_TIME_NOW, 0),
                                  (uint64_t)(NSEC_PER_SEC / FPS),
                                  0);
        __weak typeof(self) wself = self;
        dispatch_source_set_event_handler(_frameDispatchSource, ^{
            [wself pushFrame];
        });
    }
    return self;
}

- (void)dealloc {
    CMIOStreamClockInvalidate(_clock);
    if (_clock) CFRelease(_clock);
    if (_queue) CFRelease(_queue);
    if (_formatDescription) CFRelease(_formatDescription);
    if (_frameDispatchSource) dispatch_source_cancel(_frameDispatchSource);
}

- (void)startServingFrames {
    dispatch_resume(_frameDispatchSource);
}

- (void)stopServingFrames {
    dispatch_suspend(_frameDispatchSource);
}

- (CMSimpleQueueRef)queue {
    if (_queue == NULL) {
        // Capacity must be at least 1; one second of frames avoids drops.
        OSStatus err = CMSimpleQueueCreate(kCFAllocatorDefault, (int32_t)FPS, &_queue);
        if (err != noErr) DLog(@"CMSimpleQueueCreate err %d", (int)err);
    }
    return _queue;
}

- (CFTypeRef)clock {
    if (_clock == NULL) {
        OSStatus err = CMIOStreamClockCreate(kCFAllocatorDefault,
                                             CFSTR("CMIOVirtualCam::Stream::clock"),
                                             (__bridge void *)self,
                                             CMTimeMake(1, 10), 100, 10, &_clock);
        if (err != noErr) DLog(@"CMIOStreamClockCreate err %d", (int)err);
    }
    return _clock;
}

/// 32BGRA format description that matches the actual buffers we deliver.
/// Using kCMVideoCodecType_422YpCbCr8 together with a 32ARGB buffer (as some
/// old samples do) makes QuickTime refuse to record and some clients show
/// nothing, so derive the format description from a real buffer instead.
- (CMVideoFormatDescriptionRef)formatDescription {
    if (_formatDescription == NULL) {
        CVPixelBufferRef pb = NULL;
        NSDictionary *attrs = @{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
        CVReturn cvErr = CVPixelBufferCreate(kCFAllocatorDefault, _frameSource.width, _frameSource.height,
                                             kCVPixelFormatType_32BGRA,
                                             (__bridge CFDictionaryRef)attrs, &pb);
        if (cvErr == kCVReturnSuccess && pb) {
            CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pb,
                                                         &_formatDescription);
            CVPixelBufferRelease(pb);
        }
        if (_formatDescription == NULL) {
            DLog(@"could not create format description");
        }
    }
    return _formatDescription;
}

- (CMSimpleQueueRef)copyBufferQueueWithAlteredProc:(CMIODeviceStreamQueueAlteredProc)alteredProc
                                     alteredRefCon:(void *)alteredRefCon {
    self.alteredProc = alteredProc;
    self.alteredRefCon = alteredRefCon;
    CFRetain(self.queue);       // copy semantics, caller releases
    return self.queue;
}

- (void)pushFrame {
    CMSimpleQueueRef queue = self.queue;
    if (!queue || CMSimpleQueueGetFullness(queue) >= 1.0) return;

    CVPixelBufferRef pixelBuffer = NULL;
    NSDictionary *attrs = @{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    CVReturn cvErr = CVPixelBufferCreate(kCFAllocatorDefault, _frameSource.width, _frameSource.height,
                                         kCVPixelFormatType_32BGRA,
                                         (__bridge CFDictionaryRef)attrs, &pixelBuffer);
    if (cvErr != kCVReturnSuccess || !pixelBuffer) {
        DLog(@"CVPixelBufferCreate failed %d", cvErr);
        return;
    }
    if (![_frameSource copyFrameIntoPixelBuffer:pixelBuffer frameIndex:_frameIndex]) {
        CVPixelBufferRelease(pixelBuffer);
        return;
    }

    // Presentation times must be sane and frame-accurate or QuickTime refuses
    // to record (large mach_absolute_time based times display but do not
    // record).  Scale is a multiple of the frame rate: 3000/30 fps = 100.
    const CMTimeScale scale = 3000;
    CMTime frameDuration = CMTimeMake(scale / FPS, scale);
    CMTime pts = CMTimeMake(frameDuration.value * (int64_t)_frameIndex, scale);
    CMSampleTimingInfo timing = { frameDuration, pts, pts };
    CMIOStreamClockPostTimingEvent(pts, mach_absolute_time(), true, self.clock);

    // Sequence numbers must come from CMIOGetNextSequenceNumber, not ++.
    self.sequenceNumber = CMIOGetNextSequenceNumber(self.sequenceNumber);

    CMSampleBufferRef sampleBuffer = NULL;
    OSStatus err = CMIOSampleBufferCreateForImageBuffer(kCFAllocatorDefault,
                                                        pixelBuffer,
                                                        self.formatDescription,
                                                        &timing,
                                                        self.sequenceNumber,
                                                        kCMIOSampleBufferNoDiscontinuities,
                                                        &sampleBuffer);
    CVPixelBufferRelease(pixelBuffer);
    if (err != noErr || !sampleBuffer) {
        DLog(@"CMIOSampleBufferCreateForImageBuffer err %d", (int)err);
        return;
    }

    CMSimpleQueueEnqueue(queue, sampleBuffer);
    _frameIndex++;
    // The queue retains the buffer; the altered proc may use it synchronously.
    if (self.alteredProc) self.alteredProc(self.objectId, sampleBuffer, self.alteredRefCon);
    CFRelease(sampleBuffer);
}

#pragma mark - CMIOObject

- (UInt32)getPropertyDataSizeWithAddress:(CMIOObjectPropertyAddress)address
                        qualifierDataSize:(UInt32)qualifierDataSize
                           qualifierData:(const void *)qualifierData {
    switch (address.mSelector) {
        case kCMIOObjectPropertyName:
        case kCMIOObjectPropertyManufacturer:
        case kCMIOObjectPropertyElementName:
        case kCMIOObjectPropertyElementCategoryName:
        case kCMIOObjectPropertyElementNumberName:
            return sizeof(CFStringRef);
        case kCMIOStreamPropertyInitialPresentationTimeStampForLinkedAndSyncedAudio:
            return sizeof(CMTime);
        case kCMIOStreamPropertyOutputBuffersNeededForThrottledPlayback:
        case kCMIOStreamPropertyDirection:
        case kCMIOStreamPropertyTerminalType:
        case kCMIOStreamPropertyStartingChannel:
        case kCMIOStreamPropertyLatency:
            return sizeof(UInt32);
        case kCMIOStreamPropertyFormatDescriptions:
            return sizeof(CFArrayRef);
        case kCMIOStreamPropertyFormatDescription:
            return sizeof(CMFormatDescriptionRef);
        case kCMIOStreamPropertyFrameRateRanges:
            return sizeof(AudioValueRange);
        case kCMIOStreamPropertyFrameRate:
        case kCMIOStreamPropertyFrameRates:
        case kCMIOStreamPropertyMinimumFrameRate:
            return sizeof(Float64);
        case kCMIOStreamPropertyClock:
            return sizeof(CFTypeRef);
        default:
            DLog(@"Stream unhandled size for %@", [ObjectStore StringFromPropertySelector:address.mSelector]);
            return 0;
    }
}

- (void)getPropertyDataWithAddress:(CMIOObjectPropertyAddress)address
                  qualifierDataSize:(UInt32)qualifierDataSize
                     qualifierData:(const void *)qualifierData
                          dataSize:(UInt32)dataSize
                          dataUsed:(UInt32 *)dataUsed
                              data:(void *)data {
    switch (address.mSelector) {
        case kCMIOObjectPropertyName:
            *(CFStringRef *)data = (__bridge CFStringRef)@"Android Phone Camera Stream";
            *dataUsed = sizeof(CFStringRef);
            break;
        case kCMIOObjectPropertyElementName:
            *(CFStringRef *)data = (__bridge CFStringRef)@"Android Phone Camera Stream Element";
            *dataUsed = sizeof(CFStringRef);
            break;
        case kCMIOObjectPropertyManufacturer:
            *(CFStringRef *)data = (__bridge CFStringRef)@"Android2PC";
            *dataUsed = sizeof(CFStringRef);
            break;
        case kCMIOStreamPropertyDirection:
            *(UInt32 *)data = 1;    // output (device -> host)
            *dataUsed = sizeof(UInt32);
            break;
        case kCMIOStreamPropertyFormatDescriptions: {
            CMVideoFormatDescriptionRef fmt = self.formatDescription;
            CFArrayRef array = fmt ? CFArrayCreate(kCFAllocatorDefault, (const void **)&fmt, 1,
                                                   &kCFTypeArrayCallBacks) : NULL;
            *(CFArrayRef *)data = array;
            *dataUsed = sizeof(CFArrayRef);
            break;
        }
        case kCMIOStreamPropertyFormatDescription:
            *(CMFormatDescriptionRef *)data = self.formatDescription;
            if (self.formatDescription) CFRetain(self.formatDescription);
            *dataUsed = sizeof(CMFormatDescriptionRef);
            break;
        case kCMIOStreamPropertyFrameRateRanges: {
            AudioValueRange range = { FPS, FPS };
            *(AudioValueRange *)data = range;
            *dataUsed = sizeof(AudioValueRange);
            break;
        }
        case kCMIOStreamPropertyFrameRate:
        case kCMIOStreamPropertyFrameRates:
        case kCMIOStreamPropertyMinimumFrameRate:
            *(Float64 *)data = FPS;
            *dataUsed = sizeof(Float64);
            break;
        case kCMIOStreamPropertyClock:
            *(CFTypeRef *)data = self.clock;
            // DAL expects the clock to be retained when returned (this mirrors
            // Apple's sample; not doing it crashes some clients).
            CFRetain(self.clock);
            *dataUsed = sizeof(CFTypeRef);
            break;
        default:
            DLog(@"Stream unhandled get for %@", [ObjectStore StringFromPropertySelector:address.mSelector]);
            *dataUsed = 0;
    }
}

- (BOOL)hasPropertyWithAddress:(CMIOObjectPropertyAddress)address {
    switch (address.mSelector) {
        case kCMIOObjectPropertyName:
        case kCMIOObjectPropertyManufacturer:
        case kCMIOObjectPropertyElementName:
        case kCMIOStreamPropertyFormatDescriptions:
        case kCMIOStreamPropertyFormatDescription:
        case kCMIOStreamPropertyFrameRateRanges:
        case kCMIOStreamPropertyFrameRate:
        case kCMIOStreamPropertyFrameRates:
        case kCMIOStreamPropertyMinimumFrameRate:
        case kCMIOStreamPropertyClock:
        case kCMIOStreamPropertyDirection:
            return YES;
        default:
            return NO;
    }
}

- (BOOL)isPropertySettableWithAddress:(CMIOObjectPropertyAddress)address {
    return NO;
}

- (void)setPropertyDataWithAddress:(CMIOObjectPropertyAddress)address
                 qualifierDataSize:(UInt32)qualifierDataSize
                    qualifierData:(const void *)qualifierData
                         dataSize:(UInt32)dataSize
                             data:(const void *)data {
    DLog(@"Stream unhandled set for %@", [ObjectStore StringFromPropertySelector:address.mSelector]);
}

@end
