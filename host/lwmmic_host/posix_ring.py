#!/usr/bin/env python3
"""
posix_ring.py -- host side of the AndroidPhoneAudio shared-memory ring.

This mirrors A2PCRing.h byte for byte.  It is deliberately dependency-free
(ctypes + mmap only) so the bridge daemon can run under the system python3.

Why ctypes and not multiprocessing.shared_memory:
  * we need the shm object to be mode 0666 because coreaudiod runs as
    _coreaudiod, a different uid  ->  fchmod() on the fd;
  * we need the exact layout, not an opaque buffer;
  * we need to inspect the header the C side wrote.

Layout (little-endian, 64-bit):
    offset   0  A2PCRingHeader   (64 bytes)
    offset  64  write_index, read_index, overruns, underruns,
                producer_host_time, consumer_host_time,
                producer_frames, consumer_frames   (8 x uint64 = 64 bytes)
    offset 128  int16le/float32le sample data, interleaved, capacity*channels

Threading: one Python thread per ring is assumed (single producer for the mic
ring, single consumer for the speaker ring).  Python cannot emit an explicit
release fence, so the index store is a plain aligned 64-bit store.  On arm64
that is single-copy atomic; the only theoretical risk is store reordering,
which at worst makes the C side see one buffer of slightly stale audio.
Never a crash, never a torn index.  The C side always uses acquire/release.
"""

from __future__ import annotations

import ctypes
import ctypes.util
import mmap
import os
import struct
import time
from dataclasses import dataclass

MAGIC = 0x41325052  # 'A2PR'
VERSION = 1
HDR_BYTES = 64
DATA_OFF = 128
MAX_CH = 8

MIC_SHM_NAME = "/lwmmic.mic"
SPK_SHM_NAME = "/lwmmic.speaker"

SAMPLE_RATE = 48000
CHANNELS = 2
CAPACITY_FRAMES = 8192

FLAG_PRODUCER_LIVE = 0x1
FLAG_CONSUMER_LIVE = 0x2

_libc = ctypes.CDLL(ctypes.util.find_library("c"), use_errno=True)
_libc.shm_open.restype = ctypes.c_int
_libc.shm_open.argtypes = [ctypes.c_char_p, ctypes.c_int, ctypes.c_uint]
_libc.shm_unlink.restype = ctypes.c_int
_libc.shm_unlink.argtypes = [ctypes.c_char_p]

O_RDWR = os.O_RDWR
O_CREAT = os.O_CREAT
O_EXCL = os.O_EXCL

# magic, version, header_bytes, channels, sample_rate, frame_bytes,
# capacity_frames, data_offset, flags, epoch_host_time, update_host_time,
# producer_pid, consumer_pid, reserved0
_HDR = struct.Struct("<IHHIIIIIIQQIIQ")
_IDX = struct.Struct("<QQQQQQQQ")   # write, read, overruns, underruns, prod_ht, cons_ht, prod_frames, cons_frames
_U64 = struct.Struct("<Q")

assert _HDR.size == HDR_BYTES, _HDR.size
assert _IDX.size == 64, _IDX.size


def current_host_time() -> int:
    """mach_absolute_time(); ticks, not nanoseconds (see host_ticks_to_ns)."""
    libc = ctypes.CDLL(None)
    libc.mach_absolute_time.restype = ctypes.c_uint64
    return libc.mach_absolute_time()


def host_ticks_to_ns(ticks: int) -> float:
    """Convert mach ticks to ns using the timebase ratio."""
    libc = ctypes.CDLL(None)

    class _TimebaseInfo(ctypes.Structure):
        _fields_ = [("numer", ctypes.c_uint32), ("denom", ctypes.c_uint32)]

    info = _TimebaseInfo()
    libc.mach_timebase_info(ctypes.byref(info))
    return float(ticks) * info.numer / info.denom


class RingError(RuntimeError):
    pass


class SharedRing:
    """A POSIX shm ring, mapped into this process."""

    def __init__(self, name: str, capacity_frames: int = CAPACITY_FRAMES,
                 channels: int = CHANNELS, create: bool = False) -> None:
        """Open a ring.  create=True is for in-process tests ONLY.

        On macOS 27/arm64 a mode argument passed to shm_open() through ctypes
        never reaches the kernel, so a Python-created object ends up with mode 0
        and *no other process* (coreaudiod included) can open it.  The plug-in
        creates the real rings; see FINDINGS.md section 5.1.
        """
        self.name = name
        self.capacity = capacity_frames
        self.channels = channels
        self.frame_bytes = channels * 4
        self.bytes = DATA_OFF + capacity_frames * self.frame_bytes
        self._fd: int | None = None
        self._map: mmap.mmap | None = None

        if create:
            import warnings
            warnings.warn(
                "Creating POSIX shm from Python yields a mode-0 object that no other "
                "process can open; let AndroidPhoneAudio.driver create it (or run "
                "`ringtool create`) and open with create=False.",
                RuntimeWarning, stacklevel=2)
        flags = O_RDWR | (O_CREAT if create else 0)
        fd = _libc.shm_open(name.encode(), flags, 0o666)
        if fd < 0:
            err = ctypes.get_errno()
            raise RingError(f"shm_open({name}) failed: {err} {os.strerror(err)}")
        self._fd = fd

        if create:
            # coreaudiod is _coreaudiod, not us: it must be able to open too.
            try:
                os.fchmod(fd, 0o666)
            except OSError:
                pass
            os.ftruncate(fd, self.bytes)
            self._map = mmap.mmap(fd, self.bytes, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
            self._init_header()
        else:
            st = os.fstat(fd)
            if st.st_size < DATA_OFF:
                raise RingError(f"{name}: too small ({st.st_size} bytes)")
            self._map = mmap.mmap(fd, st.st_size, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
            hdr = self._read_header()
            if hdr["magic"] != MAGIC or hdr["version"] != VERSION:
                raise RingError(f"{name}: not an A2PC ring")
            self.capacity = hdr["capacity_frames"]
            self.channels = hdr["channels"]
            self.frame_bytes = hdr["frame_bytes"]
            self.bytes = DATA_OFF + self.capacity * self.frame_bytes

    # ---- header -----------------------------------------------------

    def _init_header(self) -> None:
        now = current_host_time()
        _HDR.pack_into(
            self._map, 0,
            MAGIC, VERSION, HDR_BYTES, self.channels, SAMPLE_RATE,
            self.frame_bytes, self.capacity, DATA_OFF, FLAG_PRODUCER_LIVE,
            now, now, os.getpid(), 0, 0,
        )
        _IDX.pack_into(self._map, HDR_BYTES, 0, 0, 0, 0, 0, 0, 0, 0)

    def _read_header(self) -> dict:
        (magic, version, header_bytes, channels, sample_rate, frame_bytes,
         capacity, data_offset, flags, epoch, update, ppid, cpid, _res) = _HDR.unpack_from(self._map, 0)
        return {
            "magic": magic, "version": version, "header_bytes": header_bytes,
            "channels": channels, "sample_rate": sample_rate, "frame_bytes": frame_bytes,
            "capacity_frames": capacity, "data_offset": data_offset, "flags": flags,
            "epoch_host_time": epoch, "update_host_time": update,
            "producer_pid": ppid, "consumer_pid": cpid,
        }

    def header(self) -> dict:
        return self._read_header()

    # ---- indices ----------------------------------------------------

    def _indices(self) -> tuple[int, int, int, int, int, int, int, int]:
        return _IDX.unpack_from(self._map, HDR_BYTES)

    @property
    def write_index(self) -> int:
        return struct.unpack_from("<Q", self._map, HDR_BYTES)[0]

    @property
    def read_index(self) -> int:
        return struct.unpack_from("<Q", self._map, HDR_BYTES + 8)[0]

    @property
    def available(self) -> int:
        return (self.write_index - self.read_index) & 0xFFFFFFFFFFFFFFFF

    @property
    def space(self) -> int:
        used = self.available
        return 0 if used >= self.capacity else self.capacity - used

    @property
    def overruns(self) -> int:
        return struct.unpack_from("<Q", self._map, HDR_BYTES + 16)[0]

    @property
    def underruns(self) -> int:
        return struct.unpack_from("<Q", self._map, HDR_BYTES + 24)[0]

    # ---- data -------------------------------------------------------

    def write(self, samples: bytes, frames: int) -> int:
        """Producer side.  Drops the OLDEST frames when the ring is full."""
        assert len(samples) == frames * self.frame_bytes
        space = self.space
        if frames > space:
            drop = frames - space
            _U64.pack_into(self._map, HDR_BYTES + 8, (self.read_index + drop) & 0xFFFFFFFFFFFFFFFF)
            self._bump(HDR_BYTES + 16, drop)     # overruns
        w = self.write_index
        cap = self.capacity
        widx = w & (cap - 1)
        first = min(frames, cap - widx)
        start = DATA_OFF + widx * self.frame_bytes
        self._map[start:start + first * self.frame_bytes] = samples[: first * self.frame_bytes]
        if first < frames:
            rest = samples[first * self.frame_bytes:]
            self._map[DATA_OFF:DATA_OFF + len(rest)] = rest
        _U64.pack_into(self._map, HDR_BYTES, (w + frames) & 0xFFFFFFFFFFFFFFFF)
        self._bump(HDR_BYTES + 32, current_host_time(), absolute=True)  # producer_host_time
        self._bump(HDR_BYTES + 48, frames)                              # producer_frames
        return frames

    def read(self, frames: int) -> bytes:
        """Consumer side.  Returns exactly frames*channels float32, zero padded."""
        r = self.read_index
        w = self.write_index
        avail = (w - r) & 0xFFFFFFFFFFFFFFFF
        n = min(frames, avail)
        cap = self.capacity
        out = bytearray(frames * self.frame_bytes)
        if n:
            ridx = r & (cap - 1)
            first = min(n, cap - ridx)
            start = DATA_OFF + ridx * self.frame_bytes
            out[: first * self.frame_bytes] = self._map[start:start + first * self.frame_bytes]
            if first < n:
                out[first * self.frame_bytes: n * self.frame_bytes] = \
                    self._map[DATA_OFF: DATA_OFF + (n - first) * self.frame_bytes]
            _U64.pack_into(self._map, HDR_BYTES + 8, (r + n) & 0xFFFFFFFFFFFFFFFF)
            self._bump(HDR_BYTES + 40, current_host_time(), absolute=True)  # consumer_host_time
            self._bump(HDR_BYTES + 56, n)                                   # consumer_frames
        if n < frames:
            self._bump(HDR_BYTES + 24, frames - n)   # underruns
        return bytes(out)

    def _bump(self, offset: int, value: int, absolute: bool = False) -> None:
        old = struct.unpack_from("<Q", self._map, offset)[0]
        struct.pack_into("<Q", self._map, offset, value if absolute else (old + value) & 0xFFFFFFFFFFFFFFFF)

    # ---- lifetime ---------------------------------------------------

    def close(self, unlink: bool = False) -> None:
        if self._map is not None:
            self._map.close()
            self._map = None
        if self._fd is not None:
            os.close(self._fd)
            self._fd = None
        if unlink:
            _libc.shm_unlink(self.name.encode())

    def __enter__(self) -> "SharedRing":
        return self

    def __exit__(self, *exc) -> None:
        self.close()


def unlink_all() -> None:
    for name in (MIC_SHM_NAME, SPK_SHM_NAME):
        _libc.shm_unlink(name.encode())


def selftest() -> int:
    """Layout + behaviour check; mirrors test/ring_test.c."""
    failures = 0

    def check(what: str, cond: bool) -> None:
        nonlocal failures
        if not cond:
            print(f"  FAIL {what}")
            failures += 1
        else:
            print(f"  ok   {what}")

    print("python side of the ring")
    check("header struct is 64 bytes", _HDR.size == 64)
    check("index struct is 64 bytes", _IDX.size == 64)

    unlink_all()
    _libc.shm_unlink(b"/a2pc.selftest")   # stale mode-0 object from an older run
    ring = SharedRing("/a2pc.selftest", capacity_frames=64, create=True)
    check("header magic", ring.header()["magic"] == MAGIC)
    check("capacity", ring.header()["capacity_frames"] == 64)
    check("starts empty", ring.available == 0)
    check("starts with full space", ring.space == 64)

    payload = struct.pack("<%df" % (32 * 2), *[float(i) for i in range(32 * 2)])
    ring.write(payload, 32)
    check("write makes 32 frames available", ring.available == 32)
    out = ring.read(32)
    check("read returns the same bytes", out == payload)

    # wrap-around
    ring.write(payload, 32)
    ring.read(32)
    payload2 = struct.pack("<%df" % (40 * 2), *[float(i) * 2 for i in range(40 * 2)])
    ring.write(payload2, 40)
    check("wrapped read matches", ring.read(40) == payload2)

    # overrun drops the oldest
    payload64 = struct.pack("<%df" % (64 * 2), *[1.0] * (64 * 2))
    ring.write(payload64, 64)
    ring.write(payload, 32)
    check("overrun counted", ring.overruns == 32)
    check("still exactly capacity", ring.available == 64)

    # underrun pads with silence (drain the ring first)
    ring.read(64)
    out = ring.read(64)
    check("empty read is silence", out == bytes(64 * 8))

    ring.close(unlink=True)
    print(f"{failures} failure(s)")
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    raise SystemExit(selftest())
