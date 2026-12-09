// Verifies FrameSource against a live /tmp/lwmmic/camera.shm host.
// Build: clang++ -fobjc-arc -I../src shm_test.mm ../src/FrameSource.mm -framework Foundation -framework CoreVideo -o shm_test
#import "FrameSource.h"
#include <unistd.h>
#include <stdio.h>

static uint64_t checksum(CVPixelBufferRef pb) {
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    const uint8_t *p = (const uint8_t *)CVPixelBufferGetBaseAddress(pb);
    size_t n = CVPixelBufferGetBytesPerRow(pb) * CVPixelBufferGetHeight(pb);
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i += 97) h = (h ^ p[i]) * 1099511628211ULL;
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    return h;
}

int main() {
    @autoreleasepool {
        FrameSource *fs = [[FrameSource alloc] init];
        printf("hasHost=%d size=%ux%u fps=%.1f\n", fs.hasHost, fs.width, fs.height, fs.frameRate);
        CVPixelBufferRef pb = NULL;
        NSDictionary *attrs = @{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
        CVPixelBufferCreate(NULL, fs.width, fs.height, kCVPixelFormatType_32BGRA,
                            (__bridge CFDictionaryRef)attrs, &pb);
        BOOL a = [fs copyFrameIntoPixelBuffer:pb frameIndex:0];
        uint64_t ca = checksum(pb);
        BOOL b = [fs copyFrameIntoPixelBuffer:pb frameIndex:1];
        BOOL c = [fs copyFrameIntoPixelBuffer:pb frameIndex:2];
        usleep(120000);
        BOOL d = [fs copyFrameIntoPixelBuffer:pb frameIndex:3];
        printf("first=%d (sum=%016llx) immediate-2nd=%d 3rd=%d after120ms=%d\n",
               a, (unsigned long long)ca, b, c, d);
        CVPixelBufferRelease(pb);
        return (fs.hasHost ? (a && !b) : (a && b)) ? 0 : 1;
    }
}
