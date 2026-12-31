# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Drive the standalone editor endpoint over real sockets on Windows and Linux."""
import contextlib
import re
import select
import socket
import subprocess
import sys
import time


def closed(sock):
    try:
        assert sock.recv(1) == b""
    except (ConnectionResetError, ConnectionAbortedError):
        pass


def exercise(server, stack):
    address = ("127.0.0.1", int(server.stdout.readline()))

    def command(line):
        server.stdin.write(line + "\n")
        server.stdin.flush()
        assert server.stdout.readline() == "ok\n"

    def peer():
        sock = stack.enter_context(socket.create_connection(address, timeout=3))
        return sock, stack.enter_context(sock.makefile("rb"))

    sock, stream = peer()
    sock.sendall(b"v1 ping\r")
    assert not select.select([sock], [], [], 0.05)[0]
    sock.sendall(b"\nv1 editor.status\n")
    assert stream.readline() == b"v1 ok pong\n"
    assert stream.readline() == b"v1 error not_ready\n"
    command("publish")

    def age():
        sock.sendall(b"v1 editor.status\n")
        match = re.fullmatch(rb"v1 ok sample=1 age_ms=(\d+) tour_dirty=1 selected_nodes=2\n",
                             stream.readline())
        assert match
        return int(match[1])

    first = age()
    time.sleep(0.03)
    assert age() > first
    sock.sendall(b"v1 pi\0ng\nv9 ping\nv1 save\n" + b"v1 ping\n" * 27)
    assert stream.readline() == b"v1 error bad_request\n"
    assert stream.readline() == b"v1 error unsupported_version\n"
    assert stream.readline() == b"v1 error unknown_command\n"
    for _ in range(27):
        assert stream.readline() == b"v1 ok pong\n"

    auth = b"v2 auth " + b"a" * 64 + b"\n"
    affinity = auth.rstrip() + b" 0123456789abcdef\n"
    sock.sendall(b"v2 state\nv2 auth wrong\n" + affinity + b"v2 select 7 11\nv1 ping\n")
    assert stream.readline() == stream.readline() == b"v2 error denied\n"
    assert stream.readline() == b"v2 ok authenticated\n"
    other, reader = peer()
    other.sendall(b"v2 clear 7\n" + affinity + b"v2 state\n")
    assert reader.readline() == b"v2 error denied\n"
    assert reader.readline() == b"v2 ok authenticated\n"
    assert reader.readline() == b"v2 error busy\n"
    for _ in range(50):
        command("step")
        if select.select([sock], [], [], 0.02)[0]:
            break
    assert stream.readline().startswith(b"v2 ok scene=7 selected_nodes=1 primary=11 ")
    assert stream.readline() == b"v1 ok pong\n"

    def action(conn, source, request):
        conn.sendall(b"v2 " + request + b"\n")
        for _ in range(60):
            command("step")
            if select.select([conn], [], [], 0.02)[0]:
                return source.readline()
        raise AssertionError(request)

    active = action(sock, stream, b"start 7")
    assert b"mode=active" in active
    label = re.search(rb" name=([A-Z][a-z]+_[a-z0-9]{4}%20Bot)", active)[1]
    assert b"name=" + label in action(sock, stream, b"work")
    assert action(other, reader, b"clear 7") == b"v2 error locked\n"
    assert action(other, reader, b"end") == b"v2 error no_work\n"
    assert action(sock, stream, b"start 7") == b"v2 error already_started\n"
    background = action(other, reader, b"start 7 background")
    assert b"mode=background" in background
    guest = re.search(rb" name=([A-Z][a-z]+_[a-z0-9]{4}%20Bot)", background)[1]
    owner = action(other, reader, b"work")
    assert guest.split(b"_")[0] != label.split(b"_")[0]
    assert guest != label and b"owner_name=" + label in owner and b"name=" + guest in owner
    assert action(other, reader, b"clear 7") == b"v2 error background_only\n"
    assert b"scene=7" in action(other, reader, b"asset 2 0 *")
    assert b"scene=7" in action(other, reader, b"anim 2 " + b"a"*32 + b" 0")
    assert b"mode=none" in action(other, reader, b"end")
    assert b"mode=none" in action(sock, stream, b"end")
    assert b"mode=active" in action(other, reader, b"start 7 active")
    other.sendall(b"v2 clear 7\n")
    time.sleep(.04)
    command("interrupt")
    assert reader.readline() == b"v2 error work_lost\n"
    assert action(other, reader, b"clear 7") == b"v2 error work_lost\n"
    assert b"mode=active" in action(sock, stream, b"start 7")
    assert b"mode=none" in action(sock, stream, b"end")

    # Reauthentication cannot rename the live connection.
    sock.sendall(auth.rstrip() + b" 0123456789abcdee\n")
    assert stream.readline() == b"v2 ok authenticated\n"
    assert b"name=" + label in action(sock, stream, b"work")

    partial, _ = peer()
    partial.sendall(b"v1 pi")
    slow, lines = peer()
    slow.sendall(b"v1 ping\n")
    assert lines.readline() == b"v1 ok pong\n"
    excess, _ = peer()
    closed(excess)
    other.sendall(b"x" * 129)
    closed(other)
    replacement, repl = peer()
    replacement.sendall(auth.rstrip() + b" bad\n" + affinity)
    assert repl.readline() == b"v2 error denied\n"
    assert repl.readline() == b"v2 ok authenticated\n"
    next_label = re.search(rb" name=([A-Z][a-z]+_[a-z0-9]{4}%20Bot)", action(replacement, repl, b"work"))[1]
    assert next_label != guest and next_label.split(b"_")[0] == guest.split(b"_")[0]
    replacement.sendall(b"v1 ping\n")
    assert repl.readline() == b"v1 ok pong\n"

    # Let the worker hit backpressure while a different connection stays live.
    slow.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
    slow.setblocking(False)
    batch = b"v1 editor.status\n" * 512
    for _ in range(256):
        try:
            slow.send(batch)
        except BlockingIOError:
            break
    for _ in range(24):
        sock.sendall(b"v1 ping\n")
        assert stream.readline() == b"v1 ok pong\n"
    server.stdin.write("stop\n")
    server.stdin.flush()
    assert server.wait(timeout=3) == 0
    closed(sock)
    closed(partial)
    with socket.socket() as test:
        test.settimeout(2)
        assert test.connect_ex(address) != 0


if __name__ == "__main__":
    with subprocess.Popen([sys.argv[1], "--serve"], stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, text=True) as server:
        try:
            with contextlib.ExitStack() as stack:
                exercise(server, stack)
        finally:
            if server.poll() is None:
                server.kill()
    print("PASS loopback, framing, authentication, backpressure, shutdown")
