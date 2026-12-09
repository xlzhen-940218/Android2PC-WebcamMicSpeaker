/*
 * A2PCRing.h -- Lock-free single-producer / single-consumer audio ring
 *               living in a POSIX shared-memory object.
 *
 * Shared by:
 *   - the AudioServerPlugIn (inside coreaudiod, C11)
 *   - user-space host processes (Python via ctypes, C/C++ tools)
 *
 * Design rules (do not break these, they are the whole point):
 *   1. Fixed layout.  No bitfields, no enums-as-storage, explicit widths,
 *      explicit padding.  Offsets are ABI and are asserted at compile time
 *      and re-checked at attach time by both sides.
 *   2. The audio IO thread performs NO syscalls, NO allocation, NO locks,
 *      NO CF calls.  Only memcpy + C11 atomics on already-mapped memory.
 *   3. Indices are free-running 64-bit frame counters, masked to the
 *      power-of-two capacity.  Wrap-around is harmless because 2^64 frames
 *      is ~12 million years at 48 kHz.
 *   4. Cache coherency on Apple silicon (and x86_64) is handled by the
 *      hardware; what is *not* handled is compiler/CPU reordering, which is
 *      what the acquire/release pairs below are for.  No cache flush
 *      instructions are ever needed for normal cached memory.
 *
 * Direction conventions:
 *   MIC ring     : host(Python) = producer, plug-in = consumer  (phone -> Mac)
 *   SPEAKER ring : plug-in      = producer, host(Python) = consumer (Mac -> phone)
 */

#ifndef A2PC_RING_H
#define A2PC_RING_H

#include <mach/mach_time.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

#define A2PC_RING_MAGIC      0x41325052u   /* 'A2PR' */
#define A2PC_RING_VERSION    1u
#define A2PC_RING_MAX_CH     8u
#define A2PC_RING_HDR_BYTES  64u
#define A2PC_RING_DATA_OFF   128u          /* one full 64 B cache line of indices */

#ifdef __cplusplus
    #define A2PC_STATIC_ASSERT(c, m) static_assert(c, m)
#else
    #define A2PC_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

/* ------------------------------------------------------------------ */
/* 64-byte immutable(ish) description block.                          */
/* ------------------------------------------------------------------ */
typedef struct A2PCRingHeader
{
    uint32_t magic;             /* A2PC_RING_MAGIC                          @0  */
    uint16_t version;           /* A2PC_RING_VERSION                        @4  */
    uint16_t header_bytes;      /* sizeof(A2PCRingHeader) == 64             @6  */
    uint32_t channels;          /* 2                                        @8  */
    uint32_t sample_rate;       /* 48000                                    @12 */
    uint32_t frame_bytes;       /* channels * sizeof(float)                 @16 */
    uint32_t capacity_frames;   /* power of two                             @20 */
    uint32_t data_offset;       /* A2PC_RING_DATA_OFF == 128                @24 */
    uint32_t flags;             /* producer must set A2PC_FLAG_PRODUCER_LIVE@28 */
    uint64_t epoch_host_time;   /* mach_absolute_time() when created        @32 */
    uint64_t update_host_time;  /* producer heartbeat, mach_absolute_time() @40 */
    uint32_t producer_pid;                                                    /* @48 */
    uint32_t consumer_pid;                                                    /* @52 */
    uint64_t reserved0;                                                       /* @56 */
} A2PCRingHeader;               /* size 64 */

A2PC_STATIC_ASSERT(sizeof(A2PCRingHeader) == A2PC_RING_HDR_BYTES,
                   "A2PCRingHeader must be exactly 64 bytes");
A2PC_STATIC_ASSERT(offsetof(A2PCRingHeader, data_offset) == 24, "layout");
A2PC_STATIC_ASSERT(offsetof(A2PCRingHeader, epoch_host_time) == 32, "layout");

/* flags */
#define A2PC_FLAG_PRODUCER_LIVE  0x00000001u
#define A2PC_FLAG_CONSUMER_LIVE  0x00000002u

/* ------------------------------------------------------------------ */
/* Full object: header + one cache line of atomics + sample data.     */
/* ------------------------------------------------------------------ */
typedef struct A2PCRing
{
    /* @0 */
    A2PCRingHeader hdr;

    /* @64 : exactly one cache line, all 8-byte aligned */
    _Atomic uint64_t write_index;       /* frames produced (monotonic) @64  */
    _Atomic uint64_t read_index;        /* frames consumed (monotonic) @72  */
    _Atomic uint64_t overruns;          /* frames dropped by producer  @80  */
    _Atomic uint64_t underruns;         /* frames of silence padded    @88  */
    _Atomic uint64_t producer_host_time;/* last successful write       @96  */
    _Atomic uint64_t consumer_host_time;/* last successful read        @104 */
    _Atomic uint64_t producer_frames;   /* lifetime frame count        @112 */
    _Atomic uint64_t consumer_frames;   /* lifetime frame count        @120 */
    /* @128 : capacity_frames * frame_bytes of interleaved float32 */
} A2PCRing;

A2PC_STATIC_ASSERT(sizeof(A2PCRing) == A2PC_RING_DATA_OFF,
                   "A2PCRing must be exactly 128 bytes (data follows)");
A2PC_STATIC_ASSERT(offsetof(A2PCRing, write_index) == 64, "layout");
A2PC_STATIC_ASSERT(offsetof(A2PCRing, consumer_frames) == 120, "layout");
A2PC_STATIC_ASSERT(ATOMIC_LLONG_LOCK_FREE == 2,
                   "64-bit atomics must be lock-free for the RT thread");

/* ------------------------------------------------------------------ */
/* Geometry helpers                                                   */
/* ------------------------------------------------------------------ */

/** Total bytes needed for a ring of capacity_frames stereo float32 frames. */
static inline size_t A2PCRingByteSize(uint32_t capacity_frames, uint32_t channels)
{
    return (size_t)A2PC_RING_DATA_OFF + (size_t)capacity_frames * (size_t)channels * sizeof(float);
}

static inline float* A2PCRingData(A2PCRing* ring)
{
    return (float*)((uint8_t*)ring + A2PC_RING_DATA_OFF);
}

static inline const float* A2PCRingDataConst(const A2PCRing* ring)
{
    return (const float*)((const uint8_t*)ring + A2PC_RING_DATA_OFF);
}

/** True if the memory looks like a ring we understand (cheap, no atomics). */
static inline bool A2PCRingValidate(const A2PCRing* ring)
{
    if (ring == NULL) return false;
    const A2PCRingHeader* h = &ring->hdr;
    if (h->magic != A2PC_RING_MAGIC) return false;
    if (h->version != A2PC_RING_VERSION) return false;
    if (h->header_bytes != A2PC_RING_HDR_BYTES) return false;
    if (h->data_offset != A2PC_RING_DATA_OFF) return false;
    if (h->channels == 0 || h->channels > A2PC_RING_MAX_CH) return false;
    if (h->frame_bytes != h->channels * sizeof(float)) return false;
    if (h->capacity_frames == 0 || (h->capacity_frames & (h->capacity_frames - 1)) != 0) return false;
    return true;
}

/** Frames currently readable. */
static inline uint64_t A2PCRingAvailable(const A2PCRing* ring)
{
    uint64_t w = atomic_load_explicit(&ring->write_index, memory_order_acquire);
    uint64_t r = atomic_load_explicit(&ring->read_index, memory_order_relaxed);
    return (w - r);   /* unsigned wrap is fine */
}

/** Frames currently writable. */
static inline uint64_t A2PCRingSpace(const A2PCRing* ring)
{
    uint64_t w = atomic_load_explicit(&ring->write_index, memory_order_relaxed);
    uint64_t r = atomic_load_explicit(&ring->read_index, memory_order_acquire);
    uint64_t used = w - r;
    return used >= ring->hdr.capacity_frames ? 0 : (ring->hdr.capacity_frames - used);
}

/* ------------------------------------------------------------------ */
/* Producer / consumer, real-time safe.                               */
/* ------------------------------------------------------------------ */

/*
 * a2pc_ring_write: producer side.
 *   copies up to `frames`; if the ring is full it drops the OLDEST frames
 *   (keeps latency bounded, which is what you want for a live stream) and
 *   counts them in `overruns`.
 *   Returns frames actually written (< frames only if frames > capacity).
 */
static inline uint32_t A2PCRingWrite(A2PCRing* ring, const float* src, uint32_t frames)
{
    const uint32_t cap  = ring->hdr.capacity_frames;
    const uint32_t ch   = ring->hdr.channels;

    if (frames > cap) {                      /* clamp pathological request */
        src    += (size_t)(frames - cap) * ch;
        frames  = cap;
    }

    uint64_t w = atomic_load_explicit(&ring->write_index, memory_order_relaxed);
    uint64_t r = atomic_load_explicit(&ring->read_index,  memory_order_acquire);
    uint64_t used = w - r;

    if (used + frames > cap) {
        uint64_t drop = used + frames - cap;
        /* read_index is advanced by the consumer with a fetch_add too, so
         * forward-only fetch_add from both sides is race-free. */
        atomic_fetch_add_explicit(&ring->read_index, drop, memory_order_acq_rel);
        atomic_fetch_add_explicit(&ring->overruns, drop, memory_order_relaxed);
        used -= drop;
    }

    float* dst = A2PCRingData(ring);
    uint64_t widx = w & (uint64_t)(cap - 1);
    uint32_t first = (uint32_t)((widx + frames <= cap) ? frames : (cap - widx));

    memcpy(dst + widx * ch, src, (size_t)first * ch * sizeof(float));
    if (first < frames) {
        memcpy(dst, src + (size_t)first * ch, (size_t)(frames - first) * ch * sizeof(float));
    }

    atomic_store_explicit(&ring->write_index, w + frames, memory_order_release);
    atomic_store_explicit(&ring->producer_host_time, mach_absolute_time(), memory_order_relaxed);
    atomic_fetch_add_explicit(&ring->producer_frames, frames, memory_order_relaxed);
    return frames;
}

/*
 * a2pc_ring_read: consumer side.
 *   copies up to `frames`; if not enough data it zero-fills the tail
 *   (silence), counts the shortfall in `underruns`, and returns the number
 *   of REAL frames copied.
 */
static inline uint32_t A2PCRingRead(A2PCRing* ring, float* dst, uint32_t frames)
{
    const uint32_t cap = ring->hdr.capacity_frames;
    const uint32_t ch  = ring->hdr.channels;

    uint64_t w = atomic_load_explicit(&ring->write_index, memory_order_acquire);
    uint64_t r = atomic_load_explicit(&ring->read_index,  memory_order_relaxed);
    uint64_t avail = w - r;
    uint32_t n = (avail >= frames) ? frames : (uint32_t)avail;

    const float* src = A2PCRingDataConst(ring);
    if (n > 0) {
        uint64_t ridx = r & (uint64_t)(cap - 1);
        uint32_t first = (uint32_t)((ridx + n <= cap) ? n : (cap - ridx));
        memcpy(dst, src + ridx * ch, (size_t)first * ch * sizeof(float));
        if (first < n) {
            memcpy(dst + (size_t)first * ch, src, (size_t)(n - first) * ch * sizeof(float));
        }
        atomic_fetch_add_explicit(&ring->read_index, n, memory_order_release);
        atomic_store_explicit(&ring->consumer_host_time, mach_absolute_time(), memory_order_relaxed);
        atomic_fetch_add_explicit(&ring->consumer_frames, n, memory_order_relaxed);
    }

    if (n < frames) {
        memset(dst + (size_t)n * ch, 0, (size_t)(frames - n) * ch * sizeof(float));
        atomic_fetch_add_explicit(&ring->underruns, frames - n, memory_order_relaxed);
    }
    return n;
}

/* Producer-side initialisation.  Must be called exactly once, before any
 * consumer attaches.  `epoch` is mach_absolute_time(). */
static inline void A2PCRingInit(A2PCRing* ring, uint32_t capacity_frames,
                                uint32_t channels, uint32_t sample_rate,
                                uint64_t epoch)
{
    memset(ring, 0, A2PCRingByteSize(capacity_frames, channels));
    ring->hdr.magic           = A2PC_RING_MAGIC;
    ring->hdr.version         = A2PC_RING_VERSION;
    ring->hdr.header_bytes    = (uint16_t)sizeof(A2PCRingHeader);
    ring->hdr.channels        = channels;
    ring->hdr.sample_rate     = sample_rate;
    ring->hdr.frame_bytes     = channels * (uint32_t)sizeof(float);
    ring->hdr.capacity_frames = capacity_frames;
    ring->hdr.data_offset     = A2PC_RING_DATA_OFF;
    ring->hdr.flags           = A2PC_FLAG_PRODUCER_LIVE;
    ring->hdr.epoch_host_time = epoch;
    ring->hdr.update_host_time= epoch;
    ring->hdr.producer_pid    = (uint32_t)getpid();
    ring->hdr.consumer_pid    = 0;
    atomic_store(&ring->write_index, 0);
    atomic_store(&ring->read_index, 0);
    atomic_store(&ring->overruns, 0);
    atomic_store(&ring->underruns, 0);
    /* Publish the header only after everything else is in place. */
    atomic_thread_fence(memory_order_release);
}

#ifdef __cplusplus
}
#endif

#endif /* A2PC_RING_H */
