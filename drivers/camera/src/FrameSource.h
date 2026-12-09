//
//  FrameSource.h
//  CMIOVirtualCam (Android2PC)
//
//  Reads BGRA frames from the Android2PC host shared memory segment:
//      /tmp/lwmmic/camera.shm
//
//  Header (4096 bytes, little endian):
//      0   u32 magic        0x4C574D43 ("LWMC")
//      4   u32 version      1
//      8   u32 width
//      12  u32 height
//      16  u32 fps
//      20  u32 frame_bytes  (width*height*4)
//      24  u32 slots
//      28  u32 reserved
//      32  u64 latest_seq
//      40  u32 latest_slot
//      64  + slot*8  u64 slot_seq
//      96  + slot*8  u64 slot_pts_ns
//      128 + slot*4  u32 slot_len
//  Slot data: 4096 + slot*1920*1080*4, BGRA, packed rows (width*4 bytes).
//
//  The segment is opened read-only: the plug-in never writes host memory.
//  A new CVPixelBuffer is produced only when latest_seq changes; otherwise the
//  stream is skipped so the host's 30 fps cadence is preserved.  With no host
//  present (or before the first frame) opaque black frames are produced.
//

#import <Foundation/Foundation.h>
#import <CoreVideo/CoreVideo.h>

NS_ASSUME_NONNULL_BEGIN

@interface FrameSource : NSObject

@property (nonatomic, readonly) uint32_t width;
@property (nonatomic, readonly) uint32_t height;
@property (nonatomic, readonly) double frameRate;

/// YES when /tmp/lwmmic/camera.shm was mapped and validated.
@property (nonatomic, readonly) BOOL hasHost;

/// Fills an already-locked 32BGRA CVPixelBuffer with the newest host frame.
/// Returns NO when no new frame is available (caller should skip this tick).
- (BOOL)copyFrameIntoPixelBuffer:(CVPixelBufferRef)pixelBuffer frameIndex:(uint64_t)frameIndex;

@end

NS_ASSUME_NONNULL_END
