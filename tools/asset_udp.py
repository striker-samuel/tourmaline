# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Opt-in loopback reference for docs/asset_udp.md. No listener on import."""
from __future__ import annotations

from dataclasses import dataclass, field
import hashlib
import hmac
import secrets
import socket
import threading
import time

from google.protobuf.message import DecodeError
from asset_udp_pb2 import Datagram, Frame

CHUNK = 1024
MAX_PACKET = 1200
MAX_ASSET = 8 * 1024 * 1024
MAX_ACTIVE = 8
REQUEST = b"tourmaline/assets/v1/request\0"
REPLY = b"tourmaline/assets/v1/reply\0"


@dataclass(frozen=True)
class Grant:
    """Delivered privately by the control plane, never serialized onto UDP."""
    transfer_id: bytes
    key: bytes = field(repr=False)
    digest: bytes
    size: int
    upload: bool

    def __post_init__(self):
        if (len(self.transfer_id) != 16 or len(self.key) != 32
                or len(self.digest) != 32 or not 0 <= self.size <= MAX_ASSET):
            raise ValueError("invalid transfer grant")

    @property
    def count(self):
        return max(1, (self.size + CHUNK - 1) // CHUNK)

    def length(self, index):
        return min(CHUNK, self.size - index * CHUNK)


def _encode(grant, role, frame):
    raw = frame.SerializeToString()
    mac = hmac.digest(grant.key, role + grant.transfer_id + raw, "sha256")
    return Datagram(transfer_id=grant.transfer_id, frame=raw, mac=mac).SerializeToString()


def _parse(raw):
    if len(raw) <= MAX_PACKET:
        try:
            return Datagram.FromString(raw)
        except DecodeError:
            pass
    return None


def _verify(grant, role, packet):
    if packet is None or packet.transfer_id != grant.transfer_id:
        return None
    expected = hmac.digest(grant.key, role + grant.transfer_id + packet.frame, "sha256")
    if hmac.compare_digest(packet.mac, expected):
        try:
            return Frame.FromString(packet.frame)
        except DecodeError:
            pass
    return None


@dataclass
class _Transfer:
    grant: Grant
    expires: float
    source: bytes | None
    buffer: bytearray = field(default_factory=bytearray)
    next_index: int = 0
    failed: bool = False

    def respond(self, frame):
        i = frame.index
        g = self.grant
        if i >= g.count:
            return None
        if self.source is not None:
            if frame.get:
                return Frame(index=i, data=self.source[i * CHUNK:(i + 1) * CHUNK])
            return None

        if (not frame.HasField("put") or len(frame.put) != g.length(i)
                or i > self.next_index):
            return None
        if self.failed:
            return Frame(index=i, corrupt=True)
        if i == self.next_index:
            self.buffer.extend(frame.put)
            self.next_index += 1
            if self.next_index == g.count and hashlib.sha256(self.buffer).digest() != g.digest:
                self.failed = True
                self.buffer.clear()
                return Frame(index=i, corrupt=True)
        elif self.buffer[i * CHUNK:(i + 1) * CHUNK] != frame.put:
            return None
        return Frame(index=i, ack=True)


class StagingServer:
    """The host owns authorization, grant-to-session mapping and publication."""

    def __init__(self):
        self._active = {}
        self._lock = threading.Lock()

    def _expire(self):
        now = time.monotonic()
        for key in list(self._active):
            if self._active[key].expires <= now:
                del self._active[key]

    def _issue(self, digest, size, source, ttl):
        if not 0 < ttl <= 300:
            raise ValueError("invalid lifetime")
        grant = Grant(secrets.token_bytes(16), secrets.token_bytes(32), digest,
                      size, source is None)
        with self._lock:
            self._expire()
            if len(self._active) >= MAX_ACTIVE:
                raise BufferError("transfer slots full")
            self._active[grant.transfer_id] = _Transfer(grant, time.monotonic() + ttl, source)
        return grant

    def allow_upload(self, digest, size, ttl=60):
        return self._issue(digest, size, None, ttl)

    def allow_download(self, source: bytes, ttl=60):
        if not isinstance(source, bytes) or len(source) > MAX_ASSET:
            raise ValueError("expected bounded immutable bytes")
        return self._issue(hashlib.sha256(source).digest(), len(source), source, ttl)

    def revoke(self, grant):
        with self._lock:
            self._active.pop(grant.transfer_id, None)

    def staged(self, grant):
        """Return verified bytes only. Retain the slot for final ACK retries."""
        with self._lock:
            self._expire()
            state = self._active.get(grant.transfer_id)
            if (state and state.grant == grant and grant.upload
                    and not state.failed and state.next_index == grant.count):
                return bytes(state.buffer)
        return None

    def handle(self, raw):
        packet = _parse(raw)
        if packet is None:
            return None
        with self._lock:
            self._expire()
            state = self._active.get(packet.transfer_id)
            if state is None:
                return None
            frame = _verify(state.grant, REQUEST, packet)
            if frame is None:
                return None
            reply = state.respond(frame)
            return _encode(state.grant, REPLY, reply) if reply is not None else None

    def serve(self, sock, stop):
        """Run on a dedicated IPv4 UDP socket bound by the caller."""
        if sock.getsockname()[0] != "127.0.0.1":
            raise ValueError("loopback only")
        sock.settimeout(0.1)
        while not stop.is_set():
            try:
                raw, peer = sock.recvfrom(65535)
                reply = self.handle(raw)
                if reply:
                    sock.sendto(reply, peer)
            except TimeoutError:
                with self._lock:
                    self._expire()
            except ConnectionResetError:
                # Windows can report ICMP port unreachable after a client exits.
                continue


def _exchange(sock, grant, request):
    wire = _encode(grant, REQUEST, request)
    for delay in (0.05, 0.1, 0.2, 0.4, 0.8):
        sock.send(wire)
        deadline = time.monotonic() + delay
        while (remaining := deadline - time.monotonic()) > 0:
            sock.settimeout(remaining)
            try:
                reply = _verify(grant, REPLY, _parse(sock.recv(65535)))
            except TimeoutError:
                break
            if reply is None or reply.index != request.index:
                continue
            if grant.upload:
                if reply.corrupt:
                    raise ValueError("upload digest mismatch")
                if reply.ack:
                    return b""
            elif reply.HasField("data") and len(reply.data) == grant.length(reply.index):
                return reply.data
    raise TimeoutError(f"no valid reply for chunk {request.index}")


def transfer(port: int, grant: Grant, source: bytes | None = None) -> bytes | None:
    """Upload source or download verified bytes using a private loopback grant."""
    if grant.upload:
        if (not isinstance(source, bytes) or len(source) != grant.size
                or hashlib.sha256(source).digest() != grant.digest):
            raise ValueError("source does not match grant")
    elif source is not None:
        raise ValueError("download grant cannot upload")
    result = bytearray()
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.connect(("127.0.0.1", port))
        for i in range(grant.count):
            if grant.upload:
                request = Frame(index=i, put=source[i * CHUNK:(i + 1) * CHUNK])
            else:
                request = Frame(index=i, get=True)
            result.extend(_exchange(sock, grant, request))
    if not grant.upload:
        if hashlib.sha256(result).digest() != grant.digest:
            raise ValueError("download digest mismatch")
        return bytes(result)
    return None
