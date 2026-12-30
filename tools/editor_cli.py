# SPDX-License-Identifier: MIT
"""Headless .tour overlay editing. See docs/editor_cli.md."""
import argparse
import hmac
import ipaddress
import json
import math
import os
from pathlib import Path
import re
import secrets
import socket
import ssl
import stat
import subprocess
import sys
import tempfile

LIMIT = 65536
TOKEN = "TOURMALINE_EDITOR_CLI_TOKEN"


def edit(request):
    node = request.get("node")
    if "uuid" in request:
        uid = request["uuid"]
        if "node" in request or not isinstance(uid, str) or not re.fullmatch("[0-9a-fA-F]{32}", uid):
            raise ValueError("expected a 32-digit hexadecimal uuid instead of a node index")
        # A logical-only target must never fall back to another numeric slot.
        target = f"-uuid {uid}"
    elif type(node) is int and 0 <= node < 0xffffffff:
        target = f"-n {node}"
    else:
        raise ValueError("expected a node index or uuid")
    op = request["op"]
    value = request.get("value")
    if op == "rename":
        if (not isinstance(value, str) or not value.strip() or len(value) > 256
                or not value.isprintable() or value.startswith("-") or ";" in value
                or "/" in value):
            raise ValueError("invalid name")
        return f'rename {target} {json.dumps(value, ensure_ascii=False)};'
    if (not isinstance(value, list) or len(value) != 3
            or not all(type(v) in (float, int) and abs(v) <= 3.4e38 for v in value)):
        raise ValueError("expected three finite float coordinates")
    values = " ".join(str(v) for v in value)
    return f'setAttr {target} -at {op} -type "double3" -t {values};'


class Session:
    def __init__(self, path, write=False, validator=None):
        if path.is_symlink() or not path.is_file():
            raise ValueError("expected a regular file")
        self.path = path
        self.write = write
        self.validator = validator
        self.original = path.read_bytes()
        self.original.decode("utf-8")
        self.lines = self.original.splitlines()
        self.pending = []
        self.redo = []

    def candidate(self):
        if not self.pending:
            return self.original
        # Follow the last complete line, even when the file lacks a final LF.
        last = self.original.rfind(b"\n")
        eol = b"\r\n" if last > 0 and self.original[last-1] == 13 else b"\n"
        separator = b"" if not self.original or self.original.endswith(b"\n") else eol
        return self.original + separator + b"".join(s.encode() + eol for s in self.pending)

    def validate(self):
        if not self.validator:
            raise ValueError("no native validator configured")
        result = subprocess.run([self.validator], input=self.candidate(), timeout=30,
                                stdout=subprocess.DEVNULL, check=False,
                                env={k: v for k, v in os.environ.items() if k != TOKEN})
        if result.returncode:
            raise ValueError("native validation failed")

    def save(self):
        if not self.write:
            raise ValueError("read-only session")
        if not self.pending:
            raise ValueError("no pending edits")
        if self.validator:
            self.validate()
        data = self.candidate()
        out = tempfile.NamedTemporaryFile(dir=self.path.parent, delete=False)
        temp = Path(out.name)
        try:
            with out:
                out.write(data)
                out.flush()
                os.fsync(out.fileno())
            if (self.path.is_symlink() or not self.path.is_file()
                    or self.path.read_bytes() != self.original):
                raise ValueError("scene changed on disk")
            mode = self.path.stat().st_mode
            if not mode & (stat.S_IWUSR | stat.S_IWGRP | stat.S_IWOTH):
                raise ValueError("scene is read-only on disk")
            temp.chmod(stat.S_IMODE(mode))
            os.replace(temp, self.path)
        finally:
            temp.unlink(missing_ok=True)
        self.original = data
        self.lines = data.splitlines()
        self.pending.clear()
        self.redo.clear()

    def run(self, req):
        if not isinstance(req, dict):
            raise ValueError("expected an object")
        op = req.get("op")
        if op in ("rename", "translate", "rotate", "scale"):
            if len(self.pending) >= 4096:
                raise ValueError("save or undo before editing further")
            self.pending.append(edit(req))
            self.redo.clear()
        elif op == "undo" and self.pending:
            self.redo.append(self.pending.pop())
        elif op == "redo" and self.redo:
            self.pending.append(self.redo.pop())
        elif op == "save":
            self.save()
        elif op == "validate":
            self.validate()
        elif op == "line":
            index = req.get("index")
            if type(index) is not int or not 0 <= index < len(self.lines) + len(self.pending):
                raise ValueError("line out of range")
            if index < len(self.lines):
                return {"line": self.lines[index].decode()}
            return {"line": self.pending[index - len(self.lines)]}
        elif op != "status":
            raise ValueError("unknown or unavailable operation")
        return {"lines": len(self.lines), "pending": len(self.pending),
                "redo": len(self.redo), "write": self.write, "validator": bool(self.validator)}


def send(stream, obj):
    data = json.dumps(obj, separators=(",", ":")).encode() + b"\n"
    if len(data) > LIMIT:
        raise ValueError("response too large")
    stream.write(data)
    stream.flush()


def read(stream):
    line = stream.readline(LIMIT + 1)
    if len(line) > LIMIT:
        raise ValueError("message too large")
    return line


def process(session, source, sink, *, framed=False):
    while line := read(source):
        try:
            if framed and not line.endswith(b"\n"):
                raise ValueError("incomplete request")
            result = session.run(json.loads(line.decode()))
            send(sink, {"ok": True, **result})
        except (ValueError, RecursionError) as exc:
            send(sink, {"ok": False, "error": str(exc) if type(exc) is ValueError
                        else "invalid JSON or encoding"})
            return 1
        except (OSError, subprocess.TimeoutExpired):
            send(sink, {"ok": False, "error": "scene or validator I/O failed"})
            return 1
    return 0


def token():
    value = os.environ.get(TOKEN, "")
    if not re.fullmatch("[0-9a-f]{64}", value):
        raise ValueError(f"set {TOKEN} to 64 lowercase hex characters")
    return value


def serve(args):
    secret = token().encode()
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(args.cert, args.key)
    ip = ipaddress.ip_address(args.bind)
    family = socket.AF_INET6 if ip.version == 6 else socket.AF_INET
    with socket.create_server((str(ip), args.port), family=family) as server:
        print(json.dumps({"bind": str(ip), "port": server.getsockname()[1]}), flush=True)
        while True:
            conn, _ = server.accept()
            with conn:
                conn.settimeout(5)
                try:
                    with context.wrap_socket(conn, server_side=True) as tls, tls.makefile("rwb") as stream:
                        if not hmac.compare_digest(stream.readline(66), secret + b"\n"):
                            send(stream, {"ok": False, "error": "authentication failed"})
                            continue
                        tls.settimeout(60)
                        session = Session(args.scene, args.write, args.validator)
                        send(stream, {"ok": True, "protocol": 1})
                        process(session, stream, stream, framed=True)
                except (OSError, ValueError):
                    print("connection or scene error", file=sys.stderr)


def connect(args):
    secret = token()
    context = ssl.create_default_context(cafile=args.ca)
    with socket.create_connection((args.host, args.port), timeout=args.timeout) as conn:
        with context.wrap_socket(conn, server_hostname=args.host) as tls, tls.makefile("rwb") as stream:
            stream.write(secret.encode() + b"\n")
            stream.flush()
            if json.loads(read(stream)) != {"ok": True, "protocol": 1}:
                raise ValueError("authentication or protocol error")
            while line := read(sys.stdin.buffer):
                stream.write(line.rstrip(b"\n") + b"\n")
                stream.flush()
                response = json.loads(read(stream))
                send(sys.stdout.buffer, response)
                if not response["ok"]:
                    return 1
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest="mode", required=True)
    modes.add_parser("token", help="generate a secret")
    local = modes.add_parser("local", help="edit a local overlay over JSON Lines")
    server = modes.add_parser("serve", help="serve one overlay over TLS")
    for mode in (local, server):
        mode.add_argument("scene", type=Path)
        mode.add_argument("--write", action="store_true", help="allow explicit saves")
        mode.add_argument("--validator", help="path to EditorValidate executable")
    server.add_argument("--bind", default="127.0.0.1")
    server.add_argument("--port", type=int, default=0)
    server.add_argument("--cert", required=True)
    server.add_argument("--key", required=True)
    client = modes.add_parser("connect", help="forward JSON Lines over verified TLS")
    client.add_argument("host")
    client.add_argument("port", type=int)
    client.add_argument("--ca", help="trusted CA or self-signed certificate")
    client.add_argument("--timeout", type=float, default=45)
    args = parser.parse_args()
    if args.mode == "token":
        print(secrets.token_hex(32))
        return 0
    if args.mode == "connect":
        if not math.isfinite(args.timeout) or args.timeout <= 0:
            parser.error("timeout must be positive and finite")
        return connect(args)
    if args.scene.suffix.lower() != ".tour" or not args.scene.is_file() or args.scene.is_symlink():
        parser.error("expected a regular .tour file")
    if args.mode == "serve":
        return serve(args)
    return process(Session(args.scene, args.write, args.validator), sys.stdin.buffer, sys.stdout.buffer)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (ValueError, OverflowError, OSError) as exc:
        sys.exit(str(exc))
    except KeyboardInterrupt:
        sys.exit(130)
