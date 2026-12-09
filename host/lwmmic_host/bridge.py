"""One ADB-forwarded session: handshake, video, microphone and phone speaker."""

from __future__ import annotations

import json
import math
import socket
import threading
import time
from array import array
from typing import Any, Callable

from . import wire
from .audio_shm import AudioShm
from .camera_shm import CameraShm
from .decoder import H264Decoder


class SessionError(RuntimeError):
    pass


def open_connection(port: int, hello: dict[str, Any], timeout: float = 10.0,
                    log: Callable[[str], None] = print) -> tuple[wire.Connection, dict[str, Any]]:
    try:
        sock = socket.create_connection(("127.0.0.1", port), timeout=3.0)
    except OSError as exc:
        raise SessionError(f"cannot connect to device port {port}: {exc}") from exc
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
    conn = wire.Connection(sock)
    try:
        sock.settimeout(timeout)
        conn.send(wire.HELLO, json.dumps(hello).encode("utf-8"))
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                msg = conn.recv()
            except socket.timeout:
                continue
            if msg.type == wire.HELLO_ACK:
                ack = json.loads(msg.payload.decode("utf-8") or "{}")
                log(f"device ready: {ack.get('width')}x{ack.get('height')}@"
                    f"{ack.get('fps')} camera={ack.get('camera')} "
                    f"android={ack.get('sdk')}")
                sock.settimeout(1.0)
                return conn, ack
            if msg.type == wire.ERROR:
                try:
                    detail = json.loads(msg.payload.decode("utf-8"))
                    text = detail.get("message") or detail
                except (ValueError, UnicodeDecodeError):
                    text = msg.payload.decode("utf-8", "replace")
                raise SessionError(f"device rejected session: {text}")
        raise SessionError("timed out waiting for device handshake")
    except Exception:
        conn.close()
        raise


class Session:
    def __init__(self, conn: wire.Connection, ack: dict[str, Any],
                 options: Any, camera_shm: CameraShm, audio_shm: AudioShm,
                 log: Callable[[str], None] = print):
        self.conn = conn
        self.ack = ack
        self.options = options
        self.camera_shm = camera_shm
        self.audio_shm = audio_shm
        self.log = log
        self.stop_event = threading.Event()
        self.error: Exception | None = None
        self.decoder: H264Decoder | None = None
        self.last_rx = time.monotonic()
        self.video_frames = 0
        self.video_bytes = 0
        self.mic_frames = 0
        self.mic_bytes = 0
        self.speaker_frames = 0
        self.speaker_bytes = 0
        self._mic_rms_sum = 0.0
        self._mic_rms_count = 0
        self.device_stats: dict[str, Any] = {}
        self._threads: list[threading.Thread] = []
        self._last_status = 0.0
        self._last_stat_frames = 0
        self._last_stat_bytes = 0
        self._last_keyframe_request = 0.0

    # -- lifecycle ---------------------------------------------------------
    def run(self) -> None:
        self.decoder = H264Decoder(
            self.camera_shm,
            width=int(self.ack.get("width", self.options.width)),
            height=int(self.ack.get("height", self.options.height)),
            fps=int(self.ack.get("fps", self.options.fps)),
            rotate=self.options.rotate,
            mirror=self.options.mirror,
            log=self.log,
        )
        self.decoder.start()
        try:
            self.conn.send(wire.KEYFRAME_REQUEST)
        except OSError:
            pass
        for target, name in ((self._keepalive_loop, "keepalive"),
                             (self._speaker_loop, "speaker")):
            thread = threading.Thread(target=target, name=f"lwmmic-{name}", daemon=True)
            thread.start()
            self._threads.append(thread)
        try:
            self._read_loop()
        finally:
            self._shutdown()
        if self.error is not None:
            raise self.error

    def _shutdown(self) -> None:
        self.stop_event.set()
        self.conn.close()
        if self.decoder is not None:
            self.decoder.close()
            self.decoder = None
        for thread in self._threads:
            if thread is not threading.current_thread():
                thread.join(timeout=1.0)
        self._threads.clear()

    def _fail(self, exc: Exception) -> None:
        if self.error is None:
            self.error = exc
        self.stop_event.set()
        self.conn.close()

    # -- receive path ------------------------------------------------------
    def _read_loop(self) -> None:
        while not self.stop_event.is_set():
            try:
                msg = self.conn.recv()
            except socket.timeout:
                if self.error is not None:
                    return
                if time.monotonic() - self.last_rx > 8.0:
                    self._fail(SessionError("device stopped responding (no data for 8s)"))
                    return
                continue
            except EOFError:
                if not self.stop_event.is_set():
                    self.log("device closed the connection")
                return
            except OSError as exc:
                if not self.stop_event.is_set():
                    self._fail(SessionError(f"socket error: {exc}"))
                return
            self.last_rx = time.monotonic()
            try:
                self._dispatch(msg)
            except SessionError as exc:
                self._fail(exc)
                return
            except Exception as exc:  # noqa: BLE001
                self._fail(SessionError(f"session error: {exc}"))
                return
            self._maybe_report()

    def _dispatch(self, msg: wire.Message) -> None:
        if msg.type == wire.VIDEO:
            self.video_frames += 1
            self.video_bytes += len(msg.payload)
            if self.decoder is not None:
                self.decoder.feed(msg.payload)
        elif msg.type == wire.AUDIO_MIC:
            self.mic_frames += 1
            self.mic_bytes += len(msg.payload)
            samples = array("h")
            samples.frombytes(msg.payload[:len(msg.payload) // 2 * 2])
            for value in samples:
                self._mic_rms_sum += value * value
            self._mic_rms_count += len(samples)
            self.audio_shm.write_mic(msg.payload)
        elif msg.type == wire.STATS:
            try:
                self.device_stats = json.loads(msg.payload.decode("utf-8"))
            except (ValueError, UnicodeDecodeError):
                pass
        elif msg.type == wire.ERROR:
            try:
                detail = json.loads(msg.payload.decode("utf-8"))
                text = detail.get("message") or detail
            except (ValueError, UnicodeDecodeError):
                text = msg.payload.decode("utf-8", "replace")
            raise SessionError(f"device error: {text}")
        elif msg.type == wire.BYE:
            raise SessionError("device ended the session")
        elif msg.type in (wire.PONG, wire.PING):
            if msg.type == wire.PING:
                try:
                    self.conn.send(wire.PONG)
                except OSError:
                    pass
        elif msg.type == wire.HELLO_ACK:
            pass
        else:
            self.log(f"ignoring message type {msg.type}")

    def _maybe_report(self) -> None:
        now = time.monotonic()
        if now - self._last_status < 5.0:
            return
        self._last_status = now
        frames = self.video_frames - self._last_stat_frames
        byte_count = self.video_bytes - self._last_stat_bytes
        self._last_stat_frames = self.video_frames
        self._last_stat_bytes = self.video_bytes
        fps = frames / 5.0
        kbps = byte_count * 8 / 1000.0 / 5.0
        drops = self.device_stats.get("video_dropped", 0) + self.device_stats.get("mic_dropped", 0)
        rms = (math.sqrt(self._mic_rms_sum / self._mic_rms_count)
               if self._mic_rms_count else 0.0)
        self._mic_rms_sum = 0.0
        self._mic_rms_count = 0
        self.log(f"video {fps:4.1f} fps {kbps:6.0f} kbps | mic {self.mic_frames} "
                 f"(rms {rms:5.0f}) | spk {self.speaker_frames} | "
                 f"decoded {self.decoder.frames if self.decoder else 0} | drops {drops} | "
                 f"mic buf {self.audio_shm.mic_buffered_ms():.0f}ms")

    # -- background paths --------------------------------------------------
    def _keepalive_loop(self) -> None:
        while not self.stop_event.wait(1.0):
            try:
                self.conn.send(wire.PING)
            except OSError as exc:
                self._fail(SessionError(f"keepalive failed: {exc}"))
                return
            if self.decoder is not None and self.decoder.error is not None:
                self._fail(self.decoder.error)
                return
            now = time.monotonic()
            if (self.decoder is not None and self.decoder.feeds > 0
                    and now - self.decoder.last_frame_at > 5.0
                    and now - self._last_keyframe_request > 2.0):
                self._last_keyframe_request = now
                self.log("decoder stalled, requesting keyframe")
                try:
                    self.conn.send(wire.KEYFRAME_REQUEST)
                except OSError:
                    pass
            if (self.decoder is not None and self.decoder.feeds > 60
                    and self.decoder.frames == 0
                    and now - self.last_rx < 1.0):
                self._fail(SessionError("video is arriving but ffmpeg cannot decode it"))
                return

    def _speaker_loop(self) -> None:
        while not self.stop_event.wait(0.005):
            # Drain generously: Python timer jitter must never let the HAL ring
            # overflow (the plug-in drops the oldest frames when it does).
            data = self.audio_shm.read_speaker(2048)
            if not data:
                continue
            try:
                self.conn.send(wire.AUDIO_SPEAKER, data)
                self.speaker_frames += len(data) // 4
                self.speaker_bytes += len(data)
            except OSError as exc:
                self._fail(SessionError(f"speaker send failed: {exc}"))
                return
