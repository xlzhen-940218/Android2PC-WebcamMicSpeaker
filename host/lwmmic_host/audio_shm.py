"""Host side of the two AndroidPhoneAudio POSIX-shm rings.

The HAL plug-in owns/creates the shm objects (Python cannot create them with
usable permissions on macOS 27).  We attach read-write and pump:

    /lwmmic.mic      host -> plug-in   phone microphone -> apps
    /lwmmic.speaker  plug-in -> host   apps -> phone speaker

Both rings are 48 kHz stereo float32, 8192 frames (~171 ms).
"""

from __future__ import annotations

import logging
import threading
import time
from array import array

from .posix_ring import MIC_SHM_NAME, SPK_SHM_NAME, RingError, SharedRing

log = logging.getLogger("lwmmic")


class AudioShm:
    def __init__(self) -> None:
        self.mic: SharedRing | None = None
        self.speaker: SharedRing | None = None
        self._last_attach = 0.0
        self._warned = False
        self._lock = threading.Lock()

    def attach(self, force: bool = False) -> bool:
        """Attach to whichever rings exist; retries at most every 2 seconds."""
        if self.mic is not None and self.speaker is not None:
            return True
        now = time.monotonic()
        if not force and now - self._last_attach < 2.0:
            return False
        with self._lock:
            if not force and now - self._last_attach < 2.0:
                return self.mic is not None
            self._last_attach = now
            if self.mic is None:
                try:
                    self.mic = SharedRing(MIC_SHM_NAME)
                    log.info("audio mic ring attached")
                except (RingError, OSError):
                    pass
            if self.speaker is None:
                try:
                    self.speaker = SharedRing(SPK_SHM_NAME)
                    log.info("audio speaker ring attached")
                except (RingError, OSError):
                    pass
            if (self.mic is None or self.speaker is None) and not self._warned:
                log.warning("audio rings not found; install the macOS audio driver "
                            "(`./bin/lwmmic setup`) for microphone/speaker")
                self._warned = True
            return self.mic is not None and self.speaker is not None

    # -- microphone --------------------------------------------------------
    def write_mic(self, pcm16_mono: bytes) -> int:
        self.attach()
        ring = self.mic
        if ring is None or len(pcm16_mono) < 2:
            return 0
        samples = array("h")
        samples.frombytes(pcm16_mono[:len(pcm16_mono) // 2 * 2])
        n = len(samples)
        if n == 0:
            return 0
        stereo = array("f", [0.0]) * (n * 2)
        for i in range(n):
            value = samples[i] / 32768.0
            stereo[2 * i] = value
            stereo[2 * i + 1] = value
        try:
            return ring.write(stereo.tobytes(), n)
        except (ValueError, BufferError):
            self.mic = None
            return 0

    def mic_buffered_ms(self) -> float:
        if self.mic is None:
            return 0.0
        return self.mic.available * 1000.0 / 48000.0

    # -- speaker -----------------------------------------------------------
    def read_speaker(self, max_frames: int = 480) -> bytes:
        self.attach()
        ring = self.speaker
        if ring is None:
            return b""
        available = ring.available
        if available <= 0:
            return b""
        n = min(available, max_frames)
        try:
            raw = ring.read(n)
        except (ValueError, BufferError):
            self.speaker = None
            return b""
        floats = array("f")
        floats.frombytes(raw)
        pcm = array("h", [0]) * len(floats)
        for i, value in enumerate(floats):
            if value > 1.0:
                value = 1.0
            elif value < -1.0:
                value = -1.0
            pcm[i] = int(value * 32767.0)
        return pcm.tobytes()

    def speaker_buffered_ms(self) -> float:
        if self.speaker is None:
            return 0.0
        return self.speaker.available * 1000.0 / 48000.0

    def close(self) -> None:
        for ring in (self.mic, self.speaker):
            if ring is not None:
                try:
                    ring.close()
                except Exception:  # noqa: BLE001
                    pass
        self.mic = None
        self.speaker = None
