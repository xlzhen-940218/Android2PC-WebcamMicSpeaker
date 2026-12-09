"""Camera frame ring shared with the CoreMediaIO DAL plug-in.

Layout (little-endian, 4096-byte header, 4 fixed slots of 1920x1080 BGRA):

  0   u32 magic          CAM_MAGIC
  4   u32 version
  8   u32 width          current frame width
  12  u32 height         current frame height
  16  u32 fps
  20  u32 frame_bytes    width*height*4
  24  u32 slot_count
  28  u32 reserved
  32  u64 latest_seq     0 = no frame yet
  40  u32 latest_slot
  44  u32 writer_pid
  48  u32 reserved[4]
  64  u64 slot_seq[4]
  96  u64 slot_pts_us[4]
  128 u32 slot_len[4]
  ... header padded to 4096, then 4 slots.
"""

from __future__ import annotations

import mmap
import os
import struct
import time
from pathlib import Path

from . import config

_HEADER_INIT = struct.Struct("<IIIIIIIIQII")
_U64 = struct.Struct("<Q")
_U32 = struct.Struct("<I")
_SLOT_SEQ_OFF = 64
_SLOT_PTS_OFF = 96
_SLOT_LEN_OFF = 128
_SLOT_DATA_OFF = config.CAM_HEADER_SIZE


class CameraShm:
    def __init__(self, path: Path = config.CAMERA_SHM):
        self.path = Path(path)
        self.mm: mmap.mmap | None = None
        self._seq = 0
        self.width = 0
        self.height = 0

    def create(self, width: int, height: int, fps: int) -> None:
        config.ensure_shm_dir()
        size = _SLOT_DATA_OFF + config.CAM_SLOTS * config.CAM_SLOT_STRIDE
        fd = os.open(self.path, os.O_RDWR | os.O_CREAT, 0o666)
        try:
            if os.fstat(fd).st_size < size:
                os.ftruncate(fd, size)
            os.chmod(self.path, 0o666)
            self.mm = mmap.mmap(fd, size, mmap.MAP_SHARED,
                                mmap.PROT_READ | mmap.PROT_WRITE)
        finally:
            os.close(fd)
        self.width = width
        self.height = height
        self._seq = 0
        self.mm[0:config.CAM_HEADER_SIZE] = b"\x00" * config.CAM_HEADER_SIZE
        _HEADER_INIT.pack_into(self.mm, 0, config.CAM_MAGIC, config.CAM_VERSION,
                               width, height, fps, width * height * 4,
                               config.CAM_SLOTS, 0, 0, 0, os.getpid())

    def set_format(self, width: int, height: int) -> None:
        if self.mm is None or (width == self.width and height == self.height):
            return
        self.width = width
        self.height = height
        _U32.pack_into(self.mm, 8, width)
        _U32.pack_into(self.mm, 12, height)
        _U32.pack_into(self.mm, 20, width * height * 4)

    def publish(self, frame: bytes, pts_us: int | None = None, width: int | None = None,
                height: int | None = None) -> None:
        if self.mm is None:
            raise RuntimeError("camera shm not created")
        if width is not None and height is not None:
            self.set_format(width, height)
        expected = self.width * self.height * 4
        if len(frame) != expected:
            raise ValueError(f"frame size {len(frame)} != {expected}")
        self._seq += 1
        seq = self._seq
        slot = seq % config.CAM_SLOTS
        base = _SLOT_DATA_OFF + slot * config.CAM_SLOT_STRIDE
        self.mm[base:base + len(frame)] = frame
        if pts_us is None:
            pts_us = time.monotonic_ns() // 1000
        _U64.pack_into(self.mm, _SLOT_SEQ_OFF + slot * 8, seq)
        _U64.pack_into(self.mm, _SLOT_PTS_OFF + slot * 8, pts_us)
        _U32.pack_into(self.mm, _SLOT_LEN_OFF + slot * 4, len(frame))
        # Slot metadata first, then latest_seq; readers re-check slot_seq.
        _U32.pack_into(self.mm, 40, slot)
        _U64.pack_into(self.mm, 32, seq)

    def close(self) -> None:
        if self.mm is not None:
            try:
                _U64.pack_into(self.mm, 32, 0)
            except (ValueError, TypeError):
                pass
            self.mm.close()
            self.mm = None
