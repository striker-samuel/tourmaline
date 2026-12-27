#!/usr/bin/env python3
# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Query or control a running, explicitly enabled Tourmaline Editor over loopback."""
import argparse
import math
import os
import re
import socket
import sys
from urllib.parse import quote

MAX_CONTACTS = 64
MAX_BRUSH_LINE = 4096


class Client:
    """One local session. An interrupted edit is never automatically retried."""

    def __init__(self, port, timeout=7):
        if not 1 <= port <= 65535:
            raise ValueError("use the bound port from the editor launch")
        self.socket = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        self.stream = self.socket.makefile("rb")

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.stream.close()
        self.socket.close()

    def request(self, line):
        limit = MAX_BRUSH_LINE if line.startswith(("v2 paint ", "v2 stroke ")) else 128
        if line.startswith("v2 brush ") and " preset " in line:
            limit = 448
        if len(line) > limit or not re.fullmatch(r"[ -~]+", line):
            raise ValueError(f"expected one printable ASCII request of up to {limit} bytes")
        self.socket.sendall(line.encode("ascii") + b"\n")
        data = self.stream.readline(257)
        if len(data) > 256 or not data.endswith(b"\n"):
            raise OSError("missing or oversized editor reply")
        reply = data[:-1].decode("ascii")
        if not reply.startswith((line[:2] + " ok ", "v1 error ", "v2 error ")):
            raise OSError("unexpected editor reply")
        return reply

    def authenticate(self, token):
        if not token or not re.fullmatch(r"[a-f0-9]{64}", token):
            raise ValueError("set TOURMALINE_EDITOR_TCP_TOKEN to the session key")
        if self.request("v2 auth " + token) != "v2 ok authenticated":
            raise PermissionError("actions disabled or authentication failed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", type=int)
    sub = parser.add_subparsers(dest="command", required=True)
    for name in ("ping", "status", "state"):
        sub.add_parser(name)
    nodes = ("select", "toggle", "range", "node", "transform", "translate", "rotate", "scale")
    counts = {"translate": 3, "rotate": 3, "scale": 3, "ray": 2, "trace": 6, "project": 3,
              "terrain": 2, "scatter": 2, "region": 4, "pixels": 4, "box": 4, "marquee": 4}
    for name in (*nodes, "clear", "tool", "brush", "stroke", "paint", "undo", "redo", "view", "render", "preview", "pacing", "asset",
                 "ray", "trace", "project", "terrain", "scatter", "ecotope", "region", "pixels", "box", "marquee"):
        cmd = sub.add_parser(name)
        cmd.add_argument("scene", type=int, help="scene generation reported by state")
        if name in nodes:
            cmd.add_argument("node", type=int)
        if name == "box":
            cmd.add_argument("--cursor", type=int, default=0, help="previous next value")
        if name == "marquee":
            cmd.add_argument("mode", choices=("replace", "add"))
        if name in counts:
            cmd.add_argument("points", type=float, nargs=counts[name])
        elif name == "ecotope":
            cmd.add_argument("index", type=int)
        elif name == "brush":
            cmd.add_argument("mode", nargs="?", choices=("radius", "strength", "spacing", "fit",
                             "layer", "flow", "hardness", "target", "rows", "inputs", "history",
                             "pick", "weights", "targets", "presets", "preset", "tip",
                             "pressure", "profile", "alpha"))
            cmd.add_argument("value", nargs="?")
            cmd.add_argument("extra", nargs="*", help="rows FIRST [SECOND BLEND], pick X Z, "
                             "weights ECOTOPE DENSITY COVERAGE or targets DENSITY COVERAGE")
        elif name == "tool":
            cmd.add_argument("mode", choices=("select", "sculpt", "scatter", "channels"))
        elif name in ("stroke", "paint"):
            cmd.add_argument("--type", dest="mode", choices=("line", "dab", "erase", "raise",
                             "lower", "flatten", "smooth", "rake"), default="line")
            cmd.add_argument("--path", action="store_true",
                             help=f"supply X Y PRESSURE triples, up to {MAX_CONTACTS} per gesture")
            cmd.add_argument("points", type=float, nargs="+",
                             help="start and end in normalized viewport UV or map XZ metres")
        elif name in ("undo", "redo"):
            cmd.add_argument("mode", nargs="?", choices=("focus", "tour", "scatter", "channels"))
        elif name == "pacing":
            cmd.add_argument("mode", nargs="?", choices=("fifo", "mailbox", "immediate", "relaxed"))
            cmd.add_argument("limit", nargs="?", type=int, help="interactive FPS cap in 0..1000 (0 disables)")
        elif name == "preview":
            controls = cmd.add_subparsers(dest="mode")
            quality = controls.add_parser("quality")
            quality.add_argument("scale", type=float, choices=(.5, .75, 1))
            quality.add_argument("detail", type=int, choices=(0, 1))
            matcap = controls.add_parser("matcap")
            matcap.add_argument("finish", choices=("clay", "silver", "terracotta"))
            matcap.add_argument("angle", type=float, help="light direction in degrees (-180 to 180)")
            matcap.add_argument("relief", type=float, help="slope exaggeration (0.5 to 4)")
            controls.add_parser("overlay").add_argument("overlay", type=int, choices=(0, 1))
        elif name == "view":
            cmd.add_argument("mode", nargs="?", choices=("lit", "unlit", "matcap", "meshlets",
                             "cascades", "lods", "colors", "uv0", "uv1", "pom", "baked"))
        elif name == "asset":
            cmd.add_argument("term", help="literal term or * for all")
            cmd.add_argument("--cursor", type=int, default=0, help="previous next value")
    args = parser.parse_args()
    if args.command in ("stroke", "paint"):
        step = 3 if args.path else 2
        count, partial = divmod(len(args.points), step)
        limit = MAX_CONTACTS if args.path else 2
        valid_count = count == 1 if args.mode == "dab" else 2 <= count <= limit
        if partial or not valid_count:
            parser.error(f"use one point for a dab, two for a line or 2..{MAX_CONTACTS} triples with --path")
        if not all(map(math.isfinite, args.points)):
            parser.error("expected finite coordinates and pressures")
        if args.command == "stroke" and any(not 0 <= v < 1 for i, v in enumerate(args.points)
                                           if i % step < 2):
            parser.error("viewport coordinates must be in [0,1)")
        if args.path:
            if any(not 0 <= v <= 1 for v in args.points[2::3]):
                parser.error("pressure must be in [0,1]")
            # Keep each gesture in one frame. Do not silently split its undo entry.
            args.points = ["path"] + [
                ",".join(str(v).removesuffix(".0") for v in args.points[i:i+3])
                for i in range(0, len(args.points), 3)]
        gesture = " ".join(["v2", args.command, str(args.scene), args.mode, *map(str, args.points)])
        if len(gesture) > MAX_BRUSH_LINE:
            parser.error(f"gesture exceeds {MAX_BRUSH_LINE} bytes, use fewer points or shorter coordinates")
    if args.command == "pacing" and args.mode and (args.limit is None or not 0 <= args.limit <= 1000):
        parser.error("pacing requires both a mode and FPS limit in 0..1000")
    if args.command == "preview" and args.mode == "matcap":
        if not (-180 <= args.angle <= 180 and .5 <= args.relief <= 4):
            parser.error("MatCap angle must be in [-180,180] and relief in [0.5,4]")
    if args.command == "brush":
        query = args.mode in (None, "inputs", "history", "tip")
        if args.mode != "presets" and query != (args.value is None):
            parser.error("brush, inputs, history and tip take no values, presets takes an optional cursor")
    if args.command == "brush" and args.value is not None:
        if args.mode in ("pick", "weights", "targets"):
            count = 3 if args.mode == "weights" else 2
            try:
                values = [float(v) for v in [args.value, *args.extra]]
            except ValueError:
                parser.error(f"brush {args.mode} requires numeric values")
            if len(values) != count or not all(map(math.isfinite, values)):
                parser.error(f"brush {args.mode} requires {count} finite values")
            if args.mode != "pick" and not all(0 <= v <= 1 for v in values):
                parser.error("each weight or target must be in [0,1]")
            if args.mode == "weights" and not any(values):
                parser.error("at least one weight must be nonzero")
            args.value, *args.extra = values
        elif args.mode == "rows":
            if len(args.extra) not in (0, 2):
                parser.error("brush rows takes FIRST or FIRST SECOND WEIGHT")
            try:
                args.value = int(args.value)
                if args.extra:
                    args.extra = [int(args.extra[0]), float(args.extra[1])]
            except ValueError:
                parser.error("brush rows requires integer row indices and a numeric weight")
            if args.value < 0 or (args.extra and (args.extra[0] < 0 or not 0 <= args.extra[1] <= 1)):
                parser.error("indices must be nonnegative and weight must be in [0,1]")
        elif args.mode == "pressure":
            if len(args.extra) != 1 or any(v not in ("0", "1") for v in (args.value, *args.extra)):
                parser.error("brush pressure takes STRENGTH RADIUS, each 0 or 1")
        elif args.extra:
            parser.error(f"brush {args.mode} requires one value")
        elif args.mode == "presets":
            if not re.fullmatch(r"[0-9]{1,10}", args.value) or int(args.value) > 4294967295:
                parser.error("brush presets takes an optional unsigned 32-bit cursor")
        elif args.mode == "preset":
            if not 1 <= len(args.value.encode("utf-8")) <= 127 or any(ord(c) < 32 or ord(c) == 127 for c in args.value):
                parser.error("use a preset name of 1 to 127 UTF-8 bytes without control characters")
            args.value = quote(args.value, safe="")
        elif args.mode == "profile":
            if args.value not in ("smooth", "bell", "plateau", "crease", "linear"):
                parser.error("profile must be smooth, bell, plateau, crease or linear")
        elif args.mode == "alpha":
            if args.value not in ("off", "square", "chisel"):
                parser.error("alpha must be off, square or chisel")
        elif args.mode == "layer":
            if args.value not in ("ecotope", "density", "coverage"):
                parser.error("layer must be ecotope, density or coverage")
        else:
            try:
                args.value = float(args.value)
            except ValueError:
                parser.error("brush setting requires a number")
    try:
        with Client(args.port) as client:
            if args.command in ("ping", "status"):
                reply = client.request("v1 ping" if args.command == "ping" else "v1 editor.status")
            else:
                client.authenticate(os.getenv("TOURMALINE_EDITOR_TCP_TOKEN"))
                fields = ["v2", args.command]
                if args.command != "state":
                    fields.append(str(args.scene))
                if hasattr(args, "node"):
                    fields.append(str(args.node))
                if getattr(args, "mode", None):
                    fields.append(args.mode)
                    if args.command == "pacing":
                        fields.append(str(args.limit))
                if args.command == "brush" and args.value is not None:
                    fields.append(str(args.value))
                    fields.extend(map(str, args.extra))
                if args.command == "preview":
                    if args.mode == "quality":
                        fields.extend((str(args.scale), str(args.detail)))
                    elif args.mode == "matcap":
                        fields.extend((args.finish, str(args.angle), str(args.relief)))
                    elif args.mode == "overlay":
                        fields.append(str(args.overlay))
                if args.command == "ecotope":
                    fields.append(str(args.index))
                if args.command == "box":
                    fields.append(str(args.cursor))
                if args.command == "asset":
                    if not re.fullmatch(r"[!-~]{1,64}", args.term):
                        parser.error("use a single ASCII search token")
                    fields.extend((str(args.cursor), args.term))
                if hasattr(args, "points"):
                    fields.extend(map(str, args.points))
                reply = client.request(" ".join(fields))
            print(reply)
            return int(" error " in reply)
    except (OSError, ValueError) as exc:
        print(f"editor_tcp: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
