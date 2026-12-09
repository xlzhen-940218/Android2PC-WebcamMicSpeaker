//
//  FrameSource.mm
//  CMIOVirtualCam (Android2PC)
//
//  Shared-memory frame source.  See FrameSource.h for the segment layout.
//

#import "FrameSource.h"

#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef VC_SHM_PATH
#define VC_SHM_PATH "/tmp/lwmmic/camera.shm"
#endif
#define SHM_PATH VC_SHM_PATH
#define SHM_MAGIC 0x4C574D43u
#define SHM_VERSION 1u
#define SHM_HDR 4096u
#define SHM_SLOT_STRIDE (1920u * 1080u * 4u)

static inline uint64_t rd64(const uint8_t *p) __attribute__((always_inline));
static inline uint64_t rd64(const uint8_t *p) { return __atomic_load_n((const uint64_t *)p, __ATOMIC_ACQUIRE); }
static inline uint32_t rd32(const uint8_t *p) { return __atomic_load_n((const uint32_t *)p, __ATOMIC_ACQUIRE); }

@implementation FrameSource {
    int _fd;
    uint8_t *_map;
    size_t _mapSize;
    uint32_t _slots;
    uint64_t _lastSeq;
    BOOL _hasHost;
    uint32_t _width;
    uint32_t _height;
    double _frameRate;
    dev_t _dev;
    ino_t _ino;
    uint32_t _tick;
}

- (instancetype)init {
    self = [super init];
    _fd = -1;
    _map = NULL;
    _mapSize = 0;
    _slots = 0;
    _lastSeq = 0;
    _hasHost = NO;
    _width = 1280;
    _height = 720;
    _frameRate = 30.0;
    [self openSegment];
    return self;
}

- (void)openSegment {
    int fd = open(SHM_PATH, O_RDONLY);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size < SHM_HDR + (size_t)SHM_SLOT_STRIDE) {
        close(fd);
        return;
    }
    size_t size = (size_t)st.st_size;
    uint8_t *map = (uint8_t *)mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) { close(fd); return; }

    uint32_t magic = rd32(map + 0);
    uint32_t version = rd32(map + 4);
    uint32_t w = rd32(map + 8);
    uint32_t h = rd32(map + 12);
    uint32_t fps = rd32(map + 16);
    uint32_t frameBytes = rd32(map + 20);
    uint32_t slots = rd32(map + 24);

    // The metadata block (64..) is only laid out for up to 4 slots.
    if (magic != SHM_MAGIC || version != SHM_VERSION || slots == 0 || slots > 4 ||
        w == 0 || h == 0 || w > 1920 || h > 1080 ||
        frameBytes != w * h * 4 || frameBytes > SHM_SLOT_STRIDE ||
        size < SHM_HDR + (size_t)slots * SHM_SLOT_STRIDE) {
        munmap(map, size);
        close(fd);
        return;
    }

    _fd = fd;
    _map = map;
    _mapSize = size;
    _slots = slots;
    _width = w;
    _height = h;
    _frameRate = (fps >= 1 && fps <= 120) ? (double)fps : 30.0;
    _hasHost = YES;
    _dev = st.st_dev;
    _ino = st.st_ino;
}

- (void)closeSegment {
    if (_map) { munmap(_map, _mapSize); _map = NULL; }
    if (_fd >= 0) { close(_fd); _fd = -1; }
    _mapSize = 0;
    _slots = 0;
    _hasHost = NO;
}

- (void)dealloc {
    [self closeSegment];
}

- (BOOL)hasHost { return _hasHost; }

- (BOOL)copyFrameIntoPixelBuffer:(CVPixelBufferRef)pixelBuffer frameIndex:(uint64_t)frameIndex {
    if (CVPixelBufferGetPixelFormatType(pixelBuffer) != kCVPixelFormatType_32BGRA) return NO;

    CVPixelBufferLockBaseAddress(pixelBuffer, 0);
    uint8_t *dst = (uint8_t *)CVPixelBufferGetBaseAddress(pixelBuffer);
    size_t dstRow = CVPixelBufferGetBytesPerRow(pixelBuffer);
    size_t w = CVPixelBufferGetWidth(pixelBuffer);
    size_t h = CVPixelBufferGetHeight(pixelBuffer);

    // The host may restart and replace the segment: revalidate every ~2 s.
    if (++_tick % 60 == 0) {
        struct stat st;
        if (stat(SHM_PATH, &st) == 0 && (_dev != st.st_dev || _ino != st.st_ino)) {
            [self closeSegment];
            [self openSegment];
        }
    }

    BOOL produced = NO;
    if (_hasHost && _map) {
        uint64_t seq = rd64(_map + 32);
        uint32_t slot = rd32(_map + 40);
        if (seq != 0 && seq != _lastSeq && slot < _slots) {
            // Retry a couple of times if the host is mid-write.
            for (int attempt = 0; attempt < 3; attempt++) {
                if (rd64(_map + 64 + slot * 8) != seq) {  // slot_seq must match latest_seq
                    seq = rd64(_map + 32);
                    slot = rd32(_map + 40);
                    continue;
                }
                uint32_t len = rd32(_map + 128 + slot * 4);
                size_t srcRow = w * 4;
                if (len >= h * srcRow && len <= SHM_SLOT_STRIDE) {
                    const uint8_t *src = _map + SHM_HDR + (size_t)slot * SHM_SLOT_STRIDE;
                    for (size_t y = 0; y < h; y++)
                        memcpy(dst + y * dstRow, src + y * srcRow, srcRow);
                    _lastSeq = seq;
                    produced = YES;
                }
                break;
            }
        }
    } else {
        // No host yet: opaque black so clients get a valid 30 fps signal.
        for (size_t y = 0; y < h; y++) {
            uint32_t *row = (uint32_t *)(dst + y * dstRow);
            for (size_t x = 0; x < w; x++) row[x] = 0xFF000000u;  // BGRA: B=G=R=0, A=255
        }
        produced = YES;
    }

    CVPixelBufferUnlockBaseAddress(pixelBuffer, 0);
    return produced;
}

@end
