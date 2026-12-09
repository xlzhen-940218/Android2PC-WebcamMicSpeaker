"""H.264 -> BGRA decoder feeding the camera shared-memory ring."""

from __future__ import annotations

import collections
import subprocess
import threading
import time
from typing import Callable

from . import config
from .camera_shm import CameraShm


class DecoderError(RuntimeError):
    pass


def _read_exact(stream, size: int) -> bytes | None:
    chunks = bytearray(size)
    view = memoryview(chunks)
    offset = 0
    while offset < size:
        got = stream.readinto(view[offset:])
        if not got:
            return None
        offset += got
    return bytes(chunks)


class H264Decoder:
    def __init__(self, shm: CameraShm, width: int, height: int, fps: int,
                 rotate: int = 0, mirror: bool = False,
                 log: Callable[[str], None] = print):
        self.shm = shm
        self.fps = fps
        self.rotate = rotate % 360
        self.mirror = mirror
        self.log = log
        self.out_width, self.out_height = (
            (height, width) if self.rotate in (90, 270) else (width, height))
        self.frame_bytes = self.out_width * self.out_height * 4
        self.proc: subprocess.Popen | None = None
        self.error: Exception | None = None
        self.frames = 0
        self.feeds = 0
        self.last_frame_at = 0.0
        self._stop = threading.Event()
        self._reader: threading.Thread | None = None
        self._stderr_thread: threading.Thread | None = None
        self._stderr_lines: collections.deque[str] = collections.deque(maxlen=30)

    def _command(self) -> list[str]:
        ffmpeg = config.ffmpeg_path()
        if not ffmpeg:
            raise DecoderError("ffmpeg not found (brew install ffmpeg)")
        video_filter = []
        if self.mirror:
            video_filter.append("hflip")
        if self.rotate == 90:
            video_filter.append("transpose=1")
        elif self.rotate == 180:
            video_filter.extend(["hflip", "vflip"])
        elif self.rotate == 270:
            video_filter.append("transpose=2")
        cmd = [
            ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin",
            "-probesize", "32", "-analyzeduration", "0",
            "-flags", "low_delay", "-threads", "1",
            "-f", "h264", "-i", "pipe:0",
            "-an", "-sn", "-dn",
            "-fps_mode", "passthrough",
            "-pix_fmt", "bgra",
            "-f", "rawvideo", "-flush_packets", "1", "pipe:1",
        ]
        if video_filter:
            # -vf must precede the output, after the input options.
            cmd[cmd.index("-fps_mode"):cmd.index("-fps_mode")] = [
                "-vf", ",".join(video_filter)]
        return cmd

    def start(self) -> None:
        cmd = self._command()
        self.log(f"decoder: {self.out_width}x{self.out_height} "
                 f"rotate={self.rotate} mirror={self.mirror}")
        try:
            self.proc = subprocess.Popen(
                cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=subprocess.PIPE, bufsize=0)
        except OSError as exc:
            raise DecoderError(f"cannot start ffmpeg: {exc}") from exc
        self._reader = threading.Thread(target=self._read_loop, name="decoder-out",
                                        daemon=True)
        self._reader.start()
        self._stderr_thread = threading.Thread(target=self._drain_stderr,
                                               name="decoder-err", daemon=True)
        self._stderr_thread.start()

    def _drain_stderr(self) -> None:
        proc = self.proc
        if proc is None or proc.stderr is None:
            return
        for line in iter(proc.stderr.readline, b""):
            text = line.decode("utf-8", "replace").rstrip()
            if text:
                self._stderr_lines.append(text)

    def _read_loop(self) -> None:
        proc = self.proc
        if proc is None or proc.stdout is None:
            return
        try:
            while not self._stop.is_set():
                frame = _read_exact(proc.stdout, self.frame_bytes)
                if frame is None:
                    break
                self.shm.publish(frame, width=self.out_width, height=self.out_height)
                self.frames += 1
                self.last_frame_at = time.monotonic()
        except Exception as exc:  # noqa: BLE001 - surfaced to the session
            self.error = DecoderError(f"decoder output failed: {exc}")
        finally:
            if not self._stop.is_set():
                tail = " | ".join(list(self._stderr_lines)[-3:])
                if self.error is None:
                    self.error = DecoderError(
                        f"ffmpeg decoder exited unexpectedly: {tail}")
                self.log(str(self.error))

    def feed(self, data: bytes) -> None:
        if self.error is not None:
            raise self.error
        proc = self.proc
        if proc is None or proc.stdin is None:
            raise DecoderError("decoder not running")
        try:
            proc.stdin.write(data)
            proc.stdin.flush()
            self.feeds += 1
        except (BrokenPipeError, OSError) as exc:
            tail = " | ".join(list(self._stderr_lines)[-3:])
            self.error = DecoderError(f"ffmpeg input closed: {exc} {tail}")
            raise self.error from exc

    def close(self) -> None:
        self._stop.set()
        proc = self.proc
        if proc is not None:
            try:
                if proc.stdin:
                    proc.stdin.close()
            except OSError:
                pass
            try:
                proc.terminate()
            except OSError:
                pass
            try:
                proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                try:
                    proc.kill()
                except OSError:
                    pass
                proc.wait(timeout=1)
        if self._reader is not None:
            self._reader.join(timeout=1)
            self._reader = None
        if self._stderr_thread is not None:
            self._stderr_thread.join(timeout=1)
            self._stderr_thread = None
        self.proc = None
