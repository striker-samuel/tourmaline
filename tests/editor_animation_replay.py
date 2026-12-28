#!/usr/bin/env python3
# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Run the hidden, no-scene animation editor on an isolated project (requires GPU)."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import shutil
import math
import os
from pathlib import Path
import re
import secrets
import statistics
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


def knight_fixture(root, source):
    """Optional integration with a real, externally imported Knight sample."""
    content = root / "content"
    for pattern in ("knight.geometry", "knight.gltf", "knight.bin", "knight.gltf.meta",
                    "knight.mat*.material", "knight.anim*.anim"):
        for asset in source.glob(pattern):
            shutil.copyfile(asset, content / asset.name)
    manifest = (content / "knight.gltf.meta").read_text(encoding="utf-8")
    guid = re.search(r"^anim\.0=\S+ ([0-9a-f]{32})", manifest, re.M)[1]
    (content / "actor.tour").write_text(
        'reference -root -n 0 -source "content/knight.geometry" -name "actor";\n',
        encoding="utf-8")
    (content / "actor.tour.meta").write_text(
        "guid=" + "d" * 32 + "\nimporter=tour\nversion=1\n", encoding="utf-8")
    return guid


def exercise(client, content, knight=None, capture=None, round_trips=0, present=None):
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
    if present:
        pacing = send("pacing", requested=present, pending=0)
        send(f"pacing {present} 90", requested=present, limit=90, pending=0)
        send(f"pacing {present} {pacing['limit']}", requested=present, pending=0)
    send("workspace", workspace="assets", world=0, prefab=0)
    old = scene
    send("workspace world", error="not_ready")
    send("select world", error="not_ready")
    send("openasset " + clip, workspace="animation", world=0, asset=clip)
    if client.request(f"v2 workspace {old}") != "v2 error stale_scene":
        raise ValueError("the previous workspace still accepts actions")
    send("clip", clip=0, tracks=1, cues=1)
    send("clip select 1", clip=1, tracks=1, cues=2)
    send("clip prefab 1", error="no_skeleton")
    send("clip follow 0", follow=0)
    send("clip follow 1", follow=1)
    send("clip play", playing=1, pose=0)
    send("clip pause", playing=0)
    send("clip seek 0", time=0.)
    send("clip next", time=1. / 30.)
    send("clip prev", time=0.)
    send("clip play", playing=1)
    send("clip cue 0", time=.5, kind="sound", tag="step%20left")
    send("clip", time=.5, playing=0)
    send("clip seek 0.533333333333", time=16. / 30., playing=0)
    send("clip cue 0", time=.5, kind="sound", tag="step%20left")
    send("clip cue 1", time=1.5, kind="effect", tag="dust")
    send("clip cue 2", error="invalid_cue")
    before = (content / "hero.anim").read_bytes()
    send("clip add sound step", dirty=1, cues=3)
    send("clip cue 2", tag="st_step", kind="sound")
    send("clip set 2 effect dust", dirty=1, cues=3)
    send("clip cue 2", tag="et_dust", kind="effect")
    send("clip reload", error="unsaved_changes")
    send("clip select 0", dirty=1)
    send("clip select 1", dirty=1)
    send("clip remove 2", dirty=0, cues=2)
    send("clip add sound step", dirty=1)
    send("clip discard", dirty=0, cues=2)
    assert (content / "hero.anim").read_bytes() == before
    send("clip cue 1", time=1.5, kind="effect", tag="dust")
    send("clip select 2", error="invalid_clip")
    send("clip loop 0", loop=0)
    send("clip rate 1.5", rate=1.5)

    # Simulate a DCC export in this run's private fixture. Reordering
    # takes must not leave the preview on an unrelated clip.
    path = content / "hero.anim"
    original = path.read_bytes()
    split = original.index(b'clip -name "Stride"')
    stride = (original[split:].replace(b"-duration 2", b"-duration 1")
              .replace(b"cue 1.5 effect", b"cue 1 effect")
              .replace(b"2.000 1 0 0", b"1.000 1 0 0"))
    try:
        path.write_bytes(stride + original[:split])
        prior = scene
        send("clip reload", clip=0, cues=2, time=1., playing=0, rate=1.5, loop=0)
        if client.request(f"v2 clip {prior} cue 0") != "v2 error stale_scene":
            raise ValueError("the previous take ordinals still accept requests")
        send("clip cue 0", tag="step%20left")
        path.write_bytes(stride + stride)
        send("clip reload", clip=0, time=0., pose=0)
        path.write_bytes(b"partial export")
        send("clip reload", error="reload_failed")
        send("clip", error="not_ready")
        held = path.with_suffix(".anim.held")
        path.rename(held)
        try:
            send("clip reload", error="reload_failed")
        finally:
            held.rename(path)
    finally:
        path.write_bytes(original)
    send("clip reload", clip=0, tracks=1, cues=1, playing=0)
    send("openasset " + graph, workspace="graph", world=0, asset=graph)
    send("machine reset", active="idle", guid="none")
    send("machine set start 0", error="invalid_input")
    send("machine set start 1")
    send("machine tick", active="run", guid=clip, clip=1)
    send("clip", playing=1, loop=1, rate=1.25, clip=1)
    send("machine take " + clip + " 0", count=2, clip=0, name="Stand", duration=1.,
         fps=24., tracks=1, cues=1, playable=1, truncated=0)
    send("machine take " + clip + " 1", count=2, clip=1, name="Stride", duration=2.,
         fps=30., tracks=1, cues=2, playable=1, truncated=0)
    send("machine take " + clip + " 2", error="invalid_clip")
    send("machine take " + graph + " 0", error="invalid_binding")
    send("machine", active="run", clip=1, dirty=0)
    send("clip reload", error="not_ready")
    send("clip prefab 1", error="no_skeleton")
    send("clip cue 0", time=.5, kind="sound")
    send("clip", time=.5, playing=0)
    send("clip cue 1", time=1.5, kind="effect")
    send("clip", time=1.5, playing=0)
    send("machine set stop 1")
    send("machine tick", active="idle", guid="none")
    send("machine stop", active="-")
    send("machine", states=2, params=2, transitions=2)
    send("machine connect idle run stop", transitions=3)
    send("machine connect idle idle stop", transitions=4)
    for i, rule in enumerate(("idle -> run  /  start", "run -> idle  /  stop",
                              "idle -> run  /  stop", "idle -> idle  /  stop")):
        name = f"{i+1}  {rule} fired".replace(" ", "%20")
        send(f"machine transition {i}", transition=i, label=name, truncated=0)
    send("machine transition 4", error="invalid_transition")
    send("machine priority 3 4", error="invalid_transition")
    send("machine priority 3 2", transition=2)
    for action, winner in ((None, "idle"), ("undo", "run"), ("redo", "idle")):
        if action:
            send("machine " + action)
        send("machine reset", active="idle")
        send("machine set stop 1")
        send("machine tick", active=winner)
    send("machine undo", transitions=4)
    send("machine undo", transitions=3)
    send("machine undo", transitions=2, dirty=0)
    send("machine redo", transitions=3, dirty=1)
    send("machine undo", transitions=2, dirty=0)
    send("machine state airborne", states=3)
    send("machine state airborne", error="invalid_state")
    send("machine move airborne 300 180")
    send("machine move missing 0 0", error="invalid_state")
    send("machine param speed float", params=3)
    send("machine param speed bool", error="invalid_parameter")
    send("machine connect idle airborne speed > 1.25", transitions=3)
    send("machine connect * idle stop > 1", error="invalid_transition")
    send("machine connect idle absent speed", error="invalid_transition")
    send("machine param flying bool", params=4)
    send("machine connect * idle flying > 1", error="invalid_transition")
    send("machine connect * idle flying == 0", transitions=4)
    send("machine undo", transitions=3)
    send("machine reset", active="idle")
    send("machine set speed 1.25")
    send("machine tick", active="idle")
    send("machine set speed 1.26")
    send("machine tick", active="airborne")
    send("machine redo", transitions=4, active="-")
    send("machine reset", active="idle")
    send("machine set speed 2")
    send("machine tick", active="airborne")
    send("machine tick", active="idle")
    for _ in range(6):
        send("machine undo")
    send("machine", states=2, params=2, transitions=2, dirty=0)
    send("machine bind run " + clip + " 0 loop 1.25", dirty=1)
    send("machine reset", active="idle")
    send("machine set start 1")
    send("machine tick", active="run", guid=clip, clip=0)
    send("clip", rate=1.25, loop=1, cues=1)
    send("machine undo")
    send("machine reset", active="idle")
    send("machine set start 1")
    send("machine tick", active="run", guid=clip, clip=1)
    send("machine bind idle " + clip + " 9 once 2", error="invalid_binding")
    send("machine bind idle " + clip + " 0 once 2", dirty=1)
    send("machine reset", active="idle", guid=clip, clip=0)
    send("clip", rate=2., loop=0, cues=1)
    try:
        path.write_bytes(stride + original[:split])
        send("machine reset", error="preview_failed")
        send("clip", error="not_ready")
        send("machine refresh", dirty=1, active="-")
        send("machine reset", active="idle", guid=clip, clip=1)
        send("clip", rate=2., loop=0, cues=1)
        send("machine undo")
        path.write_bytes(original[:split] * 2)
        send("machine refresh", error="refresh_failed")
        send("machine reset", error="preview_failed")
        path.write_bytes(stride)
        send("machine refresh", error="refresh_failed")
    finally:
        path.write_bytes(original)
    send("machine refresh")
    send("machine reset", active="idle", guid=clip, clip=0)
    send("machine unbind idle")
    send("machine reset", active="idle", guid="none")
    send("machine undo")
    send("machine reset", active="idle", guid=clip)
    send("machine redo")
    send("machine reset", active="idle", guid="none")
    send("workspace assets", workspace="assets", world=0, prefab=0)
    send("clip", error="not_ready")
    send("machine", error="not_ready")

    def settle(index, mode="clip"):
        if not capture:
            return
        target = capture / f"{mode}-{index}.png"
        limit = time.monotonic() + 8
        while not target.is_file() and time.monotonic() < limit:
            time.sleep(.025)
        if not target.is_file():
            raise ValueError(f"No settled preview at {target}")

    if knight:
        send("openprefab " + clip, error="invalid_asset")
        before_prefab = scene
        send("openprefab " + "d" * 32, world=0)
        if client.request(f"v2 workspace {before_prefab}") != "v2 error stale_scene":
            raise ValueError("the previous preview still accepts actions")
        send("workspace", world=0, prefab=1)
        send("openasset " + knight, world=0, prefab=1)
        rest = send("clip joint 8")["o"]
        send("clip prefab 1", pose=1, follow=1)
        send("clip seek 0.25")
        settle(0)
        a = send("clip joint 8")["o"]
        send("clip seek 10.5")
        settle(1)
        b = send("clip joint 8")["o"]
        if a == b:
            raise ValueError("the pelvis did not move")
        send("clip seek 0.25")
        settle(2)
        send("clip joint 8", o=a)
        send("clip prefab 0", pose=0)
        send("clip joint 8", o=rest)
        send("openasset " + graph, workspace="graph", world=0, prefab=1)
        send("machine bind idle " + knight + " 0 loop 1")
        send("machine reset", active="idle", guid=knight)
        send("clip prefab 1", pose=1)
        # Alternate a single-track take with the complete character, then
        # check the same joint and pixels as the isolated clip inspector.
        timings = []
        for rep in range(round_trips):
            send("machine set start 1")
            send("machine tick", active="run", guid=clip)
            send("machine set stop 1")
            start = time.perf_counter()
            send("machine tick", active="idle", guid=knight)
            timings.append(1000 * (time.perf_counter() - start))
            print(f"[Transition] n={rep+1} ms={timings[-1]:.6f}", flush=True)
        if timings:
            print(f"Knight transition request RTT in ms, n={len(timings)} "
                  f"median={statistics.median(timings):.3f} "
                  f"p95={sorted(timings)[math.ceil(.95 * len(timings))-1]:.3f} "
                  f"max={max(timings):.3f}")
        send("clip seek 10.5")
        settle(3, "graph")
        send("clip joint 8", o=b)
        send("machine stop")
        send("openasset " + knight)
        send("clip joint 8", o=rest)
        # Repeated round trips across the prefab and the inspector must
        # not round to the preceding frame at non-integral frame times.
        send("clip prefab 1", pose=1)
        send("clip seek 0.5")
        for frame in range(16, 46):
            send("clip next", playing=0, time=frame / 30.)
        for frame in range(44, 14, -1):
            send("clip prev", playing=0, time=frame / 30.)

        # Change only the pelvis translation at an exact key in the copy.
        # The attached pose must update without another seek or attachment.
        send("clip seek 0.25")
        settle(4)
        send("clip joint 8", o=a)
        path = next(content.glob("knight.anim0*.anim"))
        original = path.read_bytes()
        try:
            # Follow motion tracks XZ, so change Y to make the edit
            # visible even when the preview camera follows the character.
            pelvis = (rb"(?m)(^track -joint 8 [^\n]*-attr translate [^\n]*\n"
                      rb"(?:[ \t]+[^\n]*\n)*?[ \t]+0\.25[ \t]+\S+[ \t]+)\S+")
            changed, hits = re.subn(pelvis, rb"\g<1>105", original, count=1)
            if hits != 1:
                raise ValueError("expected a 0.25s pelvis key")
            path.write_bytes(changed)
            send("clip reload", time=.25, playing=0, pose=1)
            settle(5)
            moved = send("clip joint 8")["o"].split(",")
            if float(moved[1]) != 105 or moved[::2] != a.split(",")[::2]:
                raise ValueError(f"pose missed the reloaded pelvis key: {moved}")
        finally:
            path.write_bytes(original)
        send("clip reload", time=.25, playing=0, pose=1)
        settle(6)
        send("clip joint 8", o=a)
        send("clip prefab 0", pose=0)
        send("clip joint 8", o=rest)


def check_pixels(capture):
    try:
        from PIL import Image, ImageChops
    except ImportError:
        print("Pillow unavailable, skipping pose pixel comparisons")
        return
    images = []
    for name in ("clip-0", "clip-1", "clip-2", "graph-3", "clip-4", "clip-5", "clip-6"):
        with Image.open(capture / (name + ".png")) as source:
            images.append(source.convert("RGB"))
    if len({im.size for im in images}) != 1:
        raise ValueError("clip and graph preview canvases differ in size")

    def changed(first, second):
        diff = ImageChops.difference(images[first], images[second])
        return sum(diff.convert("L").histogram()[12:])

    motion, repeat, graph = changed(0, 1), changed(0, 2), changed(1, 3)
    print(f"Changed pixels at 12/255 or more, motion={motion} repeat={repeat} graph={graph}")
    updated, restored = changed(4, 5), changed(4, 6)
    print(f"Changed pixels after replacing the source key, updated={updated} restored={restored}")
    if updated < images[4].width * images[4].height * .01 or restored > updated * .15:
        raise ValueError("the rendered character did not follow and reverse the DCC edit")
    # Allow for differences in temporal history from approaching a pose
    # from opposite directions. A stale frame must not pass on noise alone.
    for image in images:
        # At mid-height the actor should interrupt the neutral backdrop.
        # Motion alone could come entirely from panning over empty ground.
        w, h = image.size
        row = image.crop((w // 4, h // 2, 3 * w // 4, h // 2 + 1)).convert("L")
        lo, hi = row.getextrema()
        if hi - lo < 24:
            raise ValueError("the Knight left the center of the preview")
    if motion < images[0].width * images[0].height * .01:
        raise ValueError("the pose changed numerically but the rendered motion is missing")
    if max(repeat, graph) > motion * .15:
        raise ValueError("repeat seek or state graph does not reproduce the rendered pose")


def exercise_work(active, port, key, writes, content):
    def send(client, command, error=None, **expected):
        reply = client.request("v2 " + command)
        print(command, reply, flush=True)
        if error:
            if reply != "v2 error " + error:
                raise ValueError(f"expected {error}, got {reply}")
            return
        if not reply.startswith("v2 ok "):
            raise ValueError(reply)
        data = dict(item.split("=", 1) for item in reply.split()[2:])
        if not all(data.get(k) == str(v) for k, v in expected.items()):
            raise ValueError(f"expected {expected}, got {data}")
        return data

    clip = "e" * 32
    other = "a" * 32
    scene = send(active, "state")["scene"]
    with Client(port) as bg:
        bg.authenticate(key)
        with active.work(scene) as owner:
            send(bg, f"workspace {scene}", "locked")
            send(bg, "work", owner=owner["session"], mode="none")
            with bg.work(scene, "background") as job:
                p = job["project"]
                send(bg, f"openasset {scene} {clip}", "background_only")
                send(bg, f"resolve {p} {clip}", guid=clip, kind="anim")
                send(bg, f"resolve {p} " + "b" * 32, kind="statemachine")
                send(bg, f"resolve {int(p)+1} {clip}", "stale_project")
                query = f"anim {p} {clip} 1"
                original = send(bg, query, cues=2, takes=2)
                version = original["version"]
                add = f"{query} add {version} 1 sound boot%20right"
                if not writes:
                    send(bg, add, "project_read_only")
                    send(bg, query, version=version)
                    return
                scene = send(active, f"openasset {scene} {clip}", asset=clip)["scene"]
                send(bg, add, "asset_busy")
                scene = send(active, f"openasset {scene} {other}", asset=other)["scene"]
                send(active, f"clip {scene} select 1", cues=2)
                changed = send(bg, add, cues=3)
                send(bg, add, "stale_asset")
                send(bg, query + " cue 1", tag="boot%20right", kind="sound")
                send(bg, f"changes {p} {job['cursor']}", source="background", guid=clip,
                     next=changed["cursor"], reset=0, kind="animation", version=changed["version"])
                send(active, f"workspace {scene}", workspace="animation", asset=other, world=0)
                send(active, f"clip {scene}", clip=1, cues=2)
                updated = send(bg, f"{query} set 1 {changed['version']} 1.25 effect dust%20right",
                               cues=3)
                scene = send(active, f"openasset {scene} {clip}", asset=clip)["scene"]
                send(active, f"clip {scene} select 1", cues=3)
                send(active, f"clip {scene} cue 1", tag="dust%20right", kind="effect", time="1.25")
                scene = send(active, f"openasset {scene} {other}", asset=other)["scene"]
                restored = send(bg, f"{query} remove 1 {updated['version']}", cues=2, version=version)
                send(bg, f"changes {p} {restored['cursor']}", guid="none", reset=0)
                send(bg, f"changes {p} {int(restored['cursor'])+1}", reset=1)
                # A settled OS notification for our own save must not duplicate
                # the event. An external same-size edit must produce a new one.
                time.sleep(.4)
                cursor = restored["cursor"]
                send(bg, f"changes {p} {cursor}", guid="none", reset=0)
                path = content / "guest.anim"
                original_bytes = path.read_bytes()
                try:
                    path.write_bytes(original_bytes.replace(b"dust", b"mist"))
                    deadline = time.monotonic() + 4
                    while True:
                        time.sleep(.075)
                        event = send(bg, f"changes {p} {cursor}")
                        if event["guid"] != "none":
                            break
                        if time.monotonic() > deadline:
                            raise ValueError("missed external clip change")
                    if event["source"] != "watcher" or event["guid"] != clip:
                        raise ValueError(f"wrong change {event}")
                    send(bg, query, version=event["version"])
                    send(active, f"workspace {scene}", asset=other)
                    scene = send(active, f"openasset {scene} {clip}", asset=clip)["scene"]
                    send(active, f"clip {scene} select 1", cues=2)
                    send(active, f"clip {scene} cue 1", tag="mist")
                finally:
                    path.write_bytes(original_bytes)
                scene = send(active, f"openasset {scene} {other}", asset=other)["scene"]
                large = content / "workload.anim"
                if large.is_file():
                    # Preserve the selected clip and keep the imported Knight
                    # untouched while editing a multi-take copy in the project.
                    request = f"anim {p} {'f'*32} 0"
                    first = send(bg, request, cues=0)
                    with ThreadPoolExecutor(max_workers=1) as worker:
                        add = request + f" add {first['version']} 0.1 effect footstep"
                        pending = worker.submit(send, bg, add, cues=1)
                        time.sleep(.025)
                        scene = send(active, f"workspace {scene} assets", workspace="assets",
                                     asset=other)["scene"]
                        print("Live workspace switched while clip pending", not pending.done())
                        added = pending.result()
                    send(bg, request + " cue 0", tag="footstep")
                    send(active, f"workspace {scene}", asset=other)
                    send(bg, request + f" remove 0 {added['version']}", version=first["version"], cues=0)
                    if large.with_suffix(".anim.cues.tmp").exists():
                        raise ValueError("background edit left its temporary file behind")
        send(bg, "work", mode="none", owner=0)
        send(active, f"workspace {scene} assets", workspace="assets")
    print("PASS concurrent work, conflict checks, asset invalidation and refresh")


def exercise_effects(client, root, writes):
    """Use a project document, its own undo stack and a GPU preview, without a world."""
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

    send("state")
    send("workspace particles", workspace="particles", world=0)
    send("effect", guid="none", dirty=0)
    send("effect new", error="active_required")
    with client.work(scene):
        send("effect new", guid="none", dirty=0)
        send("particle node", node=1, type="anchor")
        send("particle stage solo 2", solo=2)
        send("particle stage pause", playing=0)
        send("particle stage restart", tick=0)
        send("particle stage step")
        send("particle stage", playing=0, tick=1, ready=1)
        send("particle stage play")
        for _ in range(120):
            if float(send("particle stage")["time"]) > .5:
                break
        send("particle stage pause")
        frame = send("particle stage pixels", profile="particles")
        assert frame["min"] != frame["max"]
        send("particle stage off", stage="off")
        send("effect", dirty=0)
        if writes:
            original = send("effect save", dirty=0)
            assert re.fullmatch("[0-9a-f]{32}", original["guid"])
            file, = (root / "content").rglob("*.tourfx")
            source = file.read_bytes()
            send("resolve " + original["guid"], kind="particle")
        else:
            send("effect save", error="project_read_only")
            send("effect copy", error="project_read_only")
        send("particle param 2 rate 44", changed=1)
        send("effect", dirty=1)
        send("effect new", error="dirty_effect")
        send("effect reload", error="dirty_effect")
        send("particle undo")
        send("effect", dirty=0)
        send("particle redo")
        send("effect", dirty=1)
        if writes:
            copied = send("effect copy", dirty=0)
            assert copied["guid"] != original["guid"]
            assert file.read_bytes() == source
            send("workspace assets", world=0)
            send("openasset " + original["guid"], workspace="particles", world=0)
            send("particle param 2 rate", value=18)
            send("particle param 2 rate 41", changed=1)
            other, = [f for f in (root / "content").rglob("*.tourfx") if f != file]
            file.write_bytes(other.read_bytes())
            send("effect save", error="asset_changed")
            send("effect", external=1, dirty=1)
            send("openasset " + copied["guid"], error="asset_unavailable")
            send("effect discard", dirty=0, external=0)
            send("particle param 2 rate", value=44)
            assert file.read_bytes() == other.read_bytes()
            send("workspace assets", world=0)
            file.write_bytes(source)
            deadline = time.monotonic() + 4
            while time.monotonic() < deadline:
                # The hidden document should follow the registry even in Assets.
                time.sleep(.075)
                send("workspace particles")
                if send("particle param 2 rate")["value"] == "18":
                    break
                send("workspace assets")
            else:
                raise RuntimeError("The clean effect did not refresh after the external write")
            send("effect", dirty=0, version=original["version"])
            send("particle param 2 rate 42", changed=1)
            meta = file.with_suffix(".tourfx.meta")
            meta.write_bytes(meta.read_bytes().replace(original["guid"].encode(), b"d" * 32))
            time.sleep(.25)  # let the watcher rescan the changed identity
            send("effect save", error="asset_changed")
            send("effect", dirty=1, external=1, guid=original["guid"])
            assert file.read_bytes() == source
            send("effect copy", dirty=0, external=0)
        else:
            send("effect discard", dirty=0)
            assert not list((root / "content").rglob("*.tourfx"))
        send("effect new")
        base = send("particle motion 2 wall", motion="wall", count=256, settle=.5, changed=1)
        send("particle stage solo 2")
        send("particle stage pause")
        send("particle stage restart", tick=0)
        send("particle stage", ready=1, tick=0)
        before = send("particle stage pixels")
        assert before["max"] != before["min"]
        send("particle motion 2 settle .7", settle=.7, key=base["key"])
        send("particle motion 2 limit 3", error="invalid_property")
        send("particle motion 2 settle 0", error="out_of_range")
        send("particle undo")
        send("particle motion 2", settle=.5)
        send("particle redo")
        send("particle motion 2", settle=.7)
        if writes:
            wall = send("effect copy", dirty=0)
            send("workspace assets")
            send("openasset " + wall["guid"], workspace="particles", world=0)
            send("particle motion 2", settle=.7, key=base["key"])
            send("particle stage solo 2")
            send("particle stage pause")
        send("particle stage restart", tick=0)
        send("particle stage", tick=0, ready=1)
        assert send("particle stage pixels")["fnv"] == before["fnv"]
        for _ in range(120):
            send("particle stage step")
        send("particle stage", playing=0, tick=120)
        counters = send("particle stage status 2", measured=1, requested=256, granted=256,
                        dropped=0, expired=0, sampled_tick=0, capture="idle")
        assert int(counters["age_frames"]) >= 1 and int(counters["gpu_bytes"]) > 0
        assembled = send("particle stage pixels")
        assert assembled["fnv"] != before["fnv"] and assembled["max"] != assembled["min"]
        send("particle motion 2 surface", motion="surface")
        send("particle motion 2 release .25", release=.25)
        send("particle stage restart")
        send("particle stage", tick=0, ready=1)
        panel = send("particle stage pixels")
        assert panel["max"] != panel["min"]
        for _ in range(30):
            send("particle stage step")
        send("particle stage", tick=30)
        send("particle stage status 2", measured=1, granted=256, expired=0)
        free = send("particle stage pixels")
        assert panel["fnv"] != free["fnv"]
        if writes:
            send("effect copy", dirty=0)
        send("particle motion 2 continuous", motion="continuous")
        send("particle undo")
        send("particle motion 2", motion="surface")
        send("particle motion 2 fracture", motion="fracture", strength=1.)
        send("particle motion 2 strength 1.54", strength=1.54)
        send("particle undo")
        send("particle motion 2", strength=1.)
        send("particle redo")
        send("particle motion 2", strength=1.54)
        if writes:
            send("effect copy", dirty=0)
        send("particle stage restart")
        send("particle stage", ready=1, tick=0)
        plate = send("particle stage pixels")
        for _ in range(13):
            send("particle stage step")
        send("particle stage", tick=13)
        stats = send("particle stage status 2", measured=0, capture="active")
        assert int(stats["gpu_bytes"]) > 0
        broken = send("particle stage pixels")
        assert plate["fnv"] != broken["fnv"] and plate["max"] != plate["min"]
        send("particle stage off", stage="off")
        send("effect discard")
        send("workspace assets", world=0)
    print("PASS standalone particle effect, isolated pixels and source protection")


def run(exe, output, knight_dir=None, round_trips=0, present=None, work=None, effects=None):
    output.mkdir(parents=True, exist_ok=False)
    root = output / "project"
    fixture(root)
    if work:
        guest = root / "content/guest.anim"
        # Keep CRLF in the test on every host. The full source revision
        # must match after an add, retime and remove round trip.
        source = guest.with_name("hero.anim").read_text(encoding="utf-8")
        guest.write_bytes(source.replace("\n", "\r\n").encode("utf-8"))
        guest.with_suffix(".anim.meta").write_text(
            "guid=" + "e" * 32 + "\nimporter=anim\nversion=1\n", encoding="utf-8")
    knight = knight_fixture(root, knight_dir) if knight_dir else None
    if knight and work == "write":
        sample = next((root / "content").glob("knight.anim0*.anim")).read_bytes()
        large = root / "content/workload.anim"
        sample = sample.rstrip(b"\n") + b"\n"
        large.write_bytes(sample * max(1, min(10, (12 << 20) // len(sample))))
        large.with_suffix(".anim.meta").write_text(
            "guid=" + "f" * 32 + "\nimporter=anim\nversion=1\n", encoding="utf-8")
    originals = {path: path.read_bytes() for path in (root / "content").iterdir()
                 if path.suffix in (".anim", ".statemachine", ".tour")}
    key = secrets.token_hex(32)
    prefs = output / "prefs"
    prefs.mkdir()
    env = dict(os.environ, TOURMALINE_EDITOR_PREFS_DIR=str(prefs),
               TOURMALINE_EDITOR_TCP_TOKEN=key, TOURMALINE_EDITOR_BRUSH_REPLAY="tcp-assets",
               SDL_WINDOW_ACTIVATE_WHEN_SHOWN="0")
    env.pop("TOURMALINE_EDITOR_DESKTOP_GUID", None)
    env.pop("TOURMALINE_EDITOR_BRUSH_CAPTURE", None)
    capture = output / "poses" if knight else output / "effects" if effects else None
    if capture:
        capture.mkdir()
        env["TOURMALINE_EDITOR_BRUSH_CAPTURE"] = str(capture)
    cmd = [exe, "--project", root, "--editor-tcp", "0", "--editor-tcp-actions"]
    if work == "write" or effects == "write":
        env["TOURMALINE_EDITOR_WATCH"] = "1"
        cmd.append("--editor-tcp-project")
    if present:
        cmd.extend(["--present", present])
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
                if work:
                    exercise_work(client, int(port[1]), key, work == "write", root / "content")
                if effects:
                    exercise_effects(client, root, effects == "write")
                exercise(client, root / "content", knight, capture, round_trips, present)
            if editor.wait(timeout=120):
                raise RuntimeError(f"Unclean editor shutdown, check {log}")
        finally:
            if editor.poll() is None:
                editor.kill()
    if (any(p.read_bytes() != original for p, original in originals.items())
            or any(p not in originals for p in root.rglob("*.tour"))):
        raise ValueError("Preview changed project files or created a scene")
    if knight:
        check_pixels(capture)
    print("PASS standalone clip and graph replay")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("editor", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--knight", type=Path, help="directory with imported knight.geometry, manifest and clip")
    parser.add_argument("--round-trips", type=int, default=0,
                        help="alternate the Knight and a sparse take, reporting TCP request latency")
    parser.add_argument("--present", choices=("fifo", "mailbox", "immediate", "relaxed"),
                        help="request a presentation mode and report the active mode on startup")
    parser.add_argument("--work", choices=("read", "write"), help="test concurrent work on a disposable clip")
    parser.add_argument("--effects", choices=("read", "write"), help="test world-free particle authoring")
    args = parser.parse_args()
    if args.round_trips < 0 or (args.round_trips and not args.knight):
        parser.error("--round-trips needs --knight and a nonnegative count")
    run(args.editor.resolve(), args.output.resolve(), args.knight, args.round_trips, args.present, args.work, args.effects)
