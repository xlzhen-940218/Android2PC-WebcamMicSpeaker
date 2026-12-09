/*
 * lwmmic-camera-feeder
 *
 * Feeds the signed "OBS Virtual Camera" Camera Extension (installed once by
 * OBS.app) from /tmp/lwmmic/camera.shm, with no OBS process running.
 *
 * The extension exposes two CMIO streams per device: [0] source (apps read),
 * [1] sink (we enqueue into).  Its sink accepts any client
 * (authorizedToStartStream returns true), so a tiny CMIO client is enough.
 * This is the only stock-macOS way to get a third-party virtual camera
 * without a Developer ID / SIP downgrade on macOS 27.
 */

#import <Foundation/Foundation.h>
#include <Accelerate/Accelerate.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreMediaIO/CMIOHardware.h>
#include <CoreVideo/CoreVideo.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SHM_PATH "/tmp/lwmmic/camera.shm"
#define SHM_MAGIC 0x4C574D43u
#define SHM_VERSION 1u
#define SHM_HDR 4096u
#define SHM_STRIDE (1920u * 1080u * 4u)
#define TARGET_W 1920u
#define TARGET_H 1080u
#define TARGET_FPS 30u
#define OBS_DEVICE_UID "7626645E-4425-469E-9D8B-97E0FA59AC75"

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
    (void) sig;
    g_stop = 1;
}

static void on_queue_altered(CMIOStreamID stream, void *refcon, void *data)
{
    (void) stream;
    (void) refcon;
    (void) data;
}

static inline uint64_t rd64(const uint8_t *p)
{
    return __atomic_load_n((const uint64_t *) p, __ATOMIC_ACQUIRE);
}

static inline uint32_t rd32(const uint8_t *p)
{
    return __atomic_load_n((const uint32_t *) p, __ATOMIC_ACQUIRE);
}

typedef struct {
    int fd;
    uint8_t *map;
    size_t size;
    uint32_t slots;
    uint64_t last_seq;
    uint32_t width;
    uint32_t height;
    uint8_t *frame;
    size_t frame_cap;
} Source;

static void source_close(Source *s)
{
    if (s->map) {
        munmap(s->map, s->size);
        s->map = NULL;
    }
    if (s->fd >= 0) {
        close(s->fd);
        s->fd = -1;
    }
    free(s->frame);
    s->frame = NULL;
}

static int source_open(Source *s)
{
    memset(s, 0, sizeof(*s));
    s->fd = -1;
    int fd = open(SHM_PATH, O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t) st.st_size < SHM_HDR + SHM_STRIDE) {
        close(fd);
        return 0;
    }
    uint8_t *map = (uint8_t *) mmap(NULL, (size_t) st.st_size, PROT_READ,
                                    MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return 0;
    }
    if (rd32(map) != SHM_MAGIC || rd32(map + 4) != SHM_VERSION) {
        munmap(map, (size_t) st.st_size);
        close(fd);
        return 0;
    }
    s->fd = fd;
    s->map = map;
    s->size = (size_t) st.st_size;
    s->slots = rd32(map + 24);
    s->width = rd32(map + 8);
    s->height = rd32(map + 12);
    if (s->slots == 0 || s->slots > 4) {
        source_close(s);
        return 0;
    }
    fprintf(stderr, "feeder: shm attached %ux%u slots=%u\n", s->width, s->height,
            s->slots);
    return 1;
}

/* Returns 1 and points *out at a private copy when a new frame is available. */
static int source_latest(Source *s, uint32_t *w, uint32_t *h, const uint8_t **out)
{
    if (!s->map) {
        return 0;
    }
    uint64_t seq = rd64(s->map + 32);
    if (seq == 0 || seq == s->last_seq) {
        return 0;
    }
    uint32_t slot = rd32(s->map + 40);
    if (slot >= s->slots || rd64(s->map + 64 + slot * 8) != seq) {
        return 0;
    }
    uint32_t fw = rd32(s->map + 8);
    uint32_t fh = rd32(s->map + 12);
    uint32_t len = rd32(s->map + 128 + slot * 4);
    if (fw < 16 || fh < 16 || fw > 1920 || fh > 1080 || len != fw * fh * 4 ||
        len > SHM_STRIDE) {
        return 0;
    }
    if (s->frame_cap < len) {
        uint8_t *p = (uint8_t *) realloc(s->frame, len);
        if (!p) {
            return 0;
        }
        s->frame = p;
        s->frame_cap = len;
    }
    memcpy(s->frame, s->map + SHM_HDR + (size_t) slot * SHM_STRIDE, len);
    s->last_seq = seq;
    s->width = fw;
    s->height = fh;
    *w = fw;
    *h = fh;
    *out = s->frame;
    return 1;
}

static CFStringRef copy_string_property(CMIOObjectID object,
                                        CMIOObjectPropertySelector selector)
{
    CMIOObjectPropertyAddress addr = {
        .mSelector = selector,
        .mScope = kCMIOObjectPropertyScopeGlobal,
        .mElement = kCMIOObjectPropertyElementMain,
    };
    UInt32 size = 0;
    if (CMIOObjectGetPropertyDataSize(object, &addr, 0, NULL, &size) != noErr ||
        size == 0) {
        return NULL;
    }
    CFStringRef value = NULL;
    UInt32 used = 0;
    if (CMIOObjectGetPropertyData(object, &addr, 0, NULL, size, &used, &value) !=
            noErr) {
        return NULL;
    }
    return value;
}

static int device_matches(CMIODeviceID device, CFStringRef wanted_uid)
{
    CFStringRef uid = copy_string_property(device, kCMIODevicePropertyDeviceUID);
    if (uid) {
        int match = (CFStringCompare(uid, wanted_uid, 0) == kCFCompareEqualTo);
        CFRelease(uid);
        if (match) {
            return 1;
        }
    }
    CFStringRef name = copy_string_property(device, kCMIOObjectPropertyName);
    if (name) {
        int match = (CFStringFind(name, CFSTR("OBS Virtual Camera"), 0).location !=
                     kCFNotFound);
        CFRelease(name);
        if (match) {
            return 1;
        }
    }
    return 0;
}

static uint32_t stream_direction(CMIOStreamID stream)
{
    CMIOObjectPropertyAddress addr = {
        .mSelector = kCMIOStreamPropertyDirection,
        .mScope = kCMIOObjectPropertyScopeGlobal,
        .mElement = kCMIOObjectPropertyElementMain,
    };
    UInt32 direction = 0;
    UInt32 used = 0;
    if (CMIOObjectGetPropertyData(stream, &addr, 0, NULL, sizeof(direction), &used,
                                  &direction) != noErr) {
        return UINT32_MAX;
    }
    return direction;
}

static CMIODeviceID find_obs_device(void)
{
    CMIOObjectPropertyAddress addr = {
        .mSelector = kCMIOHardwarePropertyDevices,
        .mScope = kCMIOObjectPropertyScopeGlobal,
        .mElement = kCMIOObjectPropertyElementMain,
    };
    UInt32 size = 0;
    if (CMIOObjectGetPropertyDataSize(kCMIOObjectSystemObject, &addr, 0, NULL,
                                      &size) != noErr || size == 0) {
        return 0;
    }
    CMIODeviceID *devices = (CMIODeviceID *) malloc(size);
    UInt32 used = 0;
    if (!devices) {
        return 0;
    }
    if (CMIOObjectGetPropertyData(kCMIOObjectSystemObject, &addr, 0, NULL, size,
                                  &used, devices) != noErr) {
        free(devices);
        return 0;
    }
    size_t count = size / sizeof(CMIODeviceID);
    CFStringRef wanted = CFStringCreateWithCString(kCFAllocatorDefault,
                                                   OBS_DEVICE_UID,
                                                   kCFStringEncodingUTF8);
    CMIODeviceID found = 0;
    for (size_t i = 0; i < count && !found; i++) {
        if (device_matches(devices[i], wanted)) {
            found = devices[i];
        }
    }
    CFRelease(wanted);
    free(devices);
    return found;
}

static void describe_stream(CMIOStreamID stream)
{
    CMIOObjectPropertyAddress addr = {
        .mSelector = kCMIOObjectPropertyName,
        .mScope = kCMIOObjectPropertyScopeGlobal,
        .mElement = kCMIOObjectPropertyElementMain,
    };
    UInt32 size = 0;
    CFStringRef name = NULL;
    if (CMIOObjectGetPropertyDataSize(stream, &addr, 0, NULL, &size) == noErr &&
        size > 0) {
        UInt32 used = 0;
        if (CMIOObjectGetPropertyData(stream, &addr, 0, NULL, size, &used, &name) ==
                noErr && name) {
            char buf[256] = {0};
            CFStringGetCString(name, buf, sizeof(buf), kCFStringEncodingUTF8);
            fprintf(stderr, "feeder: stream %u name=\"%s\"\n", (unsigned) stream,
                    buf);
            CFRelease(name);
        }
    }
}

int main(void)
{
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    Source source;
    if (!source_open(&source)) {
        fprintf(stderr, "feeder: shm not available yet (%s), will retry\n",
                SHM_PATH);
    }

    CMIODeviceID device = 0;
    for (int attempt = 0; attempt < 50 && !g_stop; attempt++) {
        device = find_obs_device();
        if (device) {
            break;
        }
        struct timespec ts = {.tv_nsec = 200 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    if (!device) {
        fprintf(stderr, "feeder: OBS Virtual Camera device not found; install/enable "
                        "the OBS Camera Extension first\n");
        source_close(&source);
        return 2;
    }

    CMIOObjectPropertyAddress addr = {
        .mSelector = kCMIODevicePropertyStreams,
        .mScope = kCMIOObjectPropertyScopeGlobal,
        .mElement = kCMIOObjectPropertyElementMain,
    };
    UInt32 size = 0;
    if (CMIOObjectGetPropertyDataSize(device, &addr, 0, NULL, &size) != noErr ||
        size < 2 * sizeof(CMIOStreamID)) {
        fprintf(stderr, "feeder: camera extension has no sink stream\n");
        source_close(&source);
        return 3;
    }
    CMIOStreamID *streams = (CMIOStreamID *) malloc(size);
    UInt32 used = 0;
    if (!streams ||
        CMIOObjectGetPropertyData(device, &addr, 0, NULL, size, &used, streams) !=
            noErr) {
        fprintf(stderr, "feeder: cannot enumerate streams\n");
        free(streams);
        source_close(&source);
        return 3;
    }
    size_t stream_count = size / sizeof(CMIOStreamID);
    CMIOStreamID sink = 0;
    for (size_t i = 0; i < stream_count; i++) {
        uint32_t direction = stream_direction(streams[i]);
        fprintf(stderr, "feeder: stream %u direction=%d\n", (unsigned) streams[i],
                (int) direction);
        describe_stream(streams[i]);
        if (direction == 1) {
            sink = streams[i];
        }
    }
    if (!sink) {
        /* OBS orders the streams [source, sink]; fall back to the last one. */
        sink = streams[stream_count - 1];
    }
    free(streams);

    CMSimpleQueueRef queue = NULL;
    OSStatus status = CMIOStreamCopyBufferQueue(sink, on_queue_altered, NULL, &queue);
    if (status != noErr || !queue) {
        fprintf(stderr, "feeder: CMIOStreamCopyBufferQueue failed: %d\n",
                (int) status);
        source_close(&source);
        return 4;
    }

    CMFormatDescriptionRef format = NULL;
    status = CMVideoFormatDescriptionCreate(kCFAllocatorDefault,
                                            kCVPixelFormatType_32BGRA, TARGET_W,
                                            TARGET_H, NULL, &format);
    if (status != noErr) {
        fprintf(stderr, "feeder: format description failed: %d\n", (int) status);
        CFRelease(queue);
        source_close(&source);
        return 4;
    }

    NSDictionary *pool_attrs = @{
        (id) kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
        (id) kCVPixelBufferWidthKey : @(TARGET_W),
        (id) kCVPixelBufferHeightKey : @(TARGET_H),
        (id) kCVPixelBufferIOSurfacePropertiesKey : @{},
    };
    CVPixelBufferPoolRef pool = NULL;
    status = CVPixelBufferPoolCreate(kCFAllocatorDefault, NULL,
                                     (__bridge CFDictionaryRef) pool_attrs, &pool);
    if (status != kCVReturnSuccess || !pool) {
        fprintf(stderr, "feeder: pixel buffer pool failed: %d\n", (int) status);
        CFRelease(format);
        CFRelease(queue);
        source_close(&source);
        return 4;
    }

    status = CMIODeviceStartStream(device, sink);
    if (status != noErr) {
        fprintf(stderr, "feeder: CMIODeviceStartStream failed: %d\n", (int) status);
        CVPixelBufferPoolRelease(pool);
        CFRelease(format);
        CFRelease(queue);
        source_close(&source);
        return 5;
    }
    fprintf(stderr, "feeder: started, feeding OBS Virtual Camera at %ux%u@%u\n",
            TARGET_W, TARGET_H, TARGET_FPS);

    uint64_t sent = 0;
    uint64_t dropped = 0;
    uint64_t last_report = 0;
    struct timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    const long period_ns = 1000000000L / TARGET_FPS;

    while (!g_stop) {
        uint32_t sw = 0, sh = 0;
        const uint8_t *src = NULL;
        int new_frame = source_latest(&source, &sw, &sh, &src);

        CVPixelBufferRef pixel = NULL;
        if (CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool,
                                               &pixel) == kCVReturnSuccess &&
            pixel) {
            CVPixelBufferLockBaseAddress(pixel, 0);
            uint8_t *dst = (uint8_t *) CVPixelBufferGetBaseAddress(pixel);
            size_t dst_row = CVPixelBufferGetBytesPerRow(pixel);
            if (new_frame && src && sw && sh) {
                if (sw == TARGET_W && sh == TARGET_H && dst_row == sw * 4) {
                    memcpy(dst, src, (size_t) sw * sh * 4);
                } else {
                    vImage_Buffer in = {.data = (void *) src,
                                        .height = sh,
                                        .width = sw,
                                        .rowBytes = sw * 4};
                    vImage_Buffer out = {.data = dst,
                                         .height = TARGET_H,
                                         .width = TARGET_W,
                                         .rowBytes = dst_row};
                    vImageScale_ARGB8888(&in, &out, NULL, kvImageNoFlags);
                }
                /* keep the last frame for repeat when the host stalls */
                if (source.width != sw || source.height != sh) {
                    source.width = sw;
                    source.height = sh;
                }
            } else if (source.frame && source.width && source.height) {
                if (source.width == TARGET_W && source.height == TARGET_H &&
                    dst_row == source.width * 4) {
                    memcpy(dst, source.frame, (size_t) source.width * source.height * 4);
                } else {
                    vImage_Buffer in = {.data = source.frame,
                                        .height = source.height,
                                        .width = source.width,
                                        .rowBytes = source.width * 4};
                    vImage_Buffer out = {.data = dst,
                                         .height = TARGET_H,
                                         .width = TARGET_W,
                                         .rowBytes = dst_row};
                    vImageScale_ARGB8888(&in, &out, NULL, kvImageNoFlags);
                }
            } else {
                memset(dst, 0, dst_row * TARGET_H);
                for (uint32_t y = 0; y < TARGET_H; y++) {
                    uint32_t *row = (uint32_t *) (dst + y * dst_row);
                    for (uint32_t x = 0; x < TARGET_W; x++) {
                        row[x] = 0xFF000000u;
                    }
                }
            }
            CVPixelBufferUnlockBaseAddress(pixel, 0);

            CMSampleTimingInfo timing = {
                .duration = CMTimeMake(1, TARGET_FPS),
                .presentationTimeStamp =
                    CMClockGetTime(CMClockGetHostTimeClock()),
                .decodeTimeStamp = kCMTimeInvalid,
            };
            CMSampleBufferRef sample = NULL;
            if (CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pixel, true,
                                                   NULL, NULL, format, &timing,
                                                   &sample) == noErr &&
                sample) {
                if (CMSimpleQueueGetCount(queue) < CMSimpleQueueGetCapacity(queue)) {
                    if (CMSimpleQueueEnqueue(queue, sample) == noErr) {
                        sent++;
                    } else {
                        dropped++;
                        CFRelease(sample);
                    }
                } else {
                    dropped++;
                    CFRelease(sample);
                }
            }
            CVPixelBufferRelease(pixel);
        } else {
            dropped++;
        }

        uint64_t now = (uint64_t) time(NULL);
        if (now - last_report >= 5) {
            last_report = now;
            fprintf(stderr, "feeder: sent=%llu dropped=%llu\n",
                    (unsigned long long) sent, (unsigned long long) dropped);
        }

        next.tv_nsec += period_ns;
        while (next.tv_nsec >= 1000000000L) {
            next.tv_nsec -= 1000000000L;
            next.tv_sec++;
        }
        struct timespec now_ts;
        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        long long delta_ns = (long long) (next.tv_sec - now_ts.tv_sec) * 1000000000LL +
                             (long long) (next.tv_nsec - now_ts.tv_nsec);
        if (delta_ns > 0) {
            nanosleep(&(struct timespec){.tv_sec = delta_ns / 1000000000LL,
                                         .tv_nsec = delta_ns % 1000000000LL},
                      NULL);
        } else {
            next = now_ts;
            next.tv_nsec += period_ns;
            if (next.tv_nsec >= 1000000000L) {
                next.tv_nsec -= 1000000000L;
                next.tv_sec++;
            }
        }
    }

    fprintf(stderr, "feeder: stopping\n");
    CMIODeviceStopStream(device, sink);
    CVPixelBufferPoolRelease(pool);
    CFRelease(format);
    CFRelease(queue);
    source_close(&source);
    return 0;
}
