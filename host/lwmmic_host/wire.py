"""Host side of the LWMMIC wire protocol (must match android/.../Wire.java)."""

from __future__ import annotations

import socket
import struct
import threading
from typing import NamedTuple

MAGIC = 0x4C574D4D  # "LWMM"
VERSION = 1
HEADER = struct.Struct(">IBBHIIq")  # magic, ver, type, flags, len, seq, pts_us
HEADER_SIZE = 24
MAX_PAYLOAD = 8 * 1024 * 1024

HELLO = 1
HELLO_ACK = 2
VIDEO = 3
AUDIO_MIC = 4
AUDIO_SPEAKER = 5
PING = 6
PONG = 7
KEYFRAME_REQUEST = 8
STATS = 9
BYE = 10
ERROR = 11

FLAG_KEYFRAME = 1


class Message(NamedTuple):
    type: int
    flags: int
    seq: int
    pts_us: int
    payload: bytes


class ProtocolError(Exception):
    pass


def recv_exact(sock: socket.socket, size: int) -> bytes:
    chunks = bytearray(size)
    view = memoryview(chunks)
    offset = 0
    while offset < size:
        got = sock.recv_into(view[offset:], size - offset)
        if got == 0:
            raise EOFError("device closed the connection")
        offset += got
    return bytes(chunks)


class Connection:
    """Thread-safe framed message writer + single-reader receiver."""

    def __init__(self, sock: socket.socket):
        self.sock = sock
        self._send_lock = threading.Lock()
        self._seq = 1
        self.bytes_sent = 0
        self.bytes_received = 0

    def send(self, msg_type: int, payload: bytes = b"", flags: int = 0,
             pts_us: int = 0) -> None:
        if len(payload) > MAX_PAYLOAD:
            raise ProtocolError(f"payload too large: {len(payload)}")
        with self._send_lock:
            seq = self._seq
            self._seq += 1
            packet = HEADER.pack(MAGIC, VERSION, msg_type, flags, len(payload),
                                 seq, pts_us) + payload
            self.sock.sendall(packet)
            self.bytes_sent += len(packet)

    def recv(self) -> Message:
        header = recv_exact(self.sock, HEADER_SIZE)
        magic, version, msg_type, flags, length, seq, pts_us = HEADER.unpack(header)
        if magic != MAGIC:
            raise ProtocolError(f"bad magic 0x{magic:08x}")
        if version != VERSION:
            raise ProtocolError(f"unsupported protocol version {version}")
        if length > MAX_PAYLOAD:
            raise ProtocolError(f"payload too large: {length}")
        payload = recv_exact(self.sock, length) if length else b""
        self.bytes_received += HEADER_SIZE + length
        return Message(msg_type, flags, seq, pts_us, payload)

    def close(self) -> None:
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        try:
            self.sock.close()
        except OSError:
            pass
