#!/usr/bin/env python3
# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Query or control a running, explicitly enabled Tourmaline Editor over loopback."""
import argparse
import hashlib
from contextlib import contextmanager
import json
import math
import os
import re
import socket
import sys
from urllib.parse import quote, unquote

MAX_CONTACTS = 64
MAX_BRUSH_LINE = 4096
FOOTPRINT_TYPES = ("dab", "erase", "raise", "lower", "flatten", "smooth", "rake")


def name_affinity(client=None, host=None, session=None):
    """Stable display preference only. Send no hostname, secret or raw client label."""
    parts = (
        client if client is not None else os.environ.get("TOURMALINE_EDITOR_CLIENT", "editor_tcp"),
        host if host is not None else socket.gethostname(),
        session if session is not None else os.environ.get("TOURMALINE_EDITOR_SESSION", ""),
    )
    key = "\0".join(part.strip().casefold() for part in parts).encode("utf-8")
    return hashlib.blake2s(key, digest_size=8).hexdigest()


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
        if line.startswith("v2 notes "):
            limit = 1408
        if line.startswith("v2 anim "):
            limit = 896
        if line.startswith("v2 brush ") and " preset " in line:
            limit = 448
        if line.startswith("v2 asset ") and " text " in line:
            limit = 256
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

    @contextmanager
    def work(self, scene, mode="active"):
        """Reserve live input or use the project only. Successful edits persist on error."""
        if mode not in ("active", "background") or not 0 < int(scene) < 2**64:
            raise ValueError("invalid work mode or scene")
        reply = self.request(f"v2 start {int(scene)} {mode}")
        if not reply.startswith("v2 ok "):
            raise ValueError(reply)
        try:
            job = dict(item.split("=", 1) for item in reply.split()[2:])
            if job.get("mode") != mode or job.get("scene") != str(scene):
                raise ValueError("unexpected work session")
            if "name" in job:
                job["name"] = unquote(job["name"])
            yield job
        except BaseException:
            try:
                self._end()
            except (OSError, ValueError):
                pass  # Preserve the original failure.
            raise
        else:
            self._end()

    def _end(self):
        try:
            reply = self.request("v2 end")
            if not reply.startswith("v2 ok ") or "mode=none" not in reply.split():
                raise ValueError(reply)
        except BaseException:
            # Drop the connection if delivery or ownership is uncertain.
            self.__exit__()
            raise

    def authenticate(self, token, *, client=None, host=None, session=None):
        if not token or not re.fullmatch(r"[a-f0-9]{64}", token):
            raise ValueError("set TOURMALINE_EDITOR_TCP_TOKEN to the session key")
        hint = name_affinity(client, host, session)
        if self.request(f"v2 auth {token} {hint}") != "v2 ok authenticated":
            raise PermissionError("actions disabled or authentication failed")


def block(client, scene, mode, lines):
    """Run v2 command bodies sequentially. Abort and release at the first error."""
    with client.work(scene, mode) as job:
        for line in lines:
            command = line.strip()
            if not command or command.startswith("#"):
                continue
            verb = command.split()[0]
            if verb in ("auth", "start", "end", "v1", "v2"):
                raise ValueError("expected a command body without auth or block framing")
            command = command.replace("{scene}", job["scene"]).replace("{project}", job["project"])
            reply = client.request("v2 " + command)
            print(reply, flush=True)
            if not reply.startswith("v2 ok "):
                return 1
            if mode == "active":
                job.update(field.split("=", 1) for field in reply.split()[2:]
                           if field.startswith("scene="))
    return 0


def asset_search(scene, cursor, term):
    """Preserve raw ASCII terms, including literal percent signs, on the original wire verb."""
    if not 0 <= cursor < 2**63:
        raise ValueError("use a nonnegative signed 64-bit asset cursor")
    if (not 1 <= len(term.encode("utf-8")) <= 64
            or any(ord(c) < 32 or ord(c) == 127 or c in "/\\" for c in term)):
        raise ValueError("use 1 to 64 UTF-8 bytes without control characters or path separators")
    label = term if re.fullmatch(r"[!-~]+", term) else "text " + quote(term, safe="")
    return f"v2 asset {scene} {cursor} {label}"


def _queries(client, scene):
    def query(verb, *args):
        reply = client.request(" ".join(map(str, ("v2", verb, scene, *args))))
        if not reply.startswith("v2 ok "):
            raise ValueError(f"{verb} failed with {reply}")
        values = dict(item.split("=", 1) for item in reply.split()[2:])
        if values.pop("scene", None) != str(scene):
            raise ValueError("scene changed during inspection")
        for key in ("name", "kind"):
            if key in values:
                values[key] = unquote(values[key])
        return values

    return query


def inspect_notes(client, scene):
    """Read one revision, following bounded UTF-8 chunks without mixing rows."""
    query = _queries(client, scene)
    result = query("notes")
    revision, total = int(result["rev"]), int(result["total"])
    if not 0 <= total <= 256:
        raise ValueError("invalid note count")
    result["notes"] = []
    for index in range(total):
        parts, offset = [], 0
        while True:
            row = query("notes", "get", revision, index, offset)
            if int(row["rev"]) != revision or int(row["index"]) != index:
                raise ValueError("notes changed during inspection")
            chunk = unquote(row["text"], errors="strict")
            offset += len(chunk.encode("utf-8"))
            next_offset = int(row["next"])
            if not chunk or offset > 384 or next_offset not in (0, offset):
                raise ValueError("invalid note chunk")
            parts.append(chunk)
            if not next_offset:
                result["notes"].append(dict(index=index, kind=row["kind"],
                                            point=list(map(float, row["xyz"].split(","))),
                                            text="".join(parts)))
                break
    if int(query("notes")["rev"]) != revision:
        raise ValueError("notes changed during inspection")
    return result


def inspect_gpu(client, scene):
    """Fetch one retired frame and its valid timestamp pairs in execution order."""
    query = _queries(client, scene)
    result = query("gpu")
    try:
        frame, count = int(result["frame"]), int(result["passes"])
        elapsed = float(result["ms"])
        if not (0 < frame <= int(result["read_at"]) and 0 <= count <= 1024
                and math.isfinite(elapsed) and elapsed > 0):
            raise ValueError("invalid GPU timing snapshot")
        passes = []
        for index in range(count):
            row = query("gpu", frame, index)
            if int(row["frame"]) != frame or int(row["index"]) != index:
                raise ValueError("GPU frame or pass changed during inspection")
            ms = float(row["ms"])
            if not math.isfinite(ms) or ms < 0:
                raise ValueError("invalid GPU pass timing")
            passes.append(dict(index=index, name=row["name"], ms=ms,
                               truncated=row["truncated"] == "1"))
    except KeyError as exc:
        raise ValueError("incomplete GPU timing reply") from exc
    return dict(scene=scene, frame=frame, read_at=int(result["read_at"]),
                view=result.get("view"), profile=result.get("profile"),
                scale=float(result.get("scale", 1)), ms=elapsed, passes=passes)


def inspect_screen(client, scene, node=None, pixels=False):
    """Sample the projected area of a node or the current selection over several frames."""
    query = _queries(client, scene)
    target = () if node is None else (node,)
    view = query("view")
    render = query("render")
    screen = query("screen", *target)
    report = dict(scene=scene, view=view, render=render, screen=screen)
    if "rect" in screen:
        rect = tuple(map(float, screen["rect"].split(",")))
        if len(rect) != 4 or any(not 0 <= v <= 1 for v in rect):
            raise ValueError("invalid projected screen rectangle")
        if rect[0] < rect[2] and rect[1] < rect[3]:
            region = report["region"] = query("region", *rect)
            hits = region["hits"].split(",")
            report["grid"] = [hits[i:i+3] for i in (0, 3, 6)]
            if pixels:
                report["pixels"] = query("pixels", *rect)
    last_screen = query("screen", *target)
    last_render = query("render")
    report["end_frame"] = last_render["frame"]

    def stable(first, last):
        return all(last.get(k) == v for k, v in first.items() if k != "frame")

    report["consistent"] = (
        query("view") == view and stable(render, last_render)
        and stable(screen, last_screen) and screen.get("rect") == last_screen.get("rect")
        and screen["view"] == render["view"] == view["view"]
        and ("region" not in report or report["region"]["view"] == view["view"])
        and ("pixels" not in report or all(report["pixels"][k] == render[k]
                                            for k in ("view", "profile", "terrain", "scale"))))
    return report


def inspect_view(client, scene, u, v, span=.05, pixels=False, neighbors=False, scatter=False,
                 nearby=None, brush=None, pressure=None, textures=False):
    """Collect live queries on one connection. This is a multi-frame report."""
    if not (0 <= u < 1 and 0 <= v < 1 and .001 <= span <= 1):
        raise ValueError("use viewport U and V in [0,1) and a span in [0.001,1]")

    if nearby is not None and not (math.isfinite(nearby) and nearby > 0):
        raise ValueError("use a positive search radius in metres")
    if brush is not None and brush not in FOOTPRINT_TYPES:
        raise ValueError("use a supported footprint type")
    if pressure is not None and (brush is None or not 0 <= pressure <= 1):
        raise ValueError("use --pressure in [0,1] with --brush")
    query = _queries(client, scene)

    def brush_at(x, z):
        force = pressure if pressure is not None else 1.0
        tip = query("brush", "tip")
        data = dict(type=brush, pressure=force, settings=query("brush"), tip=tip,
                    footprint=query("footprint", brush, x, z, force))
        if tip["tool"] == "channels":
            data.update(inputs=query("brush", "inputs"), filters=query("brush", "filters"),
                        cell=query("brush", "test", x, z),
                        operations={k: query("brush", "op", k)["key"]
                                    for k in ("ecotope", "density", "coverage")})
        return data

    view = query("view")
    render = query("render")
    ray = query("ray", u, v)
    half = span * .5
    rect = (max(0, u - half), max(0, v - half), min(1, u + half), min(1, v + half))
    region = query("region", *rect)
    hits = region["hits"].split(",")
    report = dict(scene=scene, uv=[u, v], rect=rect, view=view, render=render, ray=ray,
                  grid=[hits[i:i+3] for i in (0, 3, 6)])

    references = {}
    residency = {}

    def inspect_node(surface):
        index = int(surface.split(":")[1])
        node = query("node", index)
        if textures and str(index) not in residency:
            residency[str(index)] = query("textures", index)
        guid = node["guid"]
        if guid != "none" and guid not in references:
            references[guid] = query("resolve", guid)
        return node

    hit = ray["hit"]
    if hit == "terrain":
        x, _, z = map(float, ray["point"].split(","))
        surface = report["terrain"] = query("terrain", x, z)
        if brush is not None:
            report["brush"] = brush_at(x, z)
        if scatter or nearby is not None:
            report["scatter"] = query("scatter", x, z)
        if nearby is not None:
            report["nearby"] = query("nearby", x, z, nearby)
        report["ecotopes"] = []
        if surface["mix"] != "none":
            for entry in surface["mix"].split(","):
                index, weight = map(int, entry.split(":"))
                row = query("ecotope", index) if index < int(surface["rows"]) else {"index": str(index)}
                report["ecotopes"].append(dict(row, weight=weight))
        report["base_weight"] = max(0, 255 - sum(row["weight"] for row in report["ecotopes"]))
    elif hit != "miss":
        node = report["node"] = inspect_node(hit)
        if node["guid"] != "none":
            report["reference_asset"] = references[node["guid"]]
    if neighbors:
        report["neighbors"] = {key: inspect_node(key) for key in dict.fromkeys(hits)
                               if key not in (hit, "miss", "terrain")}
        report["references"] = references
    if pixels:
        report["pixels"] = query("pixels", *rect)
    # Detect a new view or moving target between queries. Keep the two
    # frame numbers visible even when the sampled settings agree.
    same_scatter = "scatter" not in report or query("scatter", x, z) == report["scatter"]
    same_nearby = "nearby" not in report or query("nearby", x, z, nearby) == report["nearby"]
    same_brush = "brush" not in report or brush_at(x, z) == report["brush"]
    same_terrain = "terrain" not in report or query("terrain", x, z) == report["terrain"]
    same_textures = True
    if textures:
        report["textures"] = residency
        for index, before in residency.items():
            after = query("textures", index)
            if any(after.get(k) != val for k, val in before.items() if k != "frame"):
                same_textures = False
    last_ray = query("ray", u, v)
    last = query("render")
    report["end_frame"] = last["frame"]
    report["consistent"] = (
        query("view") == view and last_ray == ray and same_scatter and same_nearby
        and same_brush and same_terrain and same_textures
        and region["view"] == render["view"] == view["view"]
        and all(last.get(k) == val for k, val in render.items() if k != "frame")
        and (not pixels or all(report["pixels"][k] == render[k]
                               for k in ("view", "profile", "terrain", "scale"))))
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", type=int)
    sub = parser.add_subparsers(dest="command", required=True)
    for name in ("ping", "status", "state", "work"):
        sub.add_parser(name)
    batch = sub.add_parser("block", help="read v2 command bodies from stdin in one session")
    batch.add_argument("scene", type=int)
    batch.add_argument("--mode", choices=("active", "background"), default="active")
    nodes = ("select", "toggle", "range", "node", "textures", "children", "transform", "matrix", "ground", "translate", "rotate", "scale")
    counts = {"offset": 3, "spin": 4, "resize": 1,
              "translate": 3, "rotate": 3, "scale": 3, "ray": 2, "trace": 6, "project": 3,
              "terrain": 2, "canopy": 2, "scatter": 2, "nearby": 3, "region": 4, "markers": 4, "pixels": 4, "box": 4, "marquee": 4}
    for name in (*nodes, "screen", "bounds", "frame", "reference", "prefab", "gizmo", "snap", "offset", "spin", "resize", "group", "parent", "unparent", "clear", "tool", "brush", "stroke", "paint", "undo", "redo", "orient", "view", "game", "render", "memory", "gpu", "notes", "levelpages", "nav", "gallery", "layered", "flags", "ambience", "audio-source", "thumbnail", "rayscene", "preview", "pacing", "asset", "resolve", "workspace", "theme", "layout", "map", "exchange", "resolution", "particle", "effect", "probe", "pages", "panel", "openasset", "openprefab", "clip", "machine", "inspect",
                 "ray", "trace", "project", "terrain", "canopy", "footprint", "scatter", "nearby", "pin", "graph", "knob", "source", "prototype", "wire", "ecotope", "region", "markers", "pixels", "box", "selection", "marquee"):
        cmd = sub.add_parser(name)
        cmd.add_argument("scene", type=int, help="scene generation reported by state")
        if name == "orient":
            cmd.add_argument("target",choices=("scene","prefab","particles"))
            cmd.add_argument("direction",nargs="?",default="status",choices=("status","front","back","left","right","top","bottom","iso","perspective","ortho","toggle"))
        elif name in ("machine", "clip"):
            cmd.add_argument("operation", nargs="*", help=(
                "state NAME | param NAME TYPE | connect FROM TO PARAM [OP VALUE] | move STATE X Y | "
                "transition INDEX | priority INDEX DESTINATION | "
                "reset | tick | stop | set NAME VALUE | refresh | take GUID INDEX | bind STATE GUID CLIP loop|once RATE | unbind STATE | undo | redo"
                if name == "machine" else
                "select INDEX | reload | play | pause | prev | next | prevkey | nextkey | track INDEX | range START END | fit | seek SECONDS | rate FACTOR | loop 0|1 | cue INDEX | add sound/effect NAME | set INDEX sound/effect NAME | remove INDEX | save | discard | prefab 0|1 | follow 0|1 | joint INDEX"))
        elif name == "prefab":
            cmd.add_argument("index", type=int, help="reference index, starting at zero")
            cmd.add_argument("operation", nargs="*", help=(
                "row N | layer L | apply L N|all | revert N|all | variant NAME N|all|empty. "
                "Rows and layers start at 1. Uses an active work block. "
                "Apply and variant require --editor-tcp-project."))
        elif name == "game":
            cmd.add_argument("operation", nargs="*", help=(
                "status | play INSTANCE | replay INSTANCE HEX (1 to 32 bytes) | restart | stop"))
        elif name == "pages":
            cmd.add_argument("operation", nargs="*", help=(
                "plan|start pivot|terrain|pins CASCADE RADIUS solar|fixed ITERATIONS MIB | "
                "pause | resume | refresh | hour H | export. Export also needs --editor-tcp-project."))
        elif name == "probe":
            cmd.add_argument("operation", nargs="*", help="arm | off | camera | place U V | set LIFT RADIUS")
        elif name == "effect":
            cmd.add_argument("operation", nargs="*", help="new | save | copy | reload | discard")
        elif name == "particle":
            cmd.add_argument("operation", nargs="*", help=(
                "node [ID] | link [ID] | param ID PROPERTY [VALUES...] | select ID | add KIND [PEER] | "
                "insert LINK | move ID X Y | connect FROM TO | disconnect LINK | remove ID | undo | redo | "
                "motion ID [continuous|wall|surface|skinned|fracture|FIELD VALUE] | "
                "stage [status ID|solo ID|graph|off|pause|play|step|restart|camera YAW PITCH DISTANCE|pixels]. "
                "Edit the graph using an active block."))
        elif name == "exchange":
            cmd.add_argument("operation", nargs="*", help=(
                "export png|tiff [all] [flip] | review [photoshop] | copy. Requires --editor-tcp-project. "
                "Omit the operation to poll progress."))
        elif name == "resolution":
            cmd.add_argument("operation", nargs="*", help=(
                "grid SAMPLES | spacing METRES | preset full|balanced|half|quarter | saved | copy | assets. "
                "Edits require an active block, copy also requires --editor-tcp-project."))
        elif name == "map":
            cmd.description = "Inspect the World Map. Use an active block to send toolbar actions."
        elif name == "layout":
            cmd.add_argument("mode", nargs="?", choices=("single", "quad", "focus", "panels", "helpers-main", "helpers-all", "light"),
                             help="select the viewport grid or hide/restore the workspace")
        elif name == "panel":
            cmd.add_argument("mode", help="panel key to inspect, use block to show, hide, detach or dock")
        elif name == "theme":
            cmd.add_argument("mode", nargs="?", choices=("graphite", "light", "midnight", "evergreen"),
                             help="select the editor palette or inspect it and the loaded icon count")
        elif name == "workspace":
            cmd.add_argument("mode", nargs="?", choices=("world", "assets", "animation", "graph", "particles"))
        elif name == "select":
            cmd.add_argument("node", metavar="NODE|world",
                             type=lambda value: value if value == "world" else int(value))
        elif name in nodes:
            cmd.add_argument("node", type=int)
        if name in ("box", "selection", "children", "graph"):
            paging = cmd.add_mutually_exclusive_group() if name == "graph" else cmd
            paging.add_argument("--cursor", type=int, default=0, help="previous next value")
            if name == "graph":
                paging.add_argument("--move", nargs=4, metavar=("GRAPH", "NODE", "X", "Y"),
                                    help="set an absolute placement node position on the canvas")
                paging.add_argument("--bundle", nargs=3, metavar=("GRAPH", "NODE", "STEM"),
                                    help="bind an RT world output to a project crown sample bundle")
        if name == "marquee":
            cmd.add_argument("mode", choices=("replace", "add"))
        if name == "canopy":
            cmd.add_argument("--stand", action="store_true", help="inspect the packed species mix and tint")
        if name in counts:
            cmd.add_argument("points", type=float, nargs=counts[name])
        elif name == "prototype":
            cmd.add_argument("graph", type=int, help="active placement graph ID")
            cmd.add_argument("target", type=int, metavar="NODE", help="graph-local Prototypes node")
            cmd.add_argument("row", nargs="*", metavar="ARG",
                             help="add, ROW, ROW remove, or ROW WEIGHT RADIUS")
        elif name == "source":
            cmd.add_argument("graph", type=int, help="active placement graph ID")
            cmd.add_argument("target", type=int, metavar="NODE", help="graph-local Terrain node")
            cmd.add_argument("binding", nargs="?", choices=("scene", "analytic", "group"))
            cmd.add_argument("group", nargs="?", type=int, help="terrain group ID for group binding")
        elif name == "knob":
            cmd.add_argument("graph", type=int, help="active placement graph ID")
            cmd.add_argument("target", type=int, metavar="NODE", help="graph-local node ID")
            cmd.add_argument("name", nargs="?", help="omit to list numeric controls")
            cmd.add_argument("values", nargs="*", type=float, metavar="VALUE",
                             help="omit to read, or set all components in one undo step")
        elif name == "wire":
            cmd.add_argument("graph", type=int, help="active placement graph ID")
            cmd.add_argument("to", type=int, help="destination graph node ID")
            cmd.add_argument("input", help="registered input pin name")
            cmd.add_argument("source", nargs="*", metavar="ARG",
                             help="omit to inspect, use FROM OUTPUT to connect or clear to disconnect")
        elif name == "pin":
            cmd.add_argument("mode", nargs="?", choices=("clear", "pick", "map", "id", "value"))
            cmd.add_argument("points", nargs="*", metavar="ARG",
                             help="pick U V, map X Z PX_PER_M, id HEX32, or value SLOT")
        elif name in ("nav","gallery","layered","flags","ambience","audio-source"):
            cmd.add_argument("operation", nargs="*", help={
                "nav": "open | build | publish | terrain 0|1 | center X Z | include | block | agent HEIGHT RADIUS STEP SLOPE | portal|bridge AX AY AZ BX BY BZ",
                "gallery": "open | page INDEX | pick INDEX | frame | all | place INDEX | close",
                "layered": "BASE_MATERIAL_INDEX NEW_NAME",
                "ambience": "[point|bed GRAPH PROJECT_WAV]",
                "audio-source": "NODE [volume|min_distance|max_distance|play_on_load|spatial VALUE]",
                "flags": "NODE [enabled|static BIT | receive|emit CHANNEL BIT]",
            }[name])
        elif name == "thumbnail":
            cmd.add_argument("operation", nargs="*", help=(
                "show GUID sphere|cube|plane, save GUID sphere|cube|plane, close or omit to inspect"))
        elif name == "levelpages":
            cmd.add_argument("operation", nargs="*", help=(
                "open | close | refresh | selection | service | workspace GUID | compare ATTEMPT | page WS X Z | "
                "placement | select-node WS GUID | position WS REVIEW X Y Z | "
                "commit WS X Z | review-group WS X Z | group-at REVIEW N | commit-group WS REVIEW | "
                "commit-light WS X Z GOAL | commit-group-light WS REVIEW GOAL | "
                "checkout/checkout-light WS X Z REVISION | undo/redo WS | sync WS X Z REVISION | "
                "merge/keep-local/take-incoming/shelve/submit WS ATTEMPT | preview/dismiss WS ID | "
                "shelves WS | next-shelves REVIEW | shelf | shelf-at N | review-shelf REVIEW N | "
                "share-shelf/unshare-shelf REVIEW RECIPIENT | apply-shelf REVIEW | "
                "connect NAME | disconnect | watch WS X Z notify/refresh/ignore | unwatch | "
                "reserve/exclusive WS X Z TTL | renew WS X Z FENCE TTL | release WS X Z FENCE"))
        elif name == "rayscene":
            cmd.add_argument("mode", nargs="?", choices=("inspect", "close", "graph", "rebuild", "rebuild-crowns", "save", "load", "stats", "ground", "rebuild-ground"))
            cmd.add_argument("hit", nargs="?", choices=("lit", "layers", "base", "probe", "diffuse", "metallic", "roughness", "emissive"))
            cmd.add_argument("cell", nargs="?", choices=("off", "auto", "2", "4", "8"))
            cmd.add_argument("openings", nargs="?", type=int)
            cmd.add_argument("radius", nargs="?", type=int, choices=range(33))
        elif name == "gpu":
            cmd.add_argument("--passes", action="store_true",
                             help="retrieve the same frame's individual GPU timers as JSON")
        elif name == "ecotope":
            cmd.add_argument("index", type=int)
        elif name == "brush":
            cmd.add_argument("mode", nargs="?", choices=("radius", "strength", "spacing", "fit", "onion",
                             "layer", "op", "ops", "flow", "hardness", "target", "rows", "inputs", "history", "filters",
                             "elevation", "slope", "test", "pick", "weights", "targets", "presets", "preset", "tip",
                             "pressure", "profile", "alpha", "focus", "orientation", "invert", "gesture",
                             "depth", "reset_tip"))
            cmd.add_argument("value", nargs="?")
            cmd.add_argument("extra", nargs="*", help="op CHANNEL [KEY], ops CHANNEL [CURSOR], rows FIRST [SECOND BLEND], pick X Z, "
                             "weights ECOTOPE DENSITY COVERAGE or targets DENSITY COVERAGE")
        elif name == "tool":
            cmd.add_argument("mode", choices=("select", "sculpt", "scatter", "channels", "probe"))
        elif name == "footprint":
            cmd.add_argument("--type", dest="mode", choices=FOOTPRINT_TYPES, default="dab")
            cmd.add_argument("x", type=float, help="World Map X in metres for a sculpt or World Channels dab")
            cmd.add_argument("z", type=float, help="World Map Z in metres for a sculpt or World Channels dab")
            cmd.add_argument("--pressure", type=float, default=1.0)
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
        elif name == "screen":
            cmd.add_argument("mode", nargs="?", metavar="NODE", help="default to current selection")
            cmd.add_argument("--region", action="store_true", help="include render settings and nine hit tests")
            cmd.add_argument("--pixels", action="store_true", help="also read back RGB statistics for the projected area")
        elif name == "memory":
            cmd.add_argument("mode", nargs="?", choices=("uploads",), help="mapped staging capacity by ring")
        elif name == "bounds":
            cmd.add_argument("mode", nargs="?", metavar="NODE|all",
                             help="node subtree or all mesh instances, default is selection")
        elif name == "frame":
            cmd.add_argument("mode", nargs="?", choices=("all",))
        elif name in ("ground", "snap"):
            cmd.add_argument("mode", choices=("origin", "base", "contact"),
                             help="node origin, bounding box base or static mesh contact")
            cmd.add_argument("--surface", choices=("bed", "field"),
                             help="static near terrain (default) or raw editable heights")
            if name == "snap":
                cmd.add_argument("clearance", nargs="?", type=float,
                                 help="signed vertical offset in metres, defaults to zero")
                cmd.add_argument("--embed", type=float, metavar="PERCENT",
                                 help="lower each anchor by 0 to 100 percent of its own world height")
        elif name == "reference":
            cmd.add_argument("index", type=int, nargs="?")
            cmd.add_argument("mode", nargs="?", choices=("load", "unload", "reload", "import", "open_prefab", "open_beside", "edit_prefab"))
        elif name == "gizmo":
            cmd.add_argument("mode", nargs="?", choices=("mode", "space", "pivot"))
            cmd.add_argument("value", nargs="?")
        elif name == "preview":
            controls = cmd.add_subparsers(dest="mode")
            quality = controls.add_parser("quality")
            quality.add_argument("scale", type=float, choices=(.5, .75, 1))
            quality.add_argument("detail", type=int, choices=(0, 1))
            matcap = controls.add_parser("matcap")
            matcap.add_argument("finish", choices=("clay", "silver", "terracotta"))
            matcap.add_argument("angle", type=float, help="light direction in degrees (-180 to 180)")
            matcap.add_argument("relief", type=float, help="slope exaggeration (0.5 to 4)")
            controls.add_parser("passes")
            shadows = controls.add_parser("shadows")
            shadows.add_argument("mapping", nargs="?", choices=("cascades", "camera", "feedback"))
            shadows.add_argument("page_metres", nargs="?", type=float)
            for key in ("overlay", "matcap_water", "lit"):
                controls.add_parser(key).add_argument("overlay", type=int, choices=(0, 1))
            controls.add_parser("map_layer").add_argument("channel")
            gate = controls.add_parser("pass")
            gate.add_argument("channel")
            gate.add_argument("enabled", type=int, choices=(0, 1))
        elif name == "view":
            cmd.add_argument("mode", nargs="?", choices=("lit", "unlit", "matcap", "meshlets",
                             "cascades", "lods", "colors", "uv0", "uv1", "pom", "baked"))
        elif name in ("resolve", "openasset", "openprefab"):
            cmd.add_argument("guid", help="exact lowercase project asset GUID")
        elif name == "inspect":
            cmd.add_argument("u", type=float)
            cmd.add_argument("v", type=float)
            cmd.add_argument("--span", type=float, default=.05, help="region size in normalized UV")
            cmd.add_argument("--neighbors", action="store_true", help="resolve other mesh hits in the grid")
            cmd.add_argument("--textures", action="store_true",
                             help="include material and streaming mips for inspected mesh hits")
            cmd.add_argument("--brush", nargs="?", const="dab", choices=FOOTPRINT_TYPES,
                             help="predict a single Sculpt or World Channels contact at a terrain hit")
            cmd.add_argument("--pressure", type=float, help="pen pressure for --brush in [0,1], default 1")
            cmd.add_argument("--scatter", action="store_true",
                             help="include the active Scatter preview at a terrain hit")
            cmd.add_argument("--pixels", action="store_true", help="also read back RGB from this crop")
            cmd.add_argument("--nearby", type=float, metavar="METRES",
                             help="include Scatter mask and nearest accepted placement at a terrain hit")
        elif name == "asset":
            cmd.add_argument("term", help="literal term or * for all")
            cmd.add_argument("--cursor", type=int, default=0, help="previous next value")
    args = parser.parse_args()
    if args.command == "children" and not 0 <= args.cursor < 2**32 - 1:
        parser.error("use zero or the last sibling ID from next")
    if args.command in ("box", "selection") and not 0 <= args.cursor < 2**32:
        parser.error("use an unsigned 32-bit node page cursor")
    if args.command == "screen" and args.mode is not None:
        if not re.fullmatch(r"[0-9]{1,10}", args.mode) or int(args.mode) >= 0xffffffff:
            parser.error("screen expects a node ID")
    if args.command == "snap":
        if args.clearance is not None and not -4096 <= args.clearance <= 4096:
            parser.error("snap offset must be between -4096 and 4096 metres")
        if args.embed is not None and not 0 <= args.embed <= 100:
            parser.error("snap embed must be between 0 and 100 percent")
    if args.command == "bounds" and args.mode is not None and args.mode != "all":
        if not re.fullmatch(r"[0-9]{1,10}", args.mode) or int(args.mode) >= 0xffffffff:
            parser.error("bounds expects a node ID or all")
    if args.command == "gizmo" and args.mode:
        allowed = {"mode": ("move", "rotate", "scale", "cycle"), "space": ("world", "local"),
                   "pivot": ("node", "bounds")}[args.mode]
        if args.value not in allowed:
            parser.error(f"gizmo {args.mode} requires one of {', '.join(allowed)}")
    if args.command == "prefab":
        # Wire rows and source layers start at one. Require an explicit
        # selection for every write, including empty variants.
        op = args.operation
        def ordinal(token):
            return bool(re.fullmatch(r"[1-9][0-9]{0,9}", token)) and int(token) < 2**32-1
        def rows(token):
            return token == "all" or ordinal(token)
        if not (0 <= args.index < 2**32-1 and (
                not op or
                len(op) == 2 and op[0] in ("row", "layer") and ordinal(op[1]) or
                len(op) == 2 and op[0] == "revert" and rows(op[1]) or
                len(op) == 3 and op[0] == "apply" and ordinal(op[1]) and rows(op[2]) or
                len(op) == 3 and op[0] == "variant" and re.fullmatch(r"[a-zA-Z0-9_-]{1,64}", op[1])
                and (rows(op[2]) or op[2] == "empty"))):
            parser.error("prefab expects INDEX [row N | layer L | revert N|all | apply L N|all | variant NAME N|all|empty]")
    if args.command == "thumbnail":
        parts = args.operation
        if parts not in ([], ["close"]) and not (
                len(parts) == 3 and parts[0] in ("show", "save") and
                re.fullmatch(r"[a-f0-9]{32}", parts[1]) and parts[2] in ("sphere", "cube", "plane")):
            parser.error("thumbnail expects show|save GUID sphere|cube|plane, close or no arguments")
    if args.command == "game":
        parts = args.operation
        if parts not in ([], ["status"], ["restart"], ["stop"]):
            if (not ((len(parts) == 2 and parts[0] == "play") or
                     (len(parts) == 3 and parts[0] == "replay" and
                      re.fullmatch(r"(?:[a-fA-F0-9]{2}){1,32}", parts[2]))) or
                    not re.fullmatch(r"[1-9][0-9]{0,9}", parts[1]) or int(parts[1]) > 0xffffffff):
                parser.error("game expects play INSTANCE, replay INSTANCE HEX, status, stop or restart")
    if args.command in ("machine", "clip", "particle", "effect", "probe", "pages", "levelpages"):
        if ((args.command == "clip" and args.operation[:1] in (["add"], ["set"]))
                or (args.command == "levelpages" and args.operation[:1] in
                    (["commit-light"], ["commit-group-light"]))) and len(args.operation) >= 3:
            label = args.operation[-1]
            if not label.strip() or any(ord(c) < 32 or ord(c) == 127 for c in label):
                parser.error("expected a non-empty label")
            args.operation[-1] = quote(label, safe="")
            if not re.fullmatch(r"[a-zA-Z0-9_+.%~-]+", args.operation[-1]):
                parser.error("invalid label")
            parts = args.operation[:-1]
        else:
            parts = args.operation
        operators = {"*", "==", "!=", "<", ">", "<=", ">="} if args.command == "machine" else set()
        if any(part not in operators and not re.fullmatch(r"[a-zA-Z0-9_+.-]+", part)
               for part in parts):
            parser.error("expected identifiers, comparison operators or numbers")
    if args.command in ("resolve", "openasset", "openprefab") and not re.fullmatch(r"[0-9a-f]{32}", args.guid):
        parser.error("expected a 32-digit lowercase hexadecimal project GUID")
    if args.command == "asset":
        try:
            search = asset_search(args.scene, args.cursor, args.term)
        except ValueError as exc:
            parser.error(str(exc))
    if args.command == "graph" and not 0 <= args.cursor <= 0xffffffff:
        parser.error("graph cursor must be an unsigned 32-bit node ID")
    if args.command == "graph" and args.bundle:
        graph, node, stem = args.bundle
        if not (re.fullmatch("[0-9]{1,20}", graph) and 0 < int(graph) < 1 << 64
                and re.fullmatch("[0-9]{1,10}", node) and 0 < int(node) < 1 << 32
                and re.fullmatch("[a-zA-Z0-9_]{1,64}", stem)):
            parser.error("expected graph and node IDs and a bundle name without a path or extension")
    if args.command == "graph" and args.move:
        try:
            graph, node = map(int, args.move[:2])
            x, y = map(float, args.move[2:])
        except ValueError:
            parser.error("expected GRAPH NODE X Y for a canvas move")
        if not (0 < graph < 1 << 64 and 0 < node < 1 << 32
                and abs(x) <= 1e6 and abs(y) <= 1e6):
            parser.error("expected positive IDs and canvas coordinates within +/-1000000")
        args.move = (graph, node, x, y)
    if args.command == "prototype":
        if not (0 < args.graph < 1 << 64 and 0 < args.target < 1 << 32):
            parser.error("expected a positive graph and node ID")
        if args.row and args.row != ["add"]:
            if (not re.fullmatch("[0-7]", args.row[0]) or len(args.row) > 3
                    or (len(args.row) == 2 and args.row[1] != "remove")):
                parser.error("expected add, ROW, ROW remove, or ROW WEIGHT RADIUS")
            if len(args.row) == 3:
                try:
                    weight, radius = map(float, args.row[1:])
                except ValueError:
                    parser.error("expected numeric weight and radius")
                if not (0 <= weight <= 100 and .05 <= radius <= 32):
                    parser.error("expected weight 0..100 and radius 0.05..32")
                args.row[1:] = [str(weight), str(radius)]
    if args.command == "source":
        if not (0 < args.graph < 1 << 64 and 0 < args.target < 1 << 32):
            parser.error("expected a positive graph and node ID")
        if ((args.binding == "group") != (args.group is not None)
                or (args.group is not None and not 0 <= args.group < 2147483647)):
            parser.error("expected scene, analytic, or group ID in [0, 2147483646]")
    if args.command == "knob":
        if not (0 < args.graph < 1 << 64 and 0 < args.target < 1 << 32):
            parser.error("expected a positive graph and node ID")
        if args.name is not None and not re.fullmatch("[a-zA-Z0-9_]{1,24}", args.name):
            parser.error("expected a registered control name")
        if len(args.values) > 3 or not all(math.isfinite(v) for v in args.values):
            parser.error("expected up to three finite components")
    if args.command == "wire":
        if not (0 < args.graph < 1 << 64 and 0 < args.to < 1 << 32):
            parser.error("expected a positive graph and destination node ID")
        if not re.fullmatch("[a-zA-Z0-9_]{1,24}", args.input):
            parser.error("expected an input pin name")
        if args.source and args.source != ["clear"]:
            if not (len(args.source) == 2 and re.fullmatch("[0-9]{1,10}", args.source[0])
                    and 0 < int(args.source[0]) < 1 << 32
                    and re.fullmatch("[a-zA-Z0-9_]{1,24}", args.source[1])):
                parser.error("expected FROM OUTPUT or clear")
    if args.command == "pin":
        required = {None: 0, "clear": 0, "pick": 2, "map": 3, "id": 1, "value": 1}
        if len(args.points) != required[args.mode]:
            parser.error("use pin SCENE [clear | pick U V | map X Z PX_PER_M | id HEX32 | value SLOT]")
        if args.mode == "id" and not re.fullmatch("[0-9a-fA-F]{32}", args.points[0]):
            parser.error("expected a 32-digit hexadecimal stable ID")
        if args.mode == "value" and not (re.fullmatch("[0-9]{1,10}", args.points[0])
                                        and int(args.points[0]) < 0xffffffff):
            parser.error("expected a nonnegative graph instruction index below 4294967295")
        if args.mode in ("pick", "map"):
            try:
                args.points = list(map(float, args.points))
            except ValueError:
                parser.error("expected numeric coordinates")
            if not all(map(math.isfinite, args.points)):
                parser.error("expected finite coordinates")
            if args.mode == "pick" and not all(0 <= v < 1 for v in args.points):
                parser.error("expected viewport U and V in [0,1)")
            if args.mode == "map" and not .00001 <= args.points[2] <= 4096:
                parser.error("map zoom must be between 0.00001 and 4096 pixels per metre")
    if args.command == "nearby":
        if not all(map(math.isfinite, args.points)) or args.points[2] <= 0:
            parser.error("nearby expects finite X Z coordinates and a positive radius in metres")
    if args.command == "footprint":
        if not (math.isfinite(args.x) and math.isfinite(args.z)) or not 0 <= args.pressure <= 1:
            parser.error("expected finite map coordinates and pressure in [0,1]")
        args.points = [args.x, args.z, args.pressure]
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
    if args.command == "rayscene" and args.hit:
        if (args.mode != "inspect" or not args.cell or args.openings is None
                or not 0 <= args.openings <= 100):
            parser.error("use rayscene SCENE inspect VIEW CELL OPENINGS (0..100)")
    if args.command == "pacing" and args.mode and (args.limit is None or not 0 <= args.limit <= 1000):
        parser.error("pacing requires both a mode and FPS limit in 0..1000")
    if args.command == "preview" and args.mode == "shadows" and args.mapping:
        if args.page_metres is None or not 8 <= args.page_metres <= 256:
            parser.error("shadows requires a page width in [8,256] metres")
    if args.command == "preview" and args.mode == "matcap":
        if not (-180 <= args.angle <= 180 and .5 <= args.relief <= 4):
            parser.error("MatCap angle must be in [-180,180] and relief in [0.5,4]")
    if args.command == "brush":
        query = args.mode in (None, "inputs", "history", "filters", "tip", "reset_tip")
        if args.mode != "presets" and query != (args.value is None):
            parser.error("brush, inputs, history, filters, tip and reset_tip take no values, presets takes an optional cursor")
    if args.command == "brush" and args.value is not None:
        if args.mode in ("elevation", "slope"):
            if args.value == "off":
                if args.extra:
                    parser.error("off takes no further values")
            else:
                try:
                    values = list(map(float, [args.value, *args.extra]))
                except ValueError:
                    parser.error("expected a numeric brush limit or off")
                if not all(map(math.isfinite, values)):
                    parser.error("brush limits must be finite")
                if args.mode == "slope" and (len(values) != 1 or not 0 <= values[0] <= 90):
                    parser.error("brush slope takes the maximum angle in degrees [0,90]")
                if args.mode == "elevation" and (len(values) != 2 or values[0] > values[1]):
                    parser.error("brush elevation takes ordered LOW HIGH limits in metres")
                args.value, *args.extra = values
        elif args.mode in ("op", "ops"):
            if args.value not in ("ecotope", "density", "coverage") or len(args.extra) > 1:
                parser.error("use ecotope, density or coverage followed by an optional key or cursor")
            if args.extra:
                arg = args.extra[0]
                if args.mode == "op" and not re.fullmatch(r"[a-zA-Z0-9._-]{1,64}", arg):
                    parser.error("operation keys use 1 to 64 ASCII letters, digits, dots, underscores or hyphens")
                if args.mode == "ops" and (not re.fullmatch(r"[0-9]{1,10}", arg) or int(arg) > 4294967295):
                    parser.error("operation cursor must be an unsigned 32-bit integer")
        elif args.mode in ("pick", "test", "weights", "targets"):
            count = 3 if args.mode == "weights" else 2
            try:
                values = [float(v) for v in [args.value, *args.extra]]
            except ValueError:
                parser.error(f"brush {args.mode} requires numeric values")
            if len(values) != count or not all(map(math.isfinite, values)):
                parser.error(f"brush {args.mode} requires {count} finite values")
            if args.mode not in ("pick", "test") and not all(0 <= v <= 1 for v in values):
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
        elif args.mode in ("depth", "orientation", "invert", "focus"):
            try:
                values = [float(v) for v in (args.value, *args.extra)]
            except ValueError:
                parser.error(f"brush {args.mode} requires numeric values")
            if not all(map(math.isfinite, values)):
                parser.error("brush settings must be finite")
            if args.mode == "depth":
                if (len(values) != 2 or not (values[0] == 0 or .01 <= values[0] <= 4096)
                        or abs(values[1]) > 4096):
                    parser.error("brush depth takes half-depth (0 or .01..4096 m) and imbed (-4096..4096 m)")
            elif args.mode == "orientation":
                if len(values) != 2 or args.value not in ("0", "1") or abs(values[1]) > 180:
                    parser.error("brush orientation takes follow (0 or 1) and angle (-180..180 degrees)")
            elif args.mode == "invert":
                if len(values) != 1 or args.value not in ("0", "1"):
                    parser.error("brush invert takes 0 or 1")
            elif len(values) != 1 or abs(values[0]) > .95:
                parser.error("brush focus takes one value in [-.95,.95]")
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
        elif args.mode == "gesture":
            if args.value not in ("freehand", "dot", "drag_dot", "line", "drag_size", "drag_force"):
                parser.error("gesture must be freehand, dot, drag_dot, line, drag_size or drag_force")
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
                if args.command in ("ambience", "audio-source"):
                    op = args.operation
                    if args.command == "ambience" and len(op) == 3 and op[0] in ("point", "bed"):
                        op[-1] = quote(op[-1], safe="/")
                    if any(not re.fullmatch(r"[!-~]+", arg) for arg in op):
                        parser.error("Expected one token per argument")
                    request = " ".join(["v2", args.command, str(args.scene), *op])
                    if len(op) > (1 if args.command == "audio-source" else 0):
                        with client.work(args.scene):
                            reply = client.request(request)
                    else:
                        reply = client.request(request)
                    print(reply)
                    return int(" error " in reply)
                if args.command == "prefab":
                    with client.work(args.scene):
                        reply = client.request(" ".join(["v2", "prefab", str(args.scene),
                                                         str(args.index), *args.operation]))
                    print(reply)
                    return int(" error " in reply)
                if args.command == "block":
                    return block(client, args.scene, args.mode, sys.stdin)
                if args.command == "screen" and (args.region or args.pixels):
                    report = inspect_screen(client, args.scene, args.mode, args.pixels)
                    print(json.dumps(report, indent=2))
                    return 0 if report["consistent"] else 2
                if args.command == "gpu" and args.passes:
                    print(json.dumps(inspect_gpu(client, args.scene), indent=2))
                    return 0
                if args.command == "notes":
                    print(json.dumps(inspect_notes(client, args.scene), indent=2))
                    return 0
                if args.command == "inspect":
                    report = inspect_view(client, args.scene, args.u, args.v, args.span,
                                          args.pixels, args.neighbors, args.scatter, args.nearby,
                                          args.brush, args.pressure, args.textures)
                    print(json.dumps(report, indent=2))
                    return 0 if report["consistent"] else 2
                fields = ["v2", args.command]
                if args.command not in ("state", "work"):
                    fields.append(str(args.scene))
                if args.command == "reference" and args.index is not None:
                    fields.append(str(args.index))
                if hasattr(args, "node"):
                    fields.append(str(args.node))
                if getattr(args, "mode", None):
                    fields.append(args.mode)
                    if args.command == "pacing":
                        fields.append(str(args.limit))
                if args.command == "rayscene" and args.hit:
                    fields.extend((args.hit, args.cell, str(args.openings)))
                    if args.radius is not None:
                        fields.append(str(args.radius))
                if args.command == "snap":
                    if args.clearance is not None or args.embed is not None:
                        fields.append(str(args.clearance or 0.0))
                    if args.embed is not None:
                        fields.append(str(args.embed))
                if args.command in ("ground", "snap") and args.surface:
                    fields.append(args.surface)
                if args.command == "gizmo" and args.mode:
                    fields.append(args.value)
                if args.command == "brush" and args.value is not None:
                    fields.append(str(args.value))
                    fields.extend(map(str, args.extra))
                if args.command == "preview":
                    if args.mode == "shadows" and args.mapping:
                        fields.extend((args.mapping, str(args.page_metres)))
                    elif args.mode == "quality":
                        fields.extend((str(args.scale), str(args.detail)))
                    elif args.mode == "matcap":
                        fields.extend((args.finish, str(args.angle), str(args.relief)))
                    elif args.mode in ("overlay", "lit", "matcap_water"):
                        fields.append(str(args.overlay))
                    elif args.mode == "map_layer":
                        fields.append(args.channel)
                    elif args.mode == "pass":
                        fields.extend((args.channel, str(args.enabled)))
                if args.command == "ecotope":
                    fields.append(str(args.index))
                if args.command == "prototype":
                    fields.extend((str(args.graph), str(args.target), *args.row))
                if args.command == "source":
                    fields.extend((str(args.graph), str(args.target)))
                    if args.binding:
                        fields.append(args.binding)
                    if args.group is not None:
                        fields.append(str(args.group))
                if args.command == "knob":
                    fields.extend((str(args.graph), str(args.target)))
                    if args.name:
                        fields.append(args.name)
                        fields.extend(map(str, args.values))
                if args.command == "wire":
                    fields.extend((str(args.graph), str(args.to), args.input, *args.source))
                if args.command == "graph" and args.bundle:
                    fields.extend(("bundle", *args.bundle))
                elif args.command == "graph" and args.move:
                    fields.extend(("move", *map(str, args.move)))
                elif args.command in ("box", "selection", "children", "graph"):
                    fields.append(str(args.cursor))
                if args.command == "asset":
                    fields = search.split()
                if args.command=="orient":
                    fields.extend((args.target, args.direction))
                elif args.command in ("machine", "clip", "exchange", "resolution", "particle", "effect", "probe", "pages", "game", "levelpages", "nav", "gallery", "layered", "flags", "thumbnail"):
                    fields.extend(args.operation)
                if args.command in ("resolve", "openasset", "openprefab"):
                    fields.append(args.guid)
                if args.command == "canopy" and args.stand:
                    fields.append("stand")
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
