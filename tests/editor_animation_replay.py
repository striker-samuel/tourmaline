#!/usr/bin/env python3
# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Run the hidden, no-scene animation editor on an isolated project (requires GPU)."""
import math
import os
from pathlib import Path
import re
import secrets
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from editor_tcp import Client


def fixture(root):
    content = root / "content"
    content.mkdir(parents=True)
    (root / "project.tourproj").write_text(
        "name=AnimationLab\nguid=" + "c" * 32 + "\nversion=2\n", encoding="utf-8")
    (content / "hero.anim").write_text(
        'clip -name "Stand" -duration 1 -fps 24;\n'
        'cue 0.1 effect "breath";\n'
        'track -joint 1 -name "arm" -attr translate -interp linear;\n'
        '  0.000 0 0 0;\n  1.000 0 1 0;\n'
        'clip -name "Stride" -duration 2 -fps 30;\n'
        'cue 0.5 sound "step left";\ncue 1.5 effect "dust";\n'
        'track -joint 1 -name "arm" -attr translate -interp linear;\n'
        '  0.000 0 0 0;\n  2.000 1 0 0;\n', encoding="utf-8")
    (content / "hero.statemachine").write_text(
        "statemachine 1\nstate idle\nstate run\nentry idle\n"
        "param start trigger\nparam stop trigger\n"
        "transition idle run start fired\ntransition run idle stop fired\n"
        "motion run " + "a" * 32 + " 1 loop 1.25\n", encoding="utf-8")
    for ext, key in (("anim", "a"), ("statemachine", "b")):
        (content / ("hero." + ext + ".meta")).write_text(
            "guid=" + key * 32 + "\nimporter=" + ext + "\nversion=1\n", encoding="utf-8")


def exercise(client):
    scene = None

    def send(command, error=None, **expected):
        nonlocal scene
        verb, _, args = command.partition(" ")
        query = "v2 state" if verb == "state" else f"v2 {verb} {scene} {args}".rstrip()
        reply = client.request(query)
        print(command, reply, flush=True)
        if error:
            if reply != f"v2 error {error}":
                raise ValueError(f"{command} should fail with {error}")
            return
        if not reply.startswith("v2 ok "):
            raise ValueError(reply)
        data = dict(field.split("=", 1) for field in reply.split()[2:])
        scene = data["scene"]
        for key, value in expected.items():
            ok = (math.isclose(float(data[key]), value, abs_tol=1.e-7)
                  if isinstance(value, float) else data[key] == str(value))
            if not ok:
                raise ValueError(f"{command} expected {key}={value}, got {data[key]}")
        return data

    clip = "a" * 32
    graph = "b" * 32
    send("state")
    send("workspace", workspace="assets", world=0, prefab=0)
    old = scene
    send("workspace world", error="not_ready")
    send("select world", error="not_ready")
    send("openasset " + clip, workspace="animation", world=0, asset=clip)
    if client.request(f"v2 workspace {old}") != "v2 error stale_scene":
        raise ValueError("the previous workspace still accepts actions")
    send("clip", clip=0, tracks=1, cues=1)
    send("clip select 1", clip=1, tracks=1, cues=2)
    send("clip play", playing=1)
    send("clip pause", playing=0)
    send("clip seek 0", time=0.)
    send("clip next", time=1. / 30.)
    send("clip prev", time=0.)
    send("clip cue 0", time=.5, kind="sound", tag="step%20left")
    send("clip cue 1", time=1.5, kind="effect", tag="dust")
    send("clip cue 2", error="invalid_cue")
    send("clip select 2", error="invalid_clip")
    send("clip loop 0", loop=0)
    send("clip rate 1.5", rate=1.5)
    send("openasset " + graph, workspace="graph", world=0, asset=graph)
    send("machine reset", active="idle", guid="none")
    send("machine set start 0", error="invalid_input")
    send("machine set start 1")
    send("machine tick", active="run", guid=clip, clip=1)
    send("clip", playing=1, loop=1, rate=1.25, clip=1)
    send("clip cue 0", time=.5, kind="sound")
    send("machine set stop 1")
    send("machine tick", active="idle", guid="none")
    send("machine stop", active="-")
    send("machine bind idle " + clip + " 9 once 2", error="invalid_binding")
    send("machine bind idle " + clip + " 0 once 2", dirty=1)
    send("machine reset", active="idle", guid=clip, clip=0)
    send("clip", rate=2., loop=0, cues=1)
    send("machine unbind idle")
    send("machine reset", active="idle", guid="none")
    send("machine undo")
    send("machine reset", active="idle", guid=clip)
    send("machine redo")
    send("machine reset", active="idle", guid="none")
    send("workspace assets", workspace="assets", world=0, prefab=0)
    send("clip", error="not_ready")
    send("machine", error="not_ready")


def run(exe, output):
    output.mkdir(parents=True, exist_ok=False)
    root = output / "project"
    fixture(root)
    originals = {path: path.read_bytes() for path in (root / "content").iterdir()
                 if path.suffix in (".anim", ".statemachine")}
    key = secrets.token_hex(32)
    prefs = output / "prefs"
    prefs.mkdir()
    env = dict(os.environ, TOURMALINE_EDITOR_PREFS_DIR=str(prefs),
               TOURMALINE_EDITOR_TCP_TOKEN=key, TOURMALINE_EDITOR_BRUSH_REPLAY="tcp-assets",
               SDL_WINDOW_ACTIVATE_WHEN_SHOWN="0")
    env.pop("TOURMALINE_EDITOR_DESKTOP_GUID", None)
    env.pop("TOURMALINE_EDITOR_BRUSH_CAPTURE", None)
    cmd = [exe, "--project", root, "--editor-tcp", "0", "--editor-tcp-actions"]
    log = output / "editor.log"
    with log.open("xb") as stream, subprocess.Popen(
            cmd, env=env, cwd=exe.parent, stdout=stream, stderr=subprocess.STDOUT,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as editor:
        try:
            deadline = time.monotonic() + 120
            while editor.poll() is None and time.monotonic() < deadline:
                text = log.read_text(encoding="utf-8", errors="replace")
                port = re.search(r"TOURMALINE_EDITOR_TCP v1 127\.0\.0\.1 (\d+)", text)
                if port:
                    break
                time.sleep(.025)
            else:
                raise RuntimeError(f"No listener, check {log}")
            with Client(int(port[1]), timeout=30) as client:
                client.authenticate(key)
                exercise(client)
            if editor.wait(timeout=120):
                raise RuntimeError(f"Unclean editor shutdown, check {log}")
        finally:
            if editor.poll() is None:
                editor.kill()
    if any(p.read_bytes() != original for p, original in originals.items()) or list(root.rglob("*.tour")):
        raise ValueError("Preview changed project files or created a scene")
    print("PASS standalone clip and graph replay")


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve())
