# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Optional GPU regression. Use a disposable project and a camera facing terrain."""
import argparse
import math
import os
from pathlib import Path
import re
import secrets
import statistics
import subprocess
import sys
import tempfile
import time
from urllib.parse import quote, unquote

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from editor_tcp import Client, asset_search, inspect_gpu, inspect_screen, inspect_view


def check_pointer_history(directory):
    """Check all RGB pixels of the pointer captures after undo and redo."""
    from PIL import Image

    for tool in ("sculpt", "scatter", "channels"):
        for initial, restored in (("before", "undo"), ("after", "redo")):
            with Image.open(directory / f"{tool}-{initial}.png") as a, \
                    Image.open(directory / f"{tool}-{restored}.png") as b:
                assert a.size == b.size and (a.convert("RGB").tobytes() ==
                                             b.convert("RGB").tobytes()), (tool, initial, restored)
    print("Pointer history matched all RGB pixels", flush=True)


def check_pixels(expect, directory, scene, tool, phase):
    """Compare small TCP crops with the pointer replay's full GPU readback."""
    from PIL import Image, ImageStat

    # Exact binary fractions. Probe two corners, two brush contacts and
    # a strip enclosing the stroke. Round outward independently of Editor.
    regions = ((0, 0, 1, 1), (4095, 4095, 4096, 4096),
               (1160, 2024, 1296, 2152), (2096, 1936, 2240, 2080),
               (1024, 1792, 3072, 2688))
    for _ in range(4):
        expect("state")
    frame = expect(f"render {scene}", profile="editing")
    values = []
    with Image.open(directory / f"{tool}-{phase}.png") as image:
        w, h = image.size
        assert frame["target"] == f"{w}x{h}", frame
        for box in regions:
            u, v, s, t = (edge / 4096 for edge in box)
            x, y = math.floor(w * u), math.floor(h * v)
            right, bottom = math.ceil(w * s), math.ceil(h * t)
            sample = expect(f"pixels {scene} {u} {v} {s} {t}",
                            view=frame["view"], terrain=frame["terrain"],
                            profile=frame["profile"], scale=frame["scale"],
                            origin=f"{x},{y}", size=f"{right - x}x{bottom - y}")
            assert int(sample["frame"]) >= int(frame["frame"])
            crop = image.crop((x, y, right, bottom))
            fingerprint = 14695981039346656037
            for value in crop.convert("RGB").tobytes():
                fingerprint = ((fingerprint ^ value) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
            assert sample["fnv"] == f"{fingerprint:x}", (tool, phase, box, sample, hex(fingerprint))
            stats = ImageStat.Stat(crop)
            for key, ref in (("min", [c[0] for c in stats.extrema]),
                             ("max", [c[1] for c in stats.extrema]), ("mean", stats.mean)):
                measured = map(float, sample[key].split(","))
                assert all(math.isclose(a, b, abs_tol=2e-5)
                           for a, b in zip(measured, ref[:3], strict=True)), (
                    tool, phase, box, key, sample, ref)
            values.append(sample["mean"])
    print("Crops", tool, phase, len(values), values[-1], flush=True)
    return values


def check_mask_dab(expect, scene, x, z, pressure=1, operation="dab"):
    point = f"{x:.9g},{z:.9g},{pressure:g}"
    state = expect("state")
    history = f"brush {scene} history"
    undo = expect(history)
    sample = f"terrain {scene} {x:.9g} {z:.9g}"
    before = expect(sample)
    forecast = expect(f"footprint {scene} {operation} {point.replace(',', ' ')}")
    assert expect(history) == undo and expect(sample) == before and expect("state") == state
    counts = [int(forecast[k]) for k in ("ecotope", "density", "coverage")]
    assert max(counts) <= int(forecast["predicted"]) <= sum(counts)
    assert int(forecast["holes"]) + int(forecast["filled"]) <= counts[2]
    contacts = point if operation == "dab" else f"{point} {point}"
    expect(f"paint {scene} {operation} path {contacts}", changed=forecast["tiles"])
    expect(sample, rgba=forecast["rgba"], mix=forecast["mix"])
    expect(history, undo=int(undo["undo"]) + int(int(forecast["tiles"]) > 0))
    print("Channel footprint", point, operation, forecast, flush=True)
    return forecast


def check_presets(client, expect, scene, path):
    """Use the shipped presets on a disposable map with editable terrain and a placement graph."""
    cmd = f"brush {scene}"
    points = " ".join(f"{x:.9g},{z:.9g},{p:g}" for x, z, p in path)
    for tool, field, stack, names in (
        ("sculpt", "heights", "tour", ("Clay Buildup", "Dam Standard", "Soft Round", "Rake")),
        ("scatter", "stamps", "scatter", ("Dense Foliage", "Sparse Rocks")),
        ("channels", "masks", "channels", ("Wet meadow", "Heath")),
    ):
        expect(f"tool {scene} {tool}", tool=tool)
        if tool == "sculpt":
            expect(f"{cmd} fit 1")
            expect(f"{cmd} onion 0", onion=0)
            expect(cmd, onion=0)
            expect(f"{cmd} onion 1", onion=1)
        elif tool == "scatter":
            assert client.request(f"v2 {cmd} onion 1") == "v2 error wrong_tool"
        cursor, available = 0, set()
        while True:
            row = expect(f"{cmd} presets {cursor}", tool=tool)
            if row["truncated"] == "0":
                available.add(unquote(row["name"]))
            if row["next"] == "0":
                break
            assert int(row["next"]) == cursor + 1 < int(row["total"])
            cursor += 1
        assert set(names) <= available, available
        current = expect(f"{cmd} tip")
        assert client.request(f"v2 {cmd} presets {row['total']}") == "v2 error invalid_cursor"
        assert client.request(f"v2 {cmd} preset __missing__") == "v2 error unknown_preset"
        assert expect(f"{cmd} tip") == current
        expect(f"{cmd} pressure 0 1", pressure_strength=0, pressure_radius=1)
        expect(f"{cmd} profile bell", profile="bell")
        expect(f"{cmd} alpha chisel", alpha="chisel", invert=0)
        expect(f"{cmd} tip", profile="bell", alpha="chisel", pressure_strength=0, pressure_radius=1)
        query = "scatter" if tool == "scatter" else "terrain"
        probes = [f"{query} {scene} {x:.9g} {z:.9g}" for x, z, _ in path]
        keys = {"sculpt": ("height",), "channels": ("rgba",),
                "scatter": ("mask", "accepted", "candidates")}[tool]

        def gesture(name, tip, custom=False):
            before = expect("state")[field]
            prior = [expect(probe) for probe in probes]
            edited = expect(f"paint {scene} line path {points}")
            assert int(edited["changed"]) > 0 and int(edited[field]) > int(before), (name, edited)
            if tool == "sculpt":
                assert int(edited["raised"]) + int(edited["lowered"]) == int(edited["changed"])
                print("Stroke delta", name, edited["raised"], edited["lowered"], flush=True)
            after = [expect(probe) for probe in probes]
            assert after != prior, name
            print("Custom" if custom else "Preset", name, tool, before, edited[field], tip, flush=True)
            for (x, z, _), sample in zip(path, after):
                print("Mask sample" if custom else "Tip sample", tool, f"{x:.9g}", f"{z:.9g}",
                      ",".join(sample[key] for key in keys), flush=True)
            for verb, count, samples in (("undo", before, prior), ("redo", edited[field], after),
                                         ("undo", before, prior)):
                expect(f"{verb} {scene} {stack}", **{field: count})
                assert [expect(probe) for probe in probes] == samples, (name, verb)
            assert expect(f"{cmd} tip") == tip

        for name in names:
            tip = expect(f"{cmd} preset {quote(name, safe='')}", tool=tool, pressure_strength=1)
            assert expect(f"{cmd} tip") == tip
            if name == "Clay Buildup":
                expect(f"{cmd} tip", pressure_radius=0, profile="plateau", alpha="square")
                expect(f"tool {scene} scatter")
                expect(f"{cmd} preset Dense%20Foliage", pressure_radius=1)
                expect(f"tool {scene} sculpt")
                assert expect(f"{cmd} tip") == tip
            gesture(name, tip)

        # Match the tip inspector after choosing Bell, Chisel, fixed 96
        # degrees, positive focal shift and the initial depth checkbox.
        expect(f"{cmd} preset {quote(names[0], safe='')}")
        clean = expect(f"{cmd} reset_tip", profile="smooth", alpha="off", focus=0, follow=1,
                       invert=0, angle=0, depth=0, imbed=0, pressure_strength=1)
        for setting in ("invert 1", "orientation 0 96"):
            assert client.request(f"v2 {cmd} {setting}") == "v2 error no_pattern"
            assert expect(f"{cmd} tip") == clean
        expect(f"{cmd} profile bell", profile="bell")
        expect(f"{cmd} alpha chisel", alpha="chisel")
        expect(f"{cmd} invert 1", invert=1)
        expect(f"{cmd} invert 0", invert=0)
        expect(f"{cmd} orientation 0 96", follow=0, angle=96)
        tip = expect(f"{cmd} focus .29", focus=.29)
        if tool == "scatter":
            assert client.request(f"v2 {cmd} depth 1 0") == "v2 error wrong_tool"
        else:
            depth = float(expect(cmd)["radius"]) * .25
            expect(f"{cmd} depth {depth:g} -1.5", imbed=-1.5)
            tip = expect(f"{cmd} depth {depth:g} 0", depth=f"{depth:g}", imbed=0)
        assert expect(f"{cmd} tip") == tip
        if tool == "sculpt":
            # Compare the read-only sample preview to the actual editor command,
            # including any no-op that must leave the preceding undo entry alone.
            def compare_dab(index, operation):
                x, z, pressure = path[index]
                point = f"{x:.9g},{z:.9g},{pressure:g}"
                start = expect("state")
                probe = f"terrain {scene} {x:.9g} {z:.9g}"
                prior = expect(probe)
                predicted = expect(f"footprint {scene} {operation} {point.replace(',', ' ')}")
                assert expect("state") == start and expect(probe) == prior
                count = int(predicted["predicted"])
                assert count == int(predicted["raised"]) + int(predicted["lowered"])
                for key, peak in (("raised", "peak_up"), ("lowered", "peak_down")):
                    assert (int(predicted[key]) > 0) == (float(predicted[peak]) > 0)
                assert (predicted["bounds"] == "none") == (count == 0)
                # Typed line overrides require two contacts. Equal endpoints
                # deposit just the initial dab.
                points = point if operation == "dab" else f"{point} {point}"
                expect(f"paint {scene} {operation} path {points}", changed=count)
                if count:
                    expect(f"undo {scene} tour", heights=start["heights"])
                assert expect("state")["tour_undo"] == start["tour_undo"]
                assert expect(probe) == prior and expect(f"{cmd} tip") == tip
                print("Footprint", index, operation, predicted, flush=True)

            for i in range(len(path)):
                compare_dab(i, "dab")
            for operation in ("erase", "raise", "lower", "flatten", "smooth", "rake"):
                compare_dab(0, operation)
        elif tool == "channels":
            for contact in path:
                forecast = check_mask_dab(expect, scene, *contact)
                if int(forecast["tiles"]):
                    expect(f"undo {scene} channels")
                assert expect(f"{cmd} tip") == tip
            check_mask_dab(expect, scene, *path[0], operation="erase")
            smooth = check_mask_dab(expect, scene, *path[0], operation="smooth")
            if int(smooth["tiles"]):
                expect(f"undo {scene} channels")
        else:
            assert client.request(f"v2 footprint {scene} dab {path[0][0]} {path[0][1]} 1") == "v2 error no_brush"
        gesture(names[0], tip, custom=True)
    # Leave the channel overlay before checking the material view.
    expect(f"tool {scene} select")
    print("Brush presets, pen isolation and tip history OK", flush=True)


def check_wiring(client, expect, scene, x, z):
    """Use a disposable default terrain graph. Replace the field driving Accept."""
    node = expect(f"graph {scene}")
    graph = int(node["graph"])
    nodes = {}
    while True:
        assert int(node["graph"]) == graph and node["type"] not in nodes, node
        nodes[node["type"]] = node["node"]
        if node["next"] == "0":
            break
        node = expect(f"graph {scene} {node['next']}", node=node["next"])
    accept, density, mul, terrain = (nodes["placement." + name] for name in
                                     ("accept", "density", "mul", "terrain"))
    wire = f"wire {scene} {graph} {accept} density"
    old = expect(wire, changed=0)
    assert old["from"] == mul and old["output"] == "out"
    around = f"nearby {scene} {x} {z} 500"
    before = expect(around)
    knob = f"knob {scene} {graph}"
    d = f"{knob} {density} value"
    a = f"{knob} {accept} scale"
    expect(f"{knob} {density}", knobs="value")
    expect(f"{knob} {nodes['placement.transform']}", knobs="minScale,maxScale")
    expect(f"{knob} {mul}", knobs="none")
    expect(d, type="float", value="0.5", min=0, max=1, changed=0)
    expect(a, value=1, min=0, max=2, changed=0)
    expect(d + " 0.49", changed=1, value="0.49")
    middle = expect(around)
    expect(a + " 0.99", changed=1, value="0.99")
    final = expect(around)
    expect(f"undo {scene} scatter", stamps=2)
    assert expect(around) == middle
    expect(a, value=1)
    expect(d, value="0.49")
    expect(f"undo {scene} scatter", stamps=2)
    assert expect(around) == before
    assert client.request(f"v2 knob {scene} {graph+1} {density} value") == "v2 error stale_graph"
    assert client.request(f"v2 {knob} {accept} out") == "v2 error invalid_knob"
    assert client.request(f"v2 {a} 2.1") == "v2 error invalid_value"
    assert client.request(f"v2 {d} 0 1") == "v2 error invalid_value"
    expect(d + " 0.5", changed=0)
    expect(f"redo {scene} scatter", stamps=2)
    assert expect(around) == middle
    expect(f"redo {scene} scatter", stamps=2)
    assert expect(around) == final
    expect(a, value="0.99")
    expect(d, value="0.49")
    expect(f"undo {scene} scatter", stamps=2)
    expect(f"undo {scene} scatter", stamps=2)
    assert expect(around) == before and expect(wire) == old
    print("Graph knobs", before["count"], middle["count"], final["count"], "undo/redo OK", flush=True)
    source = f"source {scene} {graph} {terrain}"
    tk = f"{knob} {terrain}"
    expect(source, source="scene", available=1, changed=0)
    expect(tk, knobs="none")
    assert client.request(f"v2 {tk} resolution 88") == "v2 error inactive_knob"
    assert client.request(f"v2 source {scene} {graph+1} {terrain}") == "v2 error stale_graph"
    assert client.request(f"v2 source {scene} {graph} {density}") == "v2 error invalid_node"
    assert client.request(f"v2 {source} group 2147483646") == "v2 error missing_source"
    expect(source + " analytic", source="analytic", available=1, changed=1)
    expect(tk, knobs="origin,size,resolution,height,frequency")
    expect(tk + " resolution", type="int", value=64, min=8, max=256)
    assert client.request(f"v2 {tk} resolution 88.5") == "v2 error invalid_value"
    expect(tk + " resolution 88", value=88, changed=1)
    expect(source + " scene", source="scene", changed=1)
    assert expect(around) == before
    expect(f"undo {scene} scatter", stamps=2)
    expect(source, source="analytic")
    expect(tk + " resolution", value=88)
    expect(f"undo {scene} scatter", stamps=2)
    expect(tk + " resolution", value=64)
    expect(f"undo {scene} scatter", stamps=2)
    expect(source + " scene", changed=0)
    assert expect(around) == before
    expect(f"redo {scene} scatter", stamps=2)
    expect(source, source="analytic")
    expect(f"undo {scene} scatter", stamps=2)
    assert expect(around) == before
    print("Graph terrain source scene/analytic, resolution 64/88, restored", before["count"], flush=True)
    protos = nodes["placement.prototypes"]
    proto = f"prototype {scene} {graph} {protos}"
    first = expect(proto, row=0, rows=2, changed=0, weight=1, radius=0.6)
    second = expect(proto + " 1", rows=2, weight=0.25, radius=1.2)
    assert client.request(f"v2 prototype {scene} {graph+1} {protos}") == "v2 error stale_graph"
    assert client.request(f"v2 prototype {scene} {graph} {density}") == "v2 error invalid_node"
    assert client.request(f"v2 {proto} 2") == "v2 error invalid_row"
    expect(proto + " add", row=2, rows=3, weight=1, radius=0.5, changed=1)
    expect(proto + " 2 1.5 0.5", row=2, rows=3, weight=1.5, radius=0.5, changed=1)
    expect(f"undo {scene} scatter", stamps=2)
    expect(proto + " 2", rows=3, weight=1)
    assert client.request(f"v2 {proto} 2 3 -1") == "v2 error invalid_value"
    expect(proto + " 2 1 0.5", changed=0)
    expect(f"redo {scene} scatter", stamps=2)
    expect(proto + " 2", weight=1.5)
    expect(f"undo {scene} scatter", stamps=2)
    expect(f"undo {scene} scatter", stamps=2)
    assert expect(proto) == first
    expect(proto + " 0 remove", row=0, rows=1, weight=0.25, radius=1.2, changed=1)
    assert client.request(f"v2 {proto} 0 remove") == "v2 error row_limit"
    expect(f"undo {scene} scatter", stamps=2)
    assert expect(proto) == first and expect(proto + " 1") == second
    for i in range(2, 8):
        expect(proto + " add", rows=i+1, row=i, changed=1)
    assert client.request(f"v2 {proto} add") == "v2 error row_limit"
    for i in range(6):
        expect(f"undo {scene} scatter", stamps=2)
    assert expect(around) == before and expect(proto) == first
    print("Graph prototype add, edit, remove, limits and history OK", flush=True)
    layout = f"graph {scene} {density}"
    start = expect(layout, changed=0)
    px, py = map(float, start["xy"].split(","))
    coords = f"{density} {px+28} {py+22}"
    assert client.request(f"v2 graph {scene} move {graph+1} {coords}") == "v2 error stale_graph"
    move = f"graph {scene} move {graph} {coords}"
    moved = expect(move, changed=1)
    assert list(map(float, moved["xy"].split(","))) == [px+28, py+22], moved
    assert expect(move, changed=0) == expect(layout)
    assert expect(around) == before
    expect(f"undo {scene} scatter", stamps=2)
    assert expect(layout) == start and expect(around) == before
    expect(f"redo {scene} scatter", stamps=2)
    assert expect(layout) == dict(moved, changed="0") and expect(around) == before
    expect(f"undo {scene} scatter", stamps=2)
    print("Graph canvas", start["xy"], moved["xy"], "unchanged", before["count"], flush=True)
    state = expect("state")
    assert client.request(f"v2 wire {scene} {graph+1} {accept} density clear") == "v2 error stale_graph"
    assert client.request(f"v2 {wire} {terrain} domain") == "v2 error invalid_pin"
    assert client.request(f"v2 wire {scene} {graph} {mul} a {accept} out") == "v2 error invalid_graph"
    assert expect(wire) == old and expect("state") == state
    replace = f"{wire} {density} out"
    expect(replace, changed=1)
    after = expect(around)
    assert int(after["count"]) > int(before["count"]) and after["limited"] == "1", (before, after)
    assert client.request(f"v2 scatter {scene} {x} {z}") == "v2 error no_mask"
    assert client.request(f"v2 paint {scene} dab {x} {z}") == "v2 error no_mask"
    assert expect("state")["stamps"] == "2"
    assert expect(replace, changed=0) == expect(wire)
    expect(f"undo {scene} scatter", stamps=2)
    assert expect(wire) == old and expect(around) == before
    assert client.request(f"v2 {wire} {terrain} domain") == "v2 error invalid_pin"
    expect(f"redo {scene} scatter", stamps=2)
    assert expect(around) == after
    expect(f"undo {scene} scatter", stamps=2)
    assert expect(wire) == old
    expect(wire + " clear", changed=1)
    assert expect(wire, changed=0)["from"] == "none"
    expect(f"undo {scene} scatter", stamps=2)
    assert expect(wire) == old and expect(around) == before
    print("Graph rewire", mul, "->", density, "accepted", before["count"],
          "->", after["count"], "->", before["count"], flush=True)


def check_scatter_pin(client, expect, scene, x, z, wiring):
    """Repeat the map and viewport Shift-click on a disposable visible scatter patch."""
    cmd = f"pin {scene}"
    original = expect("state")
    expect(cmd, state="none")
    near = expect(f"nearby {scene} {x} {z} 25")
    px, py, pz = near["position"].split(",")
    key = near["stable"]
    pin = expect(f"{cmd} map {px} {pz} 4", state="ready", stable=key, index=near["nearest"])
    for field in ("position", "candidate", "prototype"):
        assert pin[field] == near[field], (pin, near)
    expect(cmd + " clear", state="none")
    uv = expect(f"project {scene} {px} {py} {pz}", clip="inside")["uv"].replace(",", " ")
    assert expect(f"{cmd} pick {uv}") == pin
    assert client.request(f"v2 {cmd} id " + "0"*32) == "v2 error no_marker"
    assert client.request(f"v2 {cmd} map {x+100} {z} 4") == "v2 error no_marker"
    assert expect(cmd) == pin
    expect(cmd + " clear", state="none")
    assert expect(f"{cmd} id {key}") == pin
    count = int(expect(cmd + " value 0", stable=key)["total"])

    def values():
        return [expect(f"{cmd} value {i}", stable=key, slot=i, total=count) for i in range(count)]

    rows = values()
    assert client.request(f"v2 {cmd} value {count}") == "v2 error invalid_cursor"
    assert expect("state") == original
    expect(f"paint {scene} dab {x-52} {z}", stamps=2)
    moved = expect(cmd, state="ready", stable=key)
    assert dict(moved, index=pin["index"]) == pin and values() == rows
    if wiring:
        check_wiring(client, expect, scene, x, z)
        assert expect(cmd) == moved and values() == rows
    expect(f"paint {scene} erase {x} {z} {x} {z}", stamps=3)
    expect(cmd, state="missing", stable=key)
    assert client.request(f"v2 {cmd} value 0") == "v2 error no_trace"
    expect(f"undo {scene} scatter", stamps=2)
    assert expect(cmd) == moved and values() == rows
    expect(f"redo {scene} scatter", stamps=3)
    expect(cmd, state="missing", stable=key)
    expect(f"undo {scene} scatter", stamps=2)
    expect(f"undo {scene} scatter", stamps=1)
    assert expect(cmd) == pin and values() == rows
    expect(cmd + " clear", state="none")
    print("Placement pin", pin, "moved", moved["index"], "values",
          [(r["node"], r["value"]) for r in rows], flush=True)


def check_sculpt_session(expect, scene, recovery_root, name):
    # Same 64 overlapping-dab gestures as the ImGui World Map session.
    brush = f"brush {scene}"
    expect("state", tool="sculpt", heights=0)
    original = expect(brush)
    expect(brush + " radius 128", radius=128)
    expect(brush + " spacing .25", spacing=.25)
    expect(brush + " strength 1", strength=1)
    times, totals = [], [0]
    for j in range(64):
        x, z = -415 + 1200 * (j % 8), -8801 + 1200 * (j // 8)
        path = " ".join(f"{x - 512 + k * 128},{z + ((k // 2) % 2) * 256},1"
                        for k in range(9))
        start = time.perf_counter()
        stamp = expect(f"paint {scene} raise path {path}")
        times.append(1000 * (time.perf_counter() - start))
        totals.append(int(stamp["heights"]))
        assert totals[-1] > totals[-2], stamp
    assert totals[-1] == 261882, totals
    # Check the on-disk recovery stream, not just the live sample count.
    recovery, = [f for f in recovery_root.glob("*/*.tour") if f.name == name]
    def records():
        samples = []
        for line in recovery.read_bytes().splitlines():
            if not line.startswith(b"terrainHeight "):
                continue
            fields = line.split()
            assert fields[1] == b"-n" and fields[-1] == b";"
            first = int(fields[2])
            if fields[3] == b"-v":
                assert len(fields) == 6
                samples.append((first, int(fields[4])))
            else:
                assert len(fields) == 7 and fields[3] == b"-run"
                count, digits = int(fields[4]), fields[5]
                assert 2 <= count <= 128 and len(digits) == 4 * count
                samples.extend((first + i, int(digits[4*i:4*i+4], 16)) for i in range(count))
        return samples
    saved = records()
    assert len(saved) == totals[-1]
    indices = [index for index, _ in saved]
    assert indices == sorted(set(indices))
    for k in range(63, 58, -1):
        expect(f"undo {scene} tour", heights=totals[k])
    for k in range(60, 65):
        expect(f"redo {scene} tour", heights=totals[k])
    assert records() == saved
    for k in reversed(range(64)):
        expect(f"undo {scene} tour", heights=totals[k])
    assert not records()
    for setting in ("radius", "spacing", "strength"):
        expect(f"{brush} {setting} {original[setting]}")
    assert expect(brush) == original
    print("Sculpt recovery, 64 strokes", totals[-1], "heights, early",
          timing_summary(times[:32]), "late", timing_summary(times[32:]), flush=True)


def check_exchange(client, expect, scene, project):
    """Edit two samples on a seam, reject drift, publish a reviewed terrain copy."""
    from concurrent.futures import ThreadPoolExecutor
    from PIL import Image

    key = f"exchange {scene}"

    def wait(job):
        deadline = time.monotonic() + 120
        while time.monotonic() < deadline:
            result = expect(key)
            if result["job"] == job:
                return result
            if result["job"] == "error":
                raise RuntimeError(f"Terrain exchange failed waiting for {job}, see editor log")
            time.sleep(.05)
        raise TimeoutError(job)

    assert client.request(f"v2 {key} export png") == "v2 error active_required"
    with client.work(scene):
        expect(key + " export png", job="exporting")
        result = wait("exported")
        assert re.fullmatch(r"[a-f0-9]{32}", result["id"])
        root = project.resolve() / ".tourmaline" / "terrain-exchange"
        tile = (root / result["id"] / "height.png").resolve()
        assert tile.is_relative_to(project.resolve())
        assert client.request(f"v2 {key} copy") == "v2 error review_required"
        # The hidden replay has a short idle timeout measured in frames.
        # Keep polling during file IO, including on slower project volumes.
        def io(fn):
            with ThreadPoolExecutor(max_workers=1) as pool:
                job = pool.submit(fn)
                while not job.done():
                    expect(key)
                    time.sleep(.05)
                return job.result()

        def read_tile():
            with Image.open(tile) as height:
                return height.copy()

        values = io(read_tile)
        for x in (1023, 1024):
            if x < values.width:
                values.putpixel((x, 0), values.getpixel((x, 0)) ^ 1)
        io(lambda: values.save(tile, compress_level=0))
        expect(key + " review", job="reviewing")
        review = wait("reviewed")
        count = "2" if values.width > 1024 else "1"
        assert review["tiles"] == review["height"] == count and review["masks"] == "0", review
        values.putpixel((0, 0), values.getpixel((0, 0)) ^ 1)
        io(lambda: values.save(tile, compress_level=0))
        expect(key + " copy", job="copying")
        wait("error")
        assert client.request(f"v2 {key} copy") == "v2 error review_required"
        expect(key + " review", job="reviewing")
        assert int(wait("reviewed")["height"]) == int(count) + 1
        expect(key + " copy", job="copying")
        result = wait("copied")
        assert result["asset"] != result["scene_asset"]
        for field in ("asset", "scene_asset"):
            expect(f"resolve {scene} {result[field]}", guid=result[field])
        expect("state", scene=scene)
        print("Reviewed exchange, rejected drift and published", result, flush=True)


def verify(client, token, counts, contacts, mouse_boxes, mouse_pin, args, prefs):
    drag_markers = []

    def expect(line, **expected):
        reply = client.request("v2 " + line)
        if not reply.startswith("v2 ok "):
            raise RuntimeError(f"{line} failed with {reply}")
        values = dict(pair.split("=", 1) for pair in reply.split()[2:])
        for key, value in expected.items():
            if values.get(key) != str(value):
                raise RuntimeError(f"{line} expected {key}={value}, received {reply}")
        return values

    def settle_aa_switch():
        # A first-use pipeline build can outlast the server's request timeout.
        # Retry only a read, once per switch. Never replay a preview mutation.
        retry = True
        for _ in range(6):
            reply = client.request("v2 state")
            if retry and reply == "v2 error timeout":
                print("AA switch delayed, retrying state once", flush=True)
                retry = False
                reply = client.request("v2 state")
            if not reply.startswith("v2 ok "):
                raise RuntimeError(f"state failed after AA switch with {reply}")

    def check_selection(ids, primary):
        order = 14695981039346656037
        for node in ids:
            order = (order ^ int(node)) * 1099511628211 % 2**64
        for offset in range(0, max(1, len(ids)), 12):
            page = expect(f"selection {scene} {offset}", total=len(ids), primary=primary,
                          next=offset+12 if offset+12 < len(ids) else 0,
                          nodes=",".join(ids[offset:offset+12]) or "none")
            assert page.get("order") == (str(order) if offset == 0 else None)
        assert client.request(f"v2 selection {scene} {len(ids)+1}") == "v2 error invalid_cursor"

    assert client.request("v1 ping") == "v1 ok pong"
    assert client.request("v2 state") == "v2 error denied"
    assert client.request("v2 snap 1 base") == "v2 error denied"
    assert client.request("v2 ground 1 4 origin") == "v2 error denied"
    assert client.request("v2 pin 1 clear") == "v2 error denied"
    assert client.request("v2 wire 1 1 3 density clear") == "v2 error denied"
    client.authenticate(token)
    scene = expect("state")["scene"]
    if args.check_reopen:
        assert client.request(f"v2 clear {int(scene)-1}") == "v2 error stale_scene"
    assert client.request(f"v2 clear {int(scene)+1}") == "v2 error stale_scene"
    assert client.request(f"v2 pin {int(scene)+1} clear") == "v2 error stale_scene"
    if args.present:
        startup = expect(f"pacing {scene}", requested=args.present, pending=0, benchmark=1)
        print("Startup presentation", startup, flush=True)

    memory = expect(f"memory {scene}")
    assert memory["profile"] in ("editor", "runtime")
    assert 0 < int(memory["working_set"]) <= int(memory["textures"])
    assert int(memory["geometry"]) > 0
    if args.check_resolution or args.copy_resolution:
        resolution = f"resolution {scene}"
        assert client.request(f"v2 {resolution} spacing 8") == "v2 error active_required"
        original = expect(resolution, dirty=0, job="idle")
        source, world = int(original["source"]), float(original["metres"])
        assert source == int(original["width"])
        with client.work(scene):
            for op, error in (("grid 8193", "invalid_grid"), ("preset unknown", "invalid_preset")):
                assert client.request(f"v2 {resolution} {op}") == "v2 error " + error
            for n in (1024, 4096, 8192):
                result = expect(f"{resolution} grid {n}", source=source, width=n)
                assert math.isclose(float(result["pitch"])*n, world, rel_tol=1e-6)
            expect(f"{resolution} spacing {world / 2050}", width=2048)
            for preset, div, fine in (("half", 2, 2), ("quarter", 4, 4), ("balanced", 2, 1),
                                      ("full", 1, 1)):
                expect(f"{resolution} preset {preset}", source=source, width=2048,
                       world=div, height=fine, coverage=fine, density=div, ecotope=div, nav=fine,
                       cooked=source // fine)
            assert expect(f"{resolution} saved") == original
            if args.copy_resolution:
                n = 2048 if source != 2048 else 8192
                expect(f"{resolution} grid {n}")
                t = time.perf_counter()
                expect(f"{resolution} copy", job="building")
                enqueue = time.perf_counter()-t
                for _ in range(300):
                    time.sleep(.05)
                    status = expect(resolution, source=source)
                    if status["job"] != "building":
                        break
                assert status["job"] == "ready", status
                status = expect(f"{resolution} assets", job="ready")
                for key in ("asset", "scene_asset"):
                    expect(f"resolve {scene} {status[key]}", guid=status[key])
                assert status["asset"] != status["scene_asset"]
                print("Published source copy", status, "enqueue", round(1000*enqueue, 2),
                      "ms, ready", round(time.perf_counter()-t, 3), "s", flush=True)
                expect(f"{resolution} saved", width=source)
            else:
                assert client.request(f"v2 {resolution} copy") == "v2 error project_read_only"
        print("World grid and cook presets restored", original, flush=True)

    if args.copy_exchange:
        check_exchange(client, expect, scene, args.project_copy)

    def registry(term, *, encoded=False):
        cursor = "0"
        for _ in range(128):
            request = (f"asset {scene} {cursor} text {quote(term, safe='')}" if encoded else
                       asset_search(scene, int(cursor), term).removeprefix("v2 "))
            row = expect(request)
            if row["guid"] != "none":
                assert re.fullmatch(r"[a-f0-9]{32}", row["guid"])
                return row
            cursor = row["next"]
            if cursor == "0":
                return None
        raise RuntimeError("no matching asset within scan budget")

    if args.nodes:
        a, b = args.nodes
        world_page = expect(f"select {scene} world", selected_nodes=0, primary="none",
                            inspector="world")
        check_selection([], "none")
        assert expect("state") == world_page
        assert client.request(f"v2 range {scene} {a}") == "v2 error not_visible"
        assert expect("state") == world_page
        expect(f"select {scene} {a}", selected_nodes=1, primary=a, inspector="node")
        selected = expect("state")
        detail = expect(f"node {scene} {a}", node=a, selected=1)
        assert detail["name"] and detail["visible"] in ("0", "1")
        expect(f"node {scene} {b}", node=b, selected=0)
        assert client.request(f"v2 node {scene} 4294967294") == "v2 error invalid_node"
        assert expect("state") == selected
        print("Outliner", detail, flush=True)
        expect(f"toggle {scene} {b}", selected_nodes=2, primary=b, inspector="node")
        check_selection([str(a), str(b)], b)
        assert "selected_nodes=2" in client.request("v1 editor.status")
        if args.range_end:
            node, size = args.range_end
            expect(f"range {scene} {node}", selected_nodes=size, primary=node, inspector="node")
        expect(f"clear {scene}", selected_nodes=0, inspector="none")

    def reproject(point, uv, view, extent):
        pos = expect(f"project {scene} {point}", view=view, clip="inside")
        coords = tuple(map(float, pos["uv"].split(",")))
        assert len(coords) == 2 and all(0 <= v < 1 for v in coords)
        assert 0 <= float(pos["depth"]) <= 1
        error = max(abs(a - b) * n for a, b, n in zip(uv, coords, extent, strict=True))
        assert error <= 1, (uv, pos, point, error)
        return error

    # The pen trace runs across four real input frames before the client
    # connects. The socket submits the entire gesture in one frame.
    viewport = "line path .3,.51,1 .44,.6,.45 .53,.49,.8 .7,.59,.25"
    gestures = [("stroke", viewport if args.check_path else ".3 .51 .7 .59")]
    map_path = []
    if args.paint:
        x0, z0, x1, z1 = args.paint
        line = " ".join(map(str, args.paint))
        if args.check_path:
            dx, dz = x1 - x0, z1 - z0
            for t, offset, pressure in ((0, 0, 1), (.35, .25, .45), (.625, -.225, .8), (1, 0, .25)):
                map_path.append((x0 + t*dx - offset*dz, z0 + t*dz + offset*dx, pressure))
            line = "line path " + " ".join(f"{x:.9g},{z:.9g},{p:g}" for x, z, p in map_path)
        gestures.append(("paint", line))
    for method, points in gestures:
        for tool, field in (("sculpt", "heights"), ("scatter", "stamps"), ("channels", "masks")):
            before = expect(f"tool {scene} {tool}", tool=tool)[field]
            compare_pixels = method == "stroke" and args.check_pixels is not None
            if compare_pixels:
                before_rgb = check_pixels(expect, args.check_pixels, scene, tool, "before")
            u, v, ui_value = contacts[tool]
            x, z = (u, v) if method == "stroke" else args.paint[:2]
            query = "scatter" if tool == "scatter" else "terrain"
            probe = f"{query} {scene} {x} {z}"
            original = expect(probe)
            checks = ([f"{query} {scene} {a:.9g} {b:.9g}" for a, b, _ in map_path]
                      if method == "paint" else [])
            prior = [expect(q) for q in checks]
            if checks:
                invalid = f"v2 paint {scene} line path {x},{z},1 1e30,1e30,.5 {x},{z},1"
                snapshot = expect("state")
                assert client.request(invalid) == "v2 error outside_map"
                assert expect("state") == snapshot and [expect(q) for q in checks] == prior
            reply = expect(f"{method} {scene} {points}")
            after = reply[field]
            changed = expect(probe)
            samples = [expect(q) for q in checks]
            for (a, b, _), value in zip(map_path, samples):
                if tool == "scatter":
                    data = ",".join(value[k] for k in ("mask", "accepted", "candidates"))
                else:
                    data = value["height" if tool == "sculpt" else "rgba"]
                print("Pen sample", tool, f"{a:.9g}", f"{b:.9g}", data, flush=True)
            if tool == "scatter":
                assert int(reply["changed"]) == int(after) - int(before), reply
            else:
                # The disposable scene starts with no height or mask edits.
                assert reply["changed"] == after, reply
            if tool == "sculpt":
                assert changed["height"] != original["height"], (original, changed)
                if method == "stroke":
                    assert math.isclose(float(changed["height"]), float(ui_value), rel_tol=1e-7)
            elif tool == "scatter":
                if not int(before):
                    assert original["preview"] == "empty", original
                assert changed["preview"] == "ready" and float(changed["mask"]) > 0, changed
                if method == "stroke":
                    mask, accepted, candidates = ui_value.split(",")
                    assert math.isclose(float(changed["mask"]), float(mask), rel_tol=1e-7)
                    assert (changed["accepted"], changed["candidates"]) == (accepted, candidates)
            else:
                assert changed["source"] == "document"
                assert len(changed["packed"].split(",")) == 4
                assert changed["packed"] != original["packed"], (original, changed)
                if method == "stroke":
                    assert changed["rgba"] == ui_value, (changed, ui_value)
                assert any(changed[k] != original[k] for k in ("rgba", "mix")), (
                    original, changed)
            print("Sample", tool, x, z, changed, flush=True)
            assert int(after) > int(before), (tool, before, after)
            if method == "stroke":
                assert after == counts[tool], (tool, after, counts)
            pin = None
            if method == "stroke" and tool == "scatter" and mouse_pin:
                u_pin, v_pin, stable, index, undo_index, values = mouse_pin
                start = expect("state")
                pin = expect(f"pin {scene} pick {u_pin} {v_pin}", state="ready",
                             stable=stable, index=index)
                for slot, scalar in enumerate(values):
                    row = expect(f"pin {scene} value {slot}", stable=stable,
                                 slot=slot, total=len(values))
                    assert math.isclose(float(row["value"]), scalar, rel_tol=1e-7), row
                assert expect("state") == start
                print("Pointer trace matched TCP", pin, values, flush=True)
            if compare_pixels:
                # The UI samples the first contact on the edited heightfield
                # before undoing its gesture. Recover the pointer from world XYZ.
                settings = expect(f"view {scene}")
                extent = tuple(map(int, settings["viewport"].split("x")))
                y = ui_value if tool == "sculpt" else expect(f"terrain {scene} {u} {v}")["height"]
                error = reproject(f"{u} {y} {v}", (.3, .51), settings["view"], extent)
                print("Projected contact", tool, round(error, 4), "px", flush=True)
                if tool == "scatter":
                    prior_state = expect("state")
                    report = inspect_view(client, scene, .3, .51, nearby=4, pixels=True)
                    assert report["consistent"] and expect("state") == prior_state, report
                    # A mesh can occlude a terrain-only brush hit.
                    if report["ray"]["hit"] == "terrain":
                        px, _, pz = report["ray"]["point"].split(",")
                        sample = expect(f"scatter {scene} {px} {pz}")
                        assert dict(report["scatter"], scene=str(scene)) == sample
                        near = expect(f"nearby {scene} {px} {pz} 4")
                        assert dict(report["nearby"], scene=str(scene)) == near
                        print("Inspected scatter", report["scatter"], near, flush=True)
                    else:
                        assert "scatter" not in report and "nearby" not in report
                after_rgb = check_pixels(expect, args.check_pixels, scene, tool, "after")
                if tool != "scatter":
                    assert after_rgb != before_rgb, f"choose a view showing the {tool} stroke"
            for verb, value in (("undo", before), ("redo", after), ("undo", before)):
                expect(f"{verb} {scene}", **{field: value})
                assert expect(probe) == (original if verb == "undo" else changed)
                assert [expect(q) for q in checks] == (prior if verb == "undo" else samples)
                if pin:
                    if verb == "undo":
                        if undo_index < 0:
                            expect(f"pin {scene}", state="missing", stable=pin["stable"])
                        else:
                            expect(f"pin {scene}", state="ready", stable=pin["stable"], index=undo_index)
                    else:
                        assert expect(f"pin {scene}") == pin
                if compare_pixels:
                    rgb = check_pixels(expect, args.check_pixels, scene, tool, verb)
                    assert rgb == (before_rgb if verb == "undo" else after_rgb)
            if pin:
                expect(f"pin {scene} clear", state="none")
            print(method, tool, field, before, after, "undo/redo/undo OK", flush=True)
            if checks:
                # Replay a full motion queue as one gesture. A bad final
                # contact must leave both the data and undo history intact.
                points64 = []
                for i in range(64):
                    a, b, _ = map_path[i // 21]
                    t = (i % 21) / 21
                    c, d, _ = map_path[min(i // 21 + 1, 3)]
                    points64.append(f"{a+(c-a)*t:.9g},{b+(d-b)*t:.9g},{1-(i%8)*.1:.1f}")
                request = f"paint {scene} line path " + " ".join(points64)
                invalid = "v2 " + request.rsplit(" ", 1)[0] + " 1e30,1e30,1"
                snapshot = expect("state")
                assert client.request(invalid) == "v2 error outside_map"
                assert expect("state") == snapshot and [expect(q) for q in checks] == prior
                total = expect(request)[field]
                edited = [expect(q) for q in checks]
                assert int(total) > int(before) and edited != prior
                for verb, value in (("undo", before), ("redo", total), ("undo", before)):
                    expect(f"{verb} {scene}", **{field: value})
                    assert [expect(q) for q in checks] == (prior if verb == "undo" else edited)
                print("64 contacts", tool, field, total, "atomic rejection and history OK", flush=True)

    if args.check_path:
        # Keep the mouse still while a strong dab raises the ground under
        # its viewing ray. Repeated contacts must not paint toward the eye.
        expect(f"tool {scene} sculpt", heights=0)
        brush = f"brush {scene}"
        defaults = expect(brush)
        expect(brush + " radius 12")
        expect(brush + " spacing .12")
        expect(brush + " strength 16")
        u, v, _ = contacts["channels"]  # original terrain under the first contact
        probe = f"terrain {scene} {u} {v}"
        original = expect(probe)
        single = expect(f"stroke {scene} dab path .3,.51,1")
        raised = expect(probe)
        assert int(single["changed"]) > 0 and raised != original
        expect(f"undo {scene} tour", heights=0)
        held = expect(f"stroke {scene} line path " + " ".join([".3,.51,1"] * 32))
        assert held["changed"] == single["changed"] and expect(probe) == raised, (held, single)
        expect(f"undo {scene} tour", heights=0)
        assert expect(probe) == original
        for key in ("radius", "spacing", "strength"):
            expect(f"{brush} {key} {defaults[key]}")
        expect(f"tool {scene} channels")
        print("Stationary sculpt held for 32 contacts matched one dab", single["changed"], flush=True)

    # Queries are direct, with no synthetic camera or selection manipulation.
    settings = expect(f"view {scene}", view="matcap")
    assert all(key in settings for key in ("viewport", "ssr", "ao", "aa", "tonemap"))
    print("Scene settings", settings, flush=True)
    assert settings["terrain"] in ("ecotope", "density", "coverage")
    overlay = expect(f"pixels {scene} .25 .25 .75 .75", terrain=settings["terrain"])
    controls = f"preview {scene}"
    original = expect(controls, finish="clay", overlay=1)
    for invalid in ("quality .6 0", "matcap silver 0 4.1", "overlay 2"):
        assert client.request(f"v2 {controls} {invalid}") == "v2 error bad_request"
        assert expect(controls) == original

    def preview(command, layer="matcap"):
        reply = expect(f"{controls} {command}")
        assert expect(controls) == reply
        for _ in range(4):
            expect("state")
        render = expect(f"render {scene}", view="matcap", terrain=layer,
                        scale=reply["scale"], profile="editing")
        if reply["detail"] == "0":
            assert render["enabled"] == "none", render
        else:
            assert set(render["enabled"].split(",")) <= {"none", "detail", "placement"}, render
        sample = expect(f"pixels {scene} .25 .25 .75 .75", view="matcap", terrain=layer,
                        profile=render["profile"], scale=render["scale"])
        print("Preview", *(reply[name] for name in (
            "scale", "detail", "overlay", "finish", "angle", "relief")),
              render["enabled"], sample["mean"], flush=True)
        return sample["mean"]

    clay = preview("overlay 0")
    assert clay != overlay["mean"]
    forest = preview("quality .5 1")
    if args.check_foliage:
        # Requires a forest filling the central region. The broken
        # material path draws the packed season as a bright blue tint,
        # while disabling detail entirely would show the same clay.
        assert "placement" in expect(f"render {scene}")["enabled"].split(",")
        r, g, b = map(float, forest.split(","))
        assert b < max(r, g) + 50, ("canopy metadata visible as blue", forest)
        assert max(abs(float(a) - float(b)) for a, b in zip(
            clay.split(","), forest.split(","), strict=True)) > 15, ("missing canopy", forest)
    preview("quality 1 0")
    preview(f"quality {original['scale']} {original['detail']}")
    silver = preview("matcap silver -180 4")
    terracotta = preview("matcap terracotta 180 .5")
    assert len({clay, silver, terracotta}) == 3
    reset = preview(f"matcap clay {original['angle']} {original['relief']}")
    assert all(abs(float(a) - float(b)) < 2 for a, b in zip(
        clay.split(","), reset.split(","), strict=True)), (clay, reset)
    preview("overlay 1", settings["terrain"])
    assert expect(controls) == original
    assert expect(f"view {scene}") == settings
    expect(f"view {scene} lods", view="lods")
    for _ in range(4):
        expect("state")
    lod_overlay = expect(f"pixels {scene} .25 .25 .75 .75", view="lods", terrain="lods")
    assert lod_overlay["mean"] != overlay["mean"]
    expect(f"view {scene} matcap", view="matcap")
    for _ in range(4):
        expect("state")
    expect(f"pixels {scene} .25 .25 .75 .75", view="matcap", terrain=settings["terrain"])
    expect(f"tool {scene} select")
    expect(f"view {scene} unlit", view="unlit")
    center = expect(f"ray {scene} .5 .5")
    start = time.perf_counter()
    region = expect(f"region {scene} .25 .25 .75 .75", view="unlit", grid="3x3")
    hits = region["hits"].split(",")
    assert len(hits) == 9 and hits[4] == center["hit"], (center, hits)
    print("Region", hits, "round trip ms", round((time.perf_counter() - start)*1000, 2), flush=True)
    if args.check_pixels:
        previous = expect("state")
        extent = tuple(map(int, expect(f"view {scene}")["viewport"].split("x")))
        report = inspect_view(client, scene, .5, .5, .5, pixels=True, neighbors=True)
        assert report["consistent"] and report["ray"]["hit"] == center["hit"], report
        assert report["pixels"]["view"] == "unlit"
        assert sum(report["grid"], []) == hits
        if center["hit"] == "terrain":
            assert report["terrain"]["source"] in ("document", "packed")
            assert all(row["weight"] > 0 for row in report["ecotopes"])
            assert 0 <= report["base_weight"] <= 255
        print("Inspection", report, flush=True)
        errors = []
        for i, surface in enumerate(hits):
            u, v = (.25 + (i % 3 + .5) / 6), (.25 + (i // 3 + .5) / 6)
            pick = expect(f"ray {scene} {u} {v}", hit=surface)
            if surface != "miss":
                errors.append(reproject(pick["point"].replace(",", " "), (u, v), "unlit", extent))
        assert expect("state") == previous
        print("Projected grid", len(errors), "hits, max", round(max(errors, default=0), 4),
              "px", flush=True)
    if args.check_box:
        # Keep the camera fixed. Pages are live queries on successive frames.
        left, right = ".125 .125 .625 .625", ".5 .25 .875 .75"

        def box(rect):
            ids = []
            for _ in range(64):
                page = expect(f"box {scene} {len(ids)} {rect}", view="unlit")
                if page["nodes"] != "none":
                    ids.extend(page["nodes"].split(","))
                if page["next"] == "0":
                    assert len(ids) == len(set(ids)) == int(page["total"]), page
                    return ids
                assert len(ids) == int(page["next"]), page
            raise AssertionError("use a view with at most 768 mesh nodes per test rectangle")

        initial = expect(f"clear {scene}", selected_nodes=0)
        assert client.request(f"v2 screen {scene}") == "v2 error no_selection"
        first = box(left)
        assert first, "choose a view with an editable mesh in the first rectangle"
        report = inspect_screen(client, scene, first[-1], pixels=bool(args.check_pixels))
        projected = report["screen"]
        assert report["consistent"] and projected["clip"] in ("partial", "inside"), report
        assert projected["scope"] == first[-1] and projected["view"] == "unlit"
        x0, y0, x1, y1 = map(float, projected["rect"].split(","))
        assert x1 >= .125 and y1 >= .125 and x0 <= .625 and y0 <= .625
        assert len(report["grid"]) == 3
        if args.check_pixels:
            assert report["pixels"]["view"] == "unlit"
        print("Projected marquee target", projected, report.get("pixels"), flush=True)
        expect(f"box {scene} {len(first)} {left}", total=len(first), nodes="none", next=0)
        assert client.request(f"v2 box {scene} {len(first)+1} {left}") == "v2 error invalid_cursor"
        assert expect("state") == initial
        expect(f"select {scene} world", inspector="world")
        replace = expect(f"marquee {scene} replace {left}", selected_nodes=len(first),
                         primary=first[-1], inspector="node")
        check_selection(first, replace["primary"])
        for label in ("quick", "replace"):
            assert mouse_boxes[label] == [replace["primary"], *first], label
        print("Marquee replace", replace["primary"], *first, flush=True)
        picked = expect(f"node {scene} {first[-1]}", mesh=1, selected=1, node=first[-1])
        print("Picked", picked, flush=True)
        assert client.request(f"v2 textures {scene} 4294967294") == "v2 error invalid_node"
        maps = expect(f"textures {scene} {first[-1]}", node=first[-1])
        assert maps["mode"] in ("off", "streaming", "coarse", "paused")
        for lane in ("base", "mr", "normal", "ao", "emissive", "cavity"):
            if maps[lane] not in ("none", "unmapped", "untracked"):
                resident, desired, levels = map(int, maps[lane].split("/"))
                assert 0 <= resident < levels and 0 <= desired < levels, maps
        print("Texture residency", maps, flush=True)
        area = inspect_view(client, scene, (x0+x1)/2, (y0+y1)/2, span=.025,
                            neighbors=True, textures=True)
        for index, data in area["textures"].items():
            assert index == data["node"] and "material" in data
        print("Texture region", area["textures"], area["consistent"], flush=True)
        if picked["parent"] != "none":
            parent = expect(f"node {scene} {picked['parent']}", node=picked["parent"])
            assert parent["node"] != picked["node"]
        if picked["ref"] != "none":
            ref = expect(f"node {scene} {picked['ref']}", node=picked["ref"], ref=picked["ref"],
                         guid=picked["guid"])
            print("Reference", ref, flush=True)
            if args.asset and ref["guid"] != "none":
                match = registry(ref["guid"])
                assert match and match["guid"] == ref["guid"]
                direct = expect(f"resolve {scene} {ref['guid']}", next=0)
                assert direct == dict(match, next="0")
                print("Container", match, flush=True)
        assert expect("state") == replace
        other = box(right)
        assert expect("state") == replace
        union = list(dict.fromkeys(first + other))
        assert len(union) > len(first), "choose a second rectangle adding a mesh"
        added = expect(f"marquee {scene} add {right}", selected_nodes=len(union),
                       primary=first[-1])
        check_selection(union, added["primary"])
        assert mouse_boxes["add"] == [added["primary"], *union]
        print("Marquee add", added["primary"], *union, flush=True)
        print("Pointer and TCP agree on both drags and Shift-add", len(first), len(union), flush=True)
        assert expect(f"marquee {scene} add {right}") == added
        assert expect(f"clear {scene}") == initial
        assert expect(f"node {scene} {first[-1]}") == dict(picked, selected="0")
        sculpt = expect(f"tool {scene} sculpt")
        assert client.request(f"v2 marquee {scene} replace {left}") == "v2 error not_selecting"
        assert expect("state") == sculpt
        expect(f"tool {scene} select")
    if args.check_pacing:
        pacing = f"pacing {scene}"
        before = expect("state")
        previous = expect(pacing, pending=0, benchmark=1)
        target = expect(f"render {scene}", view="unlit")["target"]
        try:
            for requested, limit in (("mailbox", 90), ("immediate", 120), ("relaxed", 60), ("fifo", 0)):
                update = expect(f"{pacing} {requested} {limit}", requested=requested, limit=limit)
                # Recreate at the next frame boundary. The driver may fall back to FIFO.
                settled = expect(pacing, requested=requested, limit=limit, pending=0, benchmark=1)
                assert settled["active"] in ("fifo", "mailbox", "immediate", "relaxed")
                info = expect(f"render {scene}", view="unlit", terrain="albedo", target=target)
                image = expect(f"pixels {scene} .25 .25 .75 .75", view="unlit", terrain="albedo")
                assert int(image["frame"]) >= int(info["frame"])
                print("Pacing", requested, limit, "pending", update["pending"], "active",
                      settled["active"], "pixels", image["mean"], flush=True)
                assert expect("state") == before
        finally:
            expect(f"{pacing} {previous['requested']} {previous['limit']}")
            assert expect(pacing) == previous
    means = {}
    for mode, layer in (("unlit", "albedo"), ("lods", "lods"), ("matcap", "matcap")):
        expect(f"view {scene} {mode}", view=mode)
        # Allow the editor to settle its render extent on a mode change.
        for _ in range(4):
            expect("state")
        render = expect(f"render {scene}", view=mode, terrain=layer, profile="editing")
        assert set(render["enabled"].split(",")) <= {"none", "detail", "placement"}, render
        assert 0 < float(render["scale"]) <= 1
        sample = expect(f"pixels {scene} .25 .25 .75 .75", view=mode, terrain=layer,
                        profile=render["profile"], scale=render["scale"])
        assert int(sample["frame"]) >= int(render["frame"])
        print("Render", render, flush=True)
        means[mode] = sample["mean"]
        for lo, mean, hi in zip(*(map(float, sample[key].split(","))
                                  for key in ("min", "mean", "max")), strict=True):
            assert 0 <= lo <= mean <= hi <= 255
        print("Pixels", sample, flush=True)
    assert len({*means.values(), overlay["mean"]}) == 4
    # The replay camera looks down at terrain. The legacy mesh-only
    # viewport produced almost completely black pixels in this region.
    assert sum(map(float, means["lods"].split(","))) > 20, means
    if args.paint:
        x, z = args.paint[:2]
        hit = expect(f"trace {scene} {x} 50000 {z} 0 -1 0")
        assert hit["hit"] != "miss" and float(hit["distance"]) > 0
        ground = expect(f"terrain {scene} {x} {z}")
        assert client.request(f"v2 terrain {scene} -1e30 0") == "v2 error outside_map"
        if hit["hit"] == "terrain":
            y = float(hit["point"].split(",")[1])
            assert math.isclose(float(ground["height"]), y, abs_tol=.01)
        assert math.isclose(math.hypot(*map(float, ground["normal"].split(","))), 1, abs_tol=.001)
        assert float(ground["spacing"]) > 0
        count = int(ground["rows"])
        assert client.request(f"v2 ecotope {scene} {count}") == "v2 error invalid_ecotope"
        if count:
            row = expect(f"ecotope {scene} 0", rows=count, index=0)
            print("Ecotope", row, flush=True)
        print("World trace", hit, flush=True)
        for stroke in ("dab", "lower", "raise"):
            expect(f"tool {scene} sculpt")
            coords = f"{x} {z}" if stroke == "dab" else " ".join(map(str, args.paint))
            assert int(expect(f"paint {scene} {stroke} {coords}")["heights"]) > 0
            expect(f"undo {scene} tour", heights=0)
        if args.sculpt_session:
            check_sculpt_session(expect, scene, Path(prefs) / "autosave", args.scene.name)
        expect(f"tool {scene} select")
        expect(f"tool {scene} scatter")
        brush = f"brush {scene}"
        default = expect(brush, tool="scatter")
        assert client.request(f"v2 {brush} history") == "v2 error wrong_tool"
        assert client.request(f"v2 {brush} fit 0") == "v2 error wrong_tool"
        assert client.request(f"v2 {brush} strength 1.01") == "v2 error bad_request"
        assert expect(brush) == default
        expect(brush + " radius 25", radius=25)
        expect(brush + " strength .5", strength=0.5)
        expect(brush + " spacing .25", spacing=0.25)
        x, z = args.paint[:2]
        expect(f"paint {scene} dab {x} {z}", stamps=1)
        preview = f"scatter {scene} {x} {z}"
        added = expect(preview, preview="ready")
        assert .49 < float(added["mask"]) <= .5
        if args.check_scatter_focus:
            check_scatter_pin(client, expect, scene, x, z, args.check_wiring)
        full = f"markers {scene} 0 0 1 1"
        painted_dots = expect(full, limited=0)
        left = expect(f"markers {scene} 0 0 .5 1")
        right = expect(f"markers {scene} .5 0 1 1")
        for field in ("shown", "accepted"):
            assert int(painted_dots[field]) == int(left[field]) + int(right[field])
        assert painted_dots["shown"] == painted_dots["accepted"], painted_dots
        expect(f"paint {scene} erase {x} {z} {x} {z}", stamps=2)
        expect(preview, mask=0, accepted=0)
        expect(full, shown=0, accepted=0)
        expect(f"undo {scene} scatter", stamps=1)
        assert expect(preview) == added
        assert expect(full) == painted_dots
        print("Scatter marker split and restore", painted_dots, flush=True)
        expect(f"undo {scene} scatter", stamps=0)
        expect(preview, preview="empty", mask=0, accepted=0)
        if args.check_path:
            # At strength .5 and pressure .5 the pen scale is .525. Allow
            # for the bilinear mask lookup near the dab center.
            expect(f"paint {scene} dab path {x},{z},.5", stamps=1, changed=1)
            half = expect(preview, preview="ready")
            assert .24 < float(half["mask"]) <= .262501, half
            print("Half pressure", half, flush=True)
            expect(f"undo {scene} scatter", stamps=0)
            expect(preview, preview="empty", mask=0, accepted=0)
        if args.check_scatter_focus:
            # 64 map contacts across 2 km. Neither direction should snap
            # back to the camera or lose its last contact on mouse-up.
            path = [(x - 1024 + 32 * i, z + 16 * (abs(i % 16 - 8) - 4)) for i in range(64)]
            expect(f"{brush} radius 96")
            expect(f"{brush} strength .8")
            for points in (path, path[::-1]):
                coords = " ".join(f"{u},{v},1" for u, v in points)
                result = expect(f"paint {scene} line path {coords}")
                assert int(result["changed"]) > 64, result
                first = f"scatter {scene} {points[0][0]} {points[0][1]}"
                last = f"scatter {scene} {points[-1][0]} {points[-1][1]}"
                end = expect(last, preview="ready")
                markers = expect(full, limited=1)
                assert int(markers["accepted"]) >= int(markers["shown"])
                assert float(end["mask"]) > .5, end
                outside = expect(first, preview="outside")
                assert float(outside["mask"]) > .5 and "accepted" not in outside, outside
                far = f"nearby {scene} {points[0][0]} {points[0][1]} 1"
                expect(far, limited=1, nearest="none", count=0)
                assert expect(last) == end
                expect(f"undo {scene} scatter", stamps=0)
                expect(last, preview="empty")
                expect(far, limited=0, nearest="none", count=0)
                expect(f"redo {scene} scatter", stamps=result["stamps"])
                assert expect(last) == end
                assert expect(full) == markers
                expect(f"undo {scene} scatter", stamps=0)
                print("Scatter endpoint", end, markers, flush=True)
        for setting in ("radius", "strength", "spacing"):
            expect(f"{brush} {setting} {default[setting]}")
        assert expect(brush) == default
        print("Scatter mask dab, erase, undo and restore OK", added, flush=True)
        expect(f"tool {scene} select")
        expect(f"tool {scene} channels")
        initial = expect(brush, tool="channels", mode="paint", layer="ecotope")
        assert client.request(f"v2 {brush} target .7") == "v2 error wrong_channel"
        assert client.request(f"v2 {brush} spacing 1") == "v2 error bad_request"
        assert client.request(f"v2 {brush} radius {float(initial['pitch']) * .5}") == "v2 error bad_request"
        assert expect(brush) == initial
        expect(brush + " radius " + initial["max_radius"])
        expect(brush + " radius " + initial["radius"])
        expect(brush + " flow 1", flow=1)
        expect(brush + " hardness 1", hardness=1)
        expect(brush + " spacing .25", spacing=0.25)
        probe = f"terrain {scene} {x} {z}"
        original = expect(probe)
        if args.wide_paint and count >= 2:
            before_rows = expect(brush, row=0)
            for invalid in (str(count), f"1 {count} .5"):
                assert client.request(f"v2 {brush} rows {invalid}") == "v2 error invalid_ecotope"
                assert expect(brush) == before_rows
            expect(f"{brush} layer density")
            assert client.request(f"v2 {brush} rows 1") == "v2 error wrong_channel"
            expect(f"{brush} layer ecotope")
            blended = expect(f"{brush} rows 1 0 .5", row=1, second=0, blend=0.5)
            history = f"{brush} history"
            expect(history, undo=0, undo_bytes=0, restore_bytes=0)
            first = expect(f"paint {scene} dab {x} {z}")
            assert int(first["changed"]) == int(first["masks"]) > 0
            retained = expect(history, undo=1, redo=0, redo_bytes=0, max_strokes=128,
                              budget_bytes=128 << 20)
            assert int(retained["undo_bytes"]) > 0 and int(retained["restore_bytes"]) > 0
            painted = expect(probe, mix="0:128,1:127")
            expect(f"paint {scene} dab {x} {z}", changed=0, masks=first["masks"])
            assert expect(probe) == painted
            assert expect(history) == retained
            assert painted != original
            edge = f"terrain {scene} {x + float(blended['radius'])} {z}"
            border = expect(edge)
            point = f"{x} {z} {x} {z}"
            expect(f"paint {scene} smooth {point}")
            smooth = expect(edge)
            assert smooth != border and expect(brush) == blended
            expect(f"undo {scene} channels")
            assert expect(edge) == border and expect(probe) == painted
            erased = expect(f"paint {scene} erase {point}", masks=first["masks"])
            assert int(erased["changed"]) > 0
            assert expect(probe) == original and expect(brush) == blended
            expect(f"undo {scene} channels")
            assert expect(probe) == painted
            expect(f"undo {scene} channels")
            assert expect(probe) == original
            expect(history, undo=0, undo_bytes=0, restore_bytes=0)
            assert expect(f"{brush} rows 0") == before_rows
            baseline = expect(f"{brush} inputs", weights="1,0,0", sampled="none")
            for invalid in ("pick -1e20 0", "weights 0 0 0", "targets .2 1.1"):
                error = "outside_map" if invalid.startswith("pick") else "bad_request"
                assert client.request(f"v2 {brush} {invalid}") == f"v2 error {error}"
                assert expect(f"{brush} inputs") == baseline
            expect(f"{brush} weights .5 1 0", weights="0.5,1,0")
            picked = expect(f"{brush} pick {x} {z}", sampled=original["mix"], weights="0.5,1,0")
            assert expect(f"{brush} inputs") == picked
            rgba = list(map(int, original["rgba"].split(",")))
            assert [round(float(v) * 255) for v in picked["targets"].split(",")] == [rgba[1], rgba[3]]
            expect(brush, row="sampled" if original["mix"] != "none" else "foundation", layer="mix")
            expect("state", masks=0)
            expect(f"{brush} targets .8 .75", targets="0.8,0.75")
            dest = f"{x + 2 * float(blended['radius'])} {z}"
            check_dest = f"terrain {scene} {dest}"
            prior = expect(check_dest)
            result = expect(f"paint {scene} dab {dest}")
            assert int(result["changed"]) == int(result["masks"]) > 0
            weighted = expect(check_dest)
            step = expect(history, undo=1, redo=0, redo_bytes=0)
            value = weighted["rgba"].split(",")
            assert value[1] == "204" and value[3] == prior["rgba"].split(",")[3]
            for verb, sample in (("undo", prior), ("redo", weighted), ("undo", prior)):
                expect(f"{verb} {scene} channels")
                assert expect(check_dest) == sample
                if verb == "undo":
                    expect(history, undo=0, redo=1, undo_bytes=0,
                           redo_bytes=step["undo_bytes"], restore_bytes=0)
                else:
                    assert expect(history) == step
            for name, sample in (("picked", original), ("destination", prior), ("weighted", weighted)):
                print("Inputs", name, sample["rgba"], sample["mix"], flush=True)
            expect(f"{brush} targets " + baseline["targets"].replace(",", " "))
            expect(f"{brush} weights 1 0 0")
            assert expect(f"{brush} rows 0") == before_rows
            for name, result in (("blended", painted), ("edge", border), ("smooth", smooth),
                                 ("restore", original)):
                print("Rows", name, result["rgba"], result["mix"], flush=True)
        if args.check_operations:
            # Highlands, matching the World Map and viewport operation menus.
            assert original["rgba"] == "98,3,73,255" and original["mix"] == "4:25,5:75"
            base = expect(brush, row=0)
            inputs = expect(brush + " inputs")
            history = expect(brush + " history", undo=0)
            scalar = {"add", "subtract", "multiply", "min", "max", "set"}
            for lane, keys, default in (("ecotope", {"blend", "remove", "underpaint"}, "blend"),
                                        ("density", scalar, "set"), ("coverage", scalar, "set")):
                current = expect(f"{brush} op {lane}", channel=lane, key=default, active=1)
                found = set()
                for cursor in range(int(current["total"])):
                    item = expect(f"{brush} ops {lane} {cursor}", channel=lane)
                    assert int(item["next"]) == (cursor + 1) % int(current["total"])
                    assert int(item["active"]) == (item["key"] == default)
                    found.add(item["key"])
                assert keys <= found
                bad_cursor = f"v2 {brush} ops {lane} {current['total']}"
                assert client.request(bad_cursor) == "v2 error invalid_cursor"
                bad_key = "multiply" if lane == "ecotope" else "underpaint"
                assert client.request(f"v2 {brush} op {lane} {bad_key}") == "v2 error unknown_operation"
                assert expect(f"{brush} op {lane}") == current
            assert expect(brush + " history") == history and expect(brush + " inputs") == inputs
            expect(f"{brush} targets .2 .75")
            for lane, key, expected in (("density", "add", "98,54,73,255"),
                                        ("coverage", "multiply", "98,3,73,191")):
                expect(f"{brush} layer {lane}")
                expect(f"{brush} op {lane} {key}", active=1, key=key)
                check_mask_dab(expect, scene, x, z)
                expect(probe, rgba=expected, mix=original["mix"])
                expect(f"undo {scene} channels")
                assert expect(probe) == original
            expect(brush + " targets .2 .25")
            cut = check_mask_dab(expect, scene, x, z)
            filled = check_mask_dab(expect, scene, x, z, operation="erase")
            assert int(cut["holes"]) > 0 and filled["filled"] == cut["holes"]
            assert expect(probe) == original
            expect(f"undo {scene} channels")
            expect(f"undo {scene} channels")
            expect(brush + " targets .2 .75")
            expect(brush + " layer ecotope")
            expect(brush + " op ecotope underpaint", key="underpaint")
            expect(brush + " weights 1 1 1")
            assert client.request(f"v2 footprint {scene} raise {x} {z} 1") == "v2 error wrong_tool"
            expect(brush + " radius " + initial["max_radius"])
            assert client.request(f"v2 footprint {scene} dab {x} {z} 1") == "v2 error footprint_too_large"
            expect(brush + " radius 500")
            prior = expect(brush + " history")
            report = inspect_view(client, scene, .3, .51, pixels=True, brush="dab", pressure=.5)
            assert report["consistent"] and report["ray"]["hit"] == "terrain", report
            assert report["brush"]["operations"] == {
                "ecotope": "underpaint", "density": "add", "coverage": "multiply"}
            ax, _, az = report["ray"]["point"].split(",")
            anticipated = expect(f"footprint {scene} dab {ax} {az} .5")
            assert {"scene": str(scene), **report["brush"]["footprint"]} == anticipated
            assert prior == expect(brush + " history")
            print("Viewport mixed brush", ax, az, anticipated, flush=True)
            wide = check_mask_dab(expect, scene, x, z)
            assert wide["tiles"] == "4" and wide["predicted"] == "51485", wide
            expect(f"undo {scene} channels")
            assert expect(probe) == original
            # Same closed path as the Highlands World Map replay. At 50 m
            # spacing the eight 400 m legs generate 65 overlapping contacts.
            route = [
                (-815, -8801, "2,228,73,41", "0:149,5:100"),
                (-415, -8801, "26,149,55,13", "0:150,5:75,4:25"),
                (-415, -8401, "28,243,55,43", "0:150,5:75,4:25"),
                (-15, -8401, "4,147,0,50", "0:247"),
                (-15, -8801, "3,140,0,45", "0:245"),
                (-415, -8801, "26,149,55,13", "0:150,5:75,4:25"),
                (-415, -9201, "37,144,46,45", "0:149,5:62,4:38"),
                (-815, -9201, "47,151,36,50", "0:149,4:50,5:50"),
                (-815, -8801, "2,228,73,41", "0:149,5:100"),
            ]
            expect(brush + " flow .35")
            expect(brush + " spacing .1")
            expect(brush + " hardness .55")
            trail = " ".join(f"{u},{v},1" for u, v, *_ in route)
            samples = []
            for i in range(args.mixed_drags or 6):
                if args.mixed_drags:
                    # Mark this request independently of its cost. Even a very
                    # short paint must count. Exclude the marker from the RTT.
                    drag_markers.append(int(expect(f"render {scene}")["frame"]))
                start = time.perf_counter()
                expect(f"paint {scene} line path {trail}", changed=8)
                samples.append(1000 * (time.perf_counter() - start))
                expect(brush + " history", undo=1)
                if i == 0:
                    for u, v, rgba, palette in route:
                        expect(f"terrain {scene} {u} {v}", rgba=rgba, mix=palette)
                    expect(f"undo {scene} channels")
                    assert expect(probe) == original
                    expect(f"redo {scene} channels")
                    expect(probe, rgba=route[1][2], mix=route[1][3])
                expect(f"undo {scene} channels")
                assert expect(probe) == original
            if args.mixed_drags:
                print("Mixed drag 65 dabs, 8 tiles, round trip", timing_summary(samples), flush=True)
            else:
                print("Mixed drag 65 dabs, 8 tiles, round trip ms", [round(v, 2) for v in samples], flush=True)
            if args.paint_session:
                # Match the 8 x 8 World Map gesture grid. Keep the edits live
                # together, including overlaps across adjacent paths.
                queries = [f"terrain {scene} {x + i*920} {z + j*920}"
                           for j in range(8) for i in range(8)]
                before = [expect(q) for q in queries]
                session = []
                for i in range(64):
                    dx, dz = (i % 8) * 920, (i // 8) * 920
                    path = " ".join(f"{u+dx},{v+dz},1" for u, v, *_ in route)
                    start = time.perf_counter()
                    painted = expect(f"paint {scene} line path {path}")
                    session.append(1000 * (time.perf_counter() - start))
                    assert int(painted["changed"]) > 0, painted
                assert painted["masks"] == "81", painted
                retained = expect(brush + " history", undo=64, redo=0)
                assert 0 < int(retained["undo_bytes"]) <= int(retained["budget_bytes"]), retained
                after = [expect(q) for q in queries]
                assert all(a != b for a, b in zip(after, before))
                for _ in range(5):
                    expect(f"undo {scene} channels")
                expect(brush + " history", undo=59, redo=5)
                for _ in range(5):
                    expect(f"redo {scene} channels")
                assert expect(brush + " history") == retained
                assert [expect(q) for q in queries] == after
                for _ in range(64):
                    result = expect(f"undo {scene} channels")
                assert result["masks"] == "0", result
                expect(brush + " history", undo=0, redo=64, restore_bytes=0)
                assert [expect(q) for q in queries] == before
                print("64-stroke session across 81 tiles", retained,
                      "early", timing_summary(session[:32]), "late", timing_summary(session[32:]),
                      flush=True)
            expect(brush + " flow 1")
            expect(brush + " spacing .25")
            expect(brush + " hardness 1")
            expect(brush + " radius " + initial["radius"])
            check_mask_dab(expect, scene, x, z)
            mixed = expect(probe, rgba="24,54,54,191", mix="0:155,5:75,4:25")
            expect(brush + " history", undo=1)
            expect(f"undo {scene} channels")
            assert expect(probe) == original
            expect(f"redo {scene} channels")
            assert expect(probe) == mixed
            expect(f"undo {scene} channels")
            assert expect(probe) == original
            for lane, key in (("density", "set"), ("coverage", "set"), ("ecotope", "blend")):
                expect(f"{brush} op {lane} {key}")
            expect(brush + " targets " + inputs["targets"].replace(",", " "))
            expect(brush + " layer ecotope")
            assert expect(brush) == base and expect(brush + " inputs") == inputs
            print("World Channels mixed operation, undo, redo", mixed["rgba"], mixed["mix"], flush=True)
        rgba = original["rgba"].split(",")
        snapshots = [original]
        for layer, lane, target, byte in (("density", 1, .8, 204), ("coverage", 3, .75, 191)):
            active = expect(f"{brush} layer {layer}", layer=layer)
            if int(rgba[lane]) == byte:
                target, byte = 1, 255
            expect(f"{brush} target {target}", target=target)
            if args.check_filters and layer == "density":
                # Match the World Map clicks on the Highlands hillside.
                limits = expect(brush + " filters", height=0, slope=0)
                lo, hi = limits["base"], limits["top"]
                for bad in (f"elevation {float(lo)-1} {hi}", f"elevation {hi} {lo}", "slope 91"):
                    assert client.request(f"v2 {brush} {bad}") == "v2 error bad_request"
                    assert expect(brush + " filters") == limits
                history = expect(brush + " history")
                test = f"{brush} test {x} {z}"
                cell = expect(test, height_blocked=0, slope_blocked=0)
                assert float(cell["height"]) > float(lo) and float(cell["degrees"]) > 0
                assert expect(f"{brush} test {cell['cell_x']} {cell['cell_z']}") == cell
                assert client.request(f"v2 {brush} test 90000 90000") == "v2 error outside_map"
                print("World Channels cell", cell, flush=True)
                expect(f"{brush} elevation {lo} {lo}", height=1, high=lo)
                expect(test, height_blocked=1, slope_blocked=0)
                expect(f"footprint {scene} dab {x} {z} 1", predicted=0, tiles=0, rgba=original["rgba"])
                expect(f"paint {scene} dab {x} {z}", changed=0)
                assert expect(probe) == original and expect(brush + " history") == history
                expect(brush + " slope 0", height=1, slope=1, degrees=0)
                expect(test, height_blocked=1, slope_blocked=1)
                expect(f"{brush} elevation {lo} {hi}", high=hi)
                expect(test, height_blocked=0, slope_blocked=1)
                expect(f"paint {scene} dab {x} {z}", changed=0)
                assert expect(probe) == original and expect(brush + " history") == history
                expect(brush + " slope 90", degrees=90)
                assert expect(test) == cell and expect(brush + " history") == history
                print("World Channels elevation and slope rejected both dabs without history", flush=True)
            expect(f"paint {scene} dab {x} {z}")
            rgba[lane] = str(byte)
            snapshots.append(expect(probe, rgba=",".join(rgba), mix=original["mix"]))
            expect(f"{brush} target {active['target']}")
        if args.check_filters:
            expect(brush + " elevation off", height=0, slope=1)
            assert expect(brush + " slope off") == limits
        for old in reversed(snapshots[:-1]):
            expect(f"undo {scene} channels")
            assert expect(probe) == old
        for setting in ("layer", "flow", "hardness", "spacing"):
            expect(f"{brush} {setting} {initial[setting]}")
        assert expect(brush) == initial
        print("Isolated channels and undo OK", [s["rgba"] for s in snapshots], flush=True)
        if args.wide_paint:
            # Thirteen dabs, three radii across, matching a 2D drag with
            # 64 screen pixels per radius. Probe both sides of tile seams.
            radius = float(initial["max_radius"])
            row = z - radius * 3 / 16
            line = f"{x - 1.5 * radius} {row} {x + 1.5 * radius} {row}"
            probes = [f"terrain {scene} {x + offset * radius} {row}"
                      for offset in (-1.335, -.5855, -.5845, 0, .4155, 1.415, 1.5)]
            before = [expect(q) for q in probes]
            for key, value in (("radius", radius), ("flow", .35), ("hardness", .55),
                               ("spacing", .25)):
                expect(f"{brush} {key} {value}")
            for layer, target in (("density", .8), ("ecotope", None), ("coverage", .75)):
                active = expect(f"{brush} layer {layer}", layer=layer)
                if target is not None:
                    expect(f"{brush} target {target}")
                start = time.perf_counter()
                result = expect(f"paint {scene} line {line}")
                elapsed = 1000 * (time.perf_counter() - start)
                after = [expect(q) for q in probes]
                assert int(result["masks"]) > 1 and before != after, (layer, result)
                print("Wide", layer, result["masks"], f"{elapsed:.2f}ms",
                      *(r["rgba"] for r in after), flush=True)
                expect(f"undo {scene} channels")
                assert [expect(q) for q in probes] == before
                expect(f"redo {scene} channels")
                assert [expect(q) for q in probes] == after
                expect(f"undo {scene} channels")
                assert [expect(q) for q in probes] == before
                # Measure the complete synchronous request separately from
                # probe and undo traffic. Reuse the identical clean source.
                samples = []
                for _ in range(args.wide_paint - 1):
                    start = time.perf_counter()
                    expect(f"paint {scene} line {line}", masks=result["masks"])
                    samples.append(1000 * (time.perf_counter() - start))
                    assert expect(probes[-1]) == after[-1]
                    expect(f"undo {scene} channels", masks=0)
                    assert expect(probes[-1]) == before[-1]
                if samples:
                    assert [expect(q) for q in probes] == before
                    print("Repeat", layer, "ms", *(f"{ms:.2f}" for ms in samples), flush=True)
                if target is not None:
                    expect(f"{brush} target {active['target']}")
            for key in ("layer", "radius", "flow", "hardness", "spacing"):
                expect(f"{brush} {key} {initial[key]}")
            assert expect(brush) == initial
        expect(f"tool {scene} select")
    if args.sample_corner:
        # Coarse R16 fixture with a known four-sample junction and an unmasked tip.
        x, z = args.sample_corner
        expect(f"tool {scene} select")
        assert client.request(f"v2 brush {scene}") == "v2 error no_brush"
        initial = expect(f"tool {scene} sculpt", heights=0)
        query = f"brush {scene}"
        saved = expect(query)
        assert client.request(f"v2 {query} radius 257") == "v2 error bad_request"
        assert client.request(f"v2 {query} radius .4999") == "v2 error bad_request"
        expect(query + " radius 3", radius=3)
        expect(query + " strength .12")
        expect(query + " spacing .25", spacing=0.25)
        small = expect(query + " fit 0", fit=0)
        dab = f"paint {scene} raise {x} {z} {x} {z}"
        predict = f"footprint {scene} raise {x} {z} 1"
        expect(predict, predicted=0, bounds="none")
        expect(dab, changed=0, tour_undo=initial["tour_undo"], heights=0)
        fitted = expect(query + " fit 1", fit=1, radius=3, limited=0)
        assert float(small["effective"]) < float(fitted["effective"])
        expect(predict, predicted=4, raised=4, lowered=0)
        if args.check_operations:
            report = inspect_view(client, scene, .3, .51, brush="raise")
            assert report["consistent"] and report["ray"]["hit"] == "terrain", report
            assert report["brush"]["tip"]["tool"] == "sculpt"
            ax, _, az = report["ray"]["point"].split(",")
            anticipated = expect(f"footprint {scene} raise {ax} {az} 1")
            assert {"scene": str(scene), **report["brush"]["footprint"]} == anticipated
            print("Viewport sculpt brush", ax, az, anticipated, flush=True)
        touched = expect(dab, changed=4, raised=4, lowered=0, heights=4)
        expect(query + " strength .01")
        expect(predict, predicted=0, bounds="none")
        expect(dab, changed=0, heights=4, tour_undo=touched["tour_undo"])
        expect(f"undo {scene} tour", heights=0, tour_undo=initial["tour_undo"])
        for setting in ("radius", "strength", "spacing", "fit"):
            expect(f"{query} {setting} {saved[setting]}")
        assert expect(query) == saved
        print("Corner", small, fitted, "changed 0/4/0, undo and restore OK", flush=True)
        expect(f"tool {scene} select")
    if args.nodes:
        node = args.nodes[-1]
        def transform():
            return expect(f"transform {scene} {node}")
        def check(actual, reference):
            for attr in ("t", "r", "s"):
                for x, y in zip(actual[attr].split(","), reference[attr].split(","), strict=True):
                    assert math.isclose(float(x), float(y), rel_tol=1e-4, abs_tol=.001), (actual, reference)
        original = transform()
        for verb, attr, value in (("translate", "t", "1 2 3"), ("rotate", "r", "5 15 10"),
                                  ("scale", "s", "1.25 1.25 1.25")):
            edited = expect(f"{verb} {scene} {node} {value}")
            check(edited, dict(edited, **{attr: value.replace(" ", ",")}))
            expect(f"undo {scene} tour")
            check(transform(), original)
            expect(f"redo {scene} tour")
            check(transform(), edited)
            expect(f"undo {scene} tour")
            check(transform(), original)
        print("TRS and scoped history OK", flush=True)
    def check_ground(pair, cases):
        a, b = pair
        expect(f"tool {scene} select")
        expect(f"clear {scene}")
        assert client.request(f"v2 snap {scene} base") == "v2 error no_selection"
        assert client.request(f"v2 snap {int(scene)+1} origin") == "v2 error stale_scene"
        expect(f"select {scene} {a}")
        selected = expect(f"toggle {scene} {b}", selected_nodes=2, primary=b)
        cursor = int(selected["tour_undo"])

        def matrix_pair():
            return [expect(f"matrix {scene} {n}") for n in (a, b)]

        before = matrix_pair()
        for mode, clearance, embed, surface in cases:
            suffix = " " + surface if surface else ""
            targets, deltas = {}, {}
            for n in (a, b):
                row = expect(f"ground {scene} {n} {mode}{suffix}", node=n, anchor=mode,
                             surface=surface or "bed")
                x, y, z = map(float, row["point"].split(","))
                normal = list(map(float, row["normal"].split(",")))
                assert normal[1] > 0 and abs(math.hypot(*normal) - 1) < .001
                if surface == "field":
                    sample = expect(f"terrain {scene} {x} {z}")
                    assert row["height"] == sample["height"] and row["normal"] == sample["normal"]
                assert abs(y - float(row["height"]) - float(row["gap"])) < .001
                bounds = expect(f"bounds {scene} {n}")
                span = float(bounds["max"].split(",")[1]) - float(bounds["min"].split(",")[1])
                assert abs(float(row["span"]) - span) < .001
                targets[n] = clearance - span * embed / 100
                deltas[n] = targets[n] - float(row["gap"])
            expect("state", tour_undo=cursor, selected_nodes=2, primary=b)
            request = f"snap {scene} {mode} {clearance}" + (f" {embed}" if embed else "") + suffix
            expect(request, tour_undo=cursor+1, selected_nodes=2, primary=b)
            after = matrix_pair()
            for n, start, end in zip((a, b), before, after):
                assert all(start[key] == end[key] for key in ("x", "y", "z"))
                old = list(map(float, start["o"].split(",")))
                new = list(map(float, end["o"].split(",")))
                assert max(abs(new[i] - old[i]) for i in (0, 2)) < .001
                assert abs(new[1] - old[1] - deltas[n]) < .001
                contact = expect(f"ground {scene} {n} {mode}{suffix}", surface=surface or "bed")
                assert abs(float(contact["gap"]) - targets[n]) < .001, contact
                print("Ground", mode, n, end["o"], contact["point"], contact["height"], flush=True)
            expect(request, tour_undo=cursor+1)
            assert matrix_pair() == after
            expect(f"undo {scene} tour", tour_undo=cursor)
            assert matrix_pair() == before
            expect(f"redo {scene} tour", tour_undo=cursor+1)
            assert matrix_pair() == after
            expect(f"undo {scene} tour", tour_undo=cursor)
        assert matrix_pair() == before
        print("Ground anchors, repeat, undo and redo OK", a, b, flush=True)

    if args.check_ground:
        check_ground(args.check_ground, (
            ("origin", .625, 0, ""), ("base", -.125, 0, "bed"),
            ("origin", .625, 39, "bed"), ("base", -.125, 12.5, ""),
            ("origin", .625, 39, "field"), ("base", -.125, 12.5, "field")))
    if args.check_contact:
        check_ground(args.check_contact, (
            ("contact", .1, 0, ""), ("contact", -.05, 2, "bed"),
            ("contact", -.02, 0, "field")))
    if args.check_group:
        first, second = args.check_group
        expect(f"tool {scene} select")
        expect(f"clear {scene}")
        assert client.request(f"v2 resize {scene} 2") == "v2 error no_selection"
        expect(f"select {scene} {first}")
        selected = expect(f"toggle {scene} {second}", selected_nodes=2, primary=second)
        cursor = int(selected["tour_undo"])

        def poses():
            return [expect(f"transform {scene} {node}") for node in args.check_group]

        before = poses()
        parents = [expect(f"node {scene} {node}")["parent"] for node in args.check_group]
        for verb, values in (("offset", "0 0 0"), ("spin", "0 2 0 360"), ("resize", "1")):
            expect(f"{verb} {scene} {values}", tour_undo=cursor)
            assert poses() == before
        for verb, values in (("offset", "2 3 -1"), ("spin", "0 2 0 18"), ("resize", ".5")):
            expect(f"{verb} {scene} {values}", tour_undo=cursor+1, selected_nodes=2, primary=second)
            after = poses()
            for i, parent in enumerate(parents):
                # When a parent is selected, the child's local pose must stay fixed.
                inherited = parent == str(args.check_group[1-i])
                assert (after[i] == before[i]) == inherited, (verb, before, after)
            expect(f"undo {scene} tour", tour_undo=cursor)
            assert poses() == before
            expect(f"redo {scene} tour", tour_undo=cursor+1)
            assert poses() == after
            expect(f"undo {scene} tour", tour_undo=cursor)
            assert poses() == before
        expect(f"clear {scene}")
        print("Selection gestures, identity edits and exact undo/redo OK", flush=True)
    if args.asset:
        row = registry(args.asset)
        assert row, "asset not registered"
        assert expect(f"resolve {scene} {row['guid']}") == dict(row, next="0")
        if args.asset != "*":
            assert registry(args.asset, encoded=True) == row
        print("Registry", row, flush=True)

    if args.check_presets:
        check_presets(client, expect, scene, map_path)

    # The scene look stays intact across editing modes. Check the full
    # renderer separately so we can detect a stuck editing pass set.
    views = (("lit", "material", "full"), ("matcap", "matcap", "editing"))
    def check_gpu(info):
        # The GPU retires an earlier viewport. Check a settled frame and
        # fetch its pass rows over several subsequent editor frames.
        report = inspect_gpu(client, int(scene))
        frame = report["frame"]
        assert frame < report["read_at"] and report["ms"] > 0, report
        assert report["view"] == info["view"] and report["profile"] == info["profile"], report
        assert report["scale"] == float(info["scale"])
        rows = report["passes"]
        aa = int(expect(f"view {scene}")["aa"])
        custom = any(p["name"] == "MsaaCustomResolve" for p in rows)
        assert (aa == 4) == custom, (info["view"], aa, custom)
        print("Effective AA", info["view"], aa, "custom resolve", custom, flush=True)
        assert any(p["name"] == "Main" and p["ms"] > 0 for p in rows), rows
        assert client.request(f"v2 gpu {scene} {frame} {len(rows)}") == "v2 error invalid_cursor"
        first = expect(f"gpu {scene} {frame} 0", frame=frame, index=0)
        assert unquote(first["name"]) == rows[0]["name"] and float(first["ms"]) == rows[0]["ms"]
        newer = expect(f"gpu {scene}", view=info["view"], profile=info["profile"])
        assert int(newer["frame"]) > frame
        assert client.request(f"v2 gpu {scene} {frame} 0") == "v2 error stale_frame"
        top = sorted(rows, key=lambda x: -x["ms"])[:4]
        print("GPU snapshot", info["view"], frame, report["ms"], len(rows),
              [(p["name"], p["ms"]) for p in top], flush=True)

    ray_scene = None
    checked_profiles = set()
    for mode, layer, profile in views * (6 if args.check_ray_cache else 1):
        if args.check_gpu:
            prior = expect(f"render {scene}")
        expect(f"view {scene} {mode}", view=mode)
        if args.check_gpu:
            # The next acquisition can retire a submission made before
            # this switch. Its metadata must describe that earlier frame.
            timing = expect(f"gpu {scene}")
            if int(timing["frame"]) <= int(prior["frame"]):
                for key in ("view", "profile", "scale"):
                    assert timing[key] == prior[key], (timing, prior)
            print("Switch GPU", mode, timing, flush=True)
        for _ in range(4):
            expect("state")
        info = expect(f"render {scene}", view=mode, terrain=layer, profile=profile)
        print("Restored", info, flush=True)
        if args.check_gpu and profile not in checked_profiles:
            check_gpu(info)
            if mode == "lit":
                # Viewing Options must preserve startup overrides even when
                # the authored AA mode differs from the active renderer.
                aa = expect(f"view {scene}")["aa"]
                panel = f"panel {scene} options"
                with client.work(scene):
                    opened = expect(panel)["open"]
                    expect(panel + " show", open=1)
                    for _ in range(6):
                        expect("state")
                    expect(panel, visible=1, pending=0)
                    expect(f"view {scene}", aa=aa)
                    check_gpu(expect(f"render {scene}"))
                    if opened == "0":
                        expect(panel + " hide", open=0)
                    if aa == "4":
                        expect(f"preview {scene} pass aa 0")
                        settle_aa_switch()
                        expect(f"view {scene}", aa=0)
                        expect(f"preview {scene} lit 1")
                        settle_aa_switch()
                        expect(f"view {scene}", aa=aa)
                        check_gpu(expect(f"render {scene}"))
            checked_profiles.add(profile)
        if profile == "full":
            assert info["enabled"] != "none", info
        else:
            assert info["enabled"] == render["enabled"] and info["scale"] == render["scale"]
        expect(f"view {scene}", ssr=settings["ssr"], bloom=settings["bloom"])
        if args.check_ray_cache:
            # One static world on a ray-query device. New texture slots
            # from a view change should not republish the ray scene.
            current = expect(f"rayscene {scene}", supported=1, ready=1)
            if ray_scene is None:
                ray_scene = current
            for key in ("world_rev", "texture_rev"):
                assert current[key] == ray_scene[key], (mode, key, ray_scene, current)
            print("Ray scene", mode, current, flush=True)

    # Last because framing intentionally moves the primary viewport.
    if args.check_frame:
        expect(f"tool {scene} select")
        expect(f"clear {scene}")
        assert client.request(f"v2 frame {scene}") == "v2 error no_selection"
        assert client.request(f"v2 bounds {scene}") == "v2 error no_selection"
        initial = expect(f"gizmo {scene}", center="none", active=1)
        expect(f"gizmo {scene} space local", axes="local")
        expect(f"gizmo {scene} mode scale", axes="local")
        expect(f"gizmo {scene} space world", space="world", axes="local")
        expect(f"gizmo {scene} mode rotate", axes="world")
        expect(f"gizmo {scene} mode move", axes="world")
        first, second = args.check_frame
        expect(f"select {scene} {first}")
        selected = expect(f"toggle {scene} {second}", selected_nodes=2, primary=second)
        cursor = int(selected["tour_undo"])

        def world(node):
            return expect(f"matrix {scene} {node}", node=node)

        def corners(row):
            return [tuple(map(float, row[k].split(","))) for k in ("min", "max")]

        def check_corners(row):
            box = corners(row)
            for i in range(8):
                point = " ".join(str(box[(i >> j) & 1][j]) for j in range(3))
                expect(f"project {scene} {point}", clip="inside")

        poses = [world(n) for n in args.check_frame]
        group = expect(f"bounds {scene}", scope="selection")
        objects = [corners(expect(f"bounds {scene} {n}", scope=n)) for n in args.check_frame]
        for side, combine in enumerate((min, max)):
            for axis, value in enumerate(corners(group)[side]):
                assert value == combine(obj[side][axis] for obj in objects)
        full = expect(f"bounds {scene} all", scope="all")
        expect(f"gizmo {scene} pivot node", center=poses[1]["o"])
        bounds = expect(f"gizmo {scene} pivot bounds", primary=second, selected_nodes=2)
        camera = expect(f"frame {scene}", target=bounds["center"])
        assert float(camera["far"]) > float(camera["distance"]) > 0
        target = camera["target"].replace(",", " ")
        projection = expect(f"project {scene} {target}", clip="inside")
        assert all(abs(float(v) - .5) < .001 for v in projection["uv"].split(",")), projection
        check_corners(group)
        projected = expect(f"screen {scene}", clip="inside", scope="selection", source="bounds")
        limits = list(map(float, projected["rect"].split(",")))
        assert limits[0] < .5 < limits[2] and limits[1] < .5 < limits[3], projected
        print("Framed selection on screen", projected, flush=True)
        expect("state", tour_undo=cursor)
        # World-space offset also moves a selected descendant through its parent.
        delta_xyz = args.check_frame_delta
        expect(f"offset {scene} {' '.join(map(str, delta_xyz))}", tour_undo=cursor+1)
        for node, before in zip(args.check_frame, poses):
            after = world(node)
            assert all(after[k] == before[k] for k in ("x", "y", "z"))
            for old, new, delta in zip(before["o"].split(","), after["o"].split(","), delta_xyz):
                assert abs(float(old) + delta - float(new)) < .01, (before, after)
        moved = expect(f"bounds {scene}", scope="selection")
        for old, new in zip(corners(group), corners(moved)):
            assert all(abs(a + d - b) < .02 for a, d, b in zip(old, delta_xyz, new))
        changed = expect(f"bounds {scene} all", scope="all")
        overview = expect(f"frame {scene} all")
        for a, b, target in zip(*corners(changed), map(float, overview["target"].split(","))):
            assert abs((a + b) * .5 - target) < .01, (changed, overview)
        print("Frame all after offset", delta_xyz, overview, flush=True)
        check_corners(changed)
        expect(f"undo {scene} tour", tour_undo=cursor)
        assert [world(n) for n in args.check_frame] == poses
        assert expect(f"bounds {scene} all") == full
        assert expect(f"bounds {scene}") == group
        if args.check_pixels:
            # At overview scale a subpixel meshlet can still hit a pixel
            # center. Log complete RGB fingerprints for matched A/B runs
            # instead of assuming they are portable across GPUs or scenes.
            quality = expect(f"preview {scene}")
            previous = expect(f"view {scene}")["view"]
            try:
                for scale in (".5", "1", ".75"):
                    expect(f"preview {scene} quality {scale} 0")
                    for mode in ("unlit", "lods", "matcap"):
                        expect(f"view {scene} {mode}", view=mode)
                        for _ in range(10):
                            expect("state")
                        for _ in range(2):
                            sample = expect(f"pixels {scene} 0 0 1 1", origin="0,0", view=mode,
                                            profile="editing")
                            assert float(sample["scale"]) == float(scale), sample
                            print("Overview pixels", scale, mode, sample["size"], sample["fnv"],
                                  flush=True)
            finally:
                expect(f"preview {scene} quality {quality['scale']} {quality['detail']}")
                expect(f"view {scene} {previous}", view=previous)
        if args.check_gpu:
            for _ in range(6):
                expect("state")
            check_gpu(expect(f"render {scene}"))
        print("Selection and scene bounds, 16 projected corners and restoration OK", flush=True)
        for key in ("mode", "space", "pivot"):
            expect(f"gizmo {scene} {key} {initial[key]}")
        expect(f"clear {scene}")
        print("Gizmo, matrix, pivot, framing and projection OK", camera, projection, flush=True)

    if args.check_hierarchy:
        a, b = args.check_hierarchy
        expect(f"tool {scene} select")
        initial = expect(f"clear {scene}")
        cursor = int(initial["tour_undo"])
        assert client.request(f"v2 group {scene}") == "v2 error no_selection"
        expect(f"select {scene} {a}")
        assert client.request(f"v2 parent {scene}") == "v2 error invalid_hierarchy"
        expect(f"toggle {scene} {b}", selected_nodes=2, primary=b)
        original = expect(f"selection {scene} 0", nodes=f"{a},{b}")
        p = expect(f"node {scene} {a}")["parent"]
        assert p not in ("0", "none"), "choose two movable non-root siblings"
        expect(f"node {scene} {b}", parent=p)

        def matrices():
            return [expect(f"matrix {scene} {n}") for n in (a, b)]

        before = matrices()
        group = expect(f"group {scene}", tour_undo=cursor+1, selected_nodes=1)["primary"]
        expect(f"node {scene} {group}", parent=p, selected=1)
        expect(f"children {scene} {group} 0", parent=group, count=2, next=0, nodes=f"{a},{b}")
        expect(f"children {scene} {group} {a}", count=1, next=0, nodes=b)
        expect(f"children {scene} {group} {b}", count=0, next=0, nodes="none")
        assert client.request(f"v2 children {scene} {p} {a}") == "v2 error invalid_cursor"
        for node in (a, b):
            expect(f"node {scene} {node}", parent=group)
        assert matrices() == before
        outer = expect(f"group {scene}", tour_undo=cursor+2, selected_nodes=1)["primary"]
        expect(f"node {scene} {group}", parent=outer)
        expect(f"children {scene} {outer} 0", parent=outer, count=1, next=0, nodes=group)
        expect(f"node {scene} {outer}", parent=p)
        assert matrices() == before
        expect(f"undo {scene} tour", selected_nodes=1, primary=group, tour_undo=cursor+1)
        expect(f"node {scene} {group}", parent=p)
        expect(f"undo {scene} tour", selected_nodes=2, primary=b, tour_undo=cursor)
        assert expect(f"selection {scene} 0") == original
        assert client.request(f"v2 node {scene} {group}") == "v2 error invalid_node"
        expect(f"redo {scene} tour", selected_nodes=1, primary=group, tour_undo=cursor+1)
        for node in (a, b):
            expect(f"node {scene} {node}", parent=group)
        expect(f"undo {scene} tour", tour_undo=cursor)
        expect(f"parent {scene}", tour_undo=cursor+1, selected_nodes=2, primary=b)
        expect(f"node {scene} {a}", parent=b)
        expect(f"select {scene} {b}")
        expect(f"toggle {scene} {a}")
        assert client.request(f"v2 parent {scene}") == "v2 error invalid_hierarchy"
        expect(f"select {scene} {a}", tour_undo=cursor+1)
        parented = matrices()

        def verify_pose():
            for old, new in zip(before, matrices()):
                for key in ("x", "y", "z", "o"):
                    for x, y in zip(old[key].split(","), new[key].split(",")):
                        assert abs(float(x)-float(y)) < (.002 if key == "o" else .0001), (old, new)

        verify_pose()
        expect(f"unparent {scene}", tour_undo=cursor+2)
        expect(f"node {scene} {a}", parent=0)
        verify_pose()
        expect(f"undo {scene} tour", tour_undo=cursor+1)
        assert matrices() == parented
        expect(f"undo {scene} tour", tour_undo=cursor)
        for node in (a, b):
            expect(f"node {scene} {node}", parent=p)
        assert matrices() == before
        expect(f"clear {scene}")
        print("Hierarchy group, undo, redo, cycle guard, parent, unparent and matrices OK",
              a, b, p, group, flush=True)

    if args.check_hierarchy_batch:
        first, step, count = args.check_hierarchy_batch
        if not step or not 2 <= count <= 512:
            raise ValueError("use a nonzero step and 2 to 512 siblings")
        ids = [str(first + step*i) for i in range(count)]
        expect(f"tool {scene} select")
        initial = expect(f"clear {scene}")
        cursor = int(initial["tour_undo"])
        parent = expect(f"node {scene} {first}")["parent"]
        original = expect(f"children {scene} {parent} 0")
        for i, n in enumerate(ids):
            op = "select" if not i else "toggle"
            expect(f"{op} {scene} {n}", selected_nodes=i+1, primary=n, tour_undo=cursor)
        check_selection(ids, ids[-1])
        group = expect(f"group {scene}", tour_undo=cursor+1, selected_nodes=1)["primary"]
        expect(f"node {scene} {group}", parent=parent)
        for offset in range(0, count, 12):
            prior = ids[offset-1] if offset else "0"
            chunk = ids[offset:offset+12]
            expect(f"children {scene} {group} {prior}", parent=group, count=len(chunk),
                   next=chunk[-1] if offset+12 < count else 0, nodes=",".join(chunk))
        expect(f"undo {scene} tour", selected_nodes=count, primary=ids[-1], tour_undo=cursor)
        check_selection(ids, ids[-1])
        assert expect(f"children {scene} {parent} 0") == original
        for n in (ids[0], ids[count//2], ids[-1]):
            expect(f"node {scene} {n}", parent=parent)
        expect(f"clear {scene}")
        print("Hierarchy batch, ordered child pages and selection undo OK",
              count, first, step, parent, flush=True)

    if args.check_overview:
        expect(f"tool {scene} select")
        initial = expect(f"clear {scene}", selected_nodes=0)
        expect(f"frame {scene} all")
        expect("state")  # Let the viewport publish the new camera.
        rect = ".02 .02 .98 .98"
        first = expect(f"box {scene} 0 {rect}")
        total = int(first["total"])
        assert total > 0, "choose a scene with visible meshes"
        # Probe both ends without walking thousands of pages on large maps.
        seen = set()
        page = first
        for offset in range(0, min(48, total), 12):
            if offset:
                page = expect(f"box {scene} {offset} {rect}", total=total)
            ids = page["nodes"].split(",")
            assert len(ids) == min(12, total - offset) and len(ids) == len(set(ids))
            assert seen.isdisjoint(ids)
            seen.update(ids)
            assert int(page["next"]) == (offset + 12 if offset + 12 < total else 0)
        tail = expect(f"box {scene} {total-1} {rect}", total=total, next=0)
        assert expect(f"box {scene} 0 {rect}") == first
        expect(f"box {scene} {total} {rect}", total=total, nodes="none", next=0)
        assert client.request(f"v2 box {scene} {total+1} {rect}") == "v2 error invalid_cursor"
        assert expect("state") == initial
        expect(f"select {scene} world", selected_nodes=0, primary="none", inspector="world")
        changed = expect(f"marquee {scene} replace {rect}", selected_nodes=total,
                         primary=tail["nodes"], inspector="node")
        actual = expect(f"selection {scene} 0", total=total, primary=changed["primary"],
                        nodes=first["nodes"], next=first["next"])
        expect(f"selection {scene} {total-1}", nodes=tail["nodes"], next=0)
        expect(f"selection {scene} {total}", nodes="none", next=0)
        assert expect(f"marquee {scene} add {rect}") == changed
        assert expect(f"selection {scene} 0") == actual
        assert expect(f"clear {scene}") == initial
        print("Overview", total, changed["primary"], actual["order"], first["nodes"], flush=True)

    if args.check_scatter_history:
        # Last, since the 72-row test necessarily outlives the 50 stored
        # history states. The replay has a private recovery directory.
        expect(f"tool {scene} scatter", tool="scatter", stamps=0)
        expect(f"brush {scene} reset_tip")
        for key, value in (("radius", 4), ("strength", .8), ("spacing", .25)):
            expect(f"brush {scene} {key} {value}")
        x, z = (round(value) for value in args.paint[:2])
        for row in range(72):
            path = [(x - 65 + 2 * (63 - i if row % 2 else i), z - 69 + 2 * row)
                    for i in range(64)]
            points = " ".join(f"{u},{v},1" for u, v in path)
            count = 127 * (row + 1)
            expect(f"paint {scene} line path {points}", stamps=count, changed=127)
            if row in (63, 64, 71):
                query = f"scatter {scene} {path[-1][0]} {path[-1][1]}"
                endpoint = expect(query, preview="ready")
                assert float(endpoint["mask"]) > 0, (row, endpoint)
                nearby = f"nearby {scene} {path[-1][0]} {path[-1][1]} 16"
                placed = expect(nearby, limited=0)
                if int(placed["count"]):
                    assert re.fullmatch("[0-9a-f]{32}", placed["stable"]), placed
                    px, _, pz = map(float, placed["position"].split(","))
                    assert math.dist((px, pz), path[-1]) <= 16.001, placed
                    point = expect(f"nearby {scene} {px} {pz} .01")
                    assert point["stable"] == placed["stable"], point
                else:
                    assert placed["nearest"] == "none", placed
                expect(f"undo {scene} scatter", stamps=count - 127)
                expect(f"redo {scene} scatter", stamps=count)
                assert expect(query) == endpoint, (row, endpoint)
                assert expect(nearby) == placed, (row, placed)
        print("Scatter history 72 rows, 9144 stamps and endpoint redo OK", flush=True)
    if args.check_workspaces:
        # The pointer replay has released the brush. Keep an active lease
        # through all workspace changes, with a second project-only reader.
        assert client.request(f"v2 panel {scene} tools show") == "v2 error active_required"
        with Client(client.socket.getpeername()[1]) as observer, client.work(scene) as owner:
            observer.authenticate(token)
            assert observer.request(f"v2 clear {scene}") == "v2 error locked"
            with observer.work(scene, "background") as job:
                assert owner["project"] == job["project"]
                assert observer.request(f"v2 panel {scene} assets hide") == "v2 error background_only"
                for panel in ("outliner", "tools"):
                    cmd = f"panel {scene} {panel}"
                    initial = expect(cmd)["open"]
                    expect(cmd + " hide", open=0)
                    expect(cmd, open=0, visible=0)
                    expect(cmd + " show", open=1, pending=1)
                    for _ in range(5):
                        if expect(cmd, open=1)["visible"] == "1":
                            break
                    else:
                        raise ValueError(f"{panel} never became visible")
                    if initial == "0":
                        expect(cmd + " hide", open=0)
                assert observer.request(f"v2 undo {scene} channels") == "v2 error background_only"
                changes = f"v2 changes {job['project']} {job['cursor']}"
                x, z = args.paint[:2]
                expect(f"tool {scene} channels")
                brush = f"brush {scene}"
                expect(brush + " reset_tip")
                expect(brush + " layer ecotope")
                expect(brush + " weights 1 0 0")
                expect(brush + " rows 1 0 .5")
                expect(brush + " hardness 1")
                expect(brush + " flow 1")
                before = expect(f"terrain {scene} {x} {z}")
                expect(f"paint {scene} dab {x} {z}")
                after = expect(f"terrain {scene} {x} {z}", mix="0:128,1:127")
                assert after != before
                saved = expect("state")
                tip = expect(brush)
                history = expect(brush + " history")
                for _ in range(4):
                    for mode in ("animation", "graph", "assets", "world"):
                        prior = scene
                        scene = expect(f"workspace {prior} {mode}", workspace=mode, world=1)["scene"]
                        assert prior != scene
                        assert client.request(f"v2 clear {prior}") == "v2 error stale_scene"
                        if mode != "world":
                            assert client.request(f"v2 undo {scene} channels") == "v2 error not_ready"
                            expect(f"pacing {scene}")
                    assert expect("state") == dict(saved, scene=scene)
                    assert expect(f"brush {scene}") == dict(tip, scene=scene)
                    assert expect(f"brush {scene} history") == dict(history, scene=scene)
                    assert expect(f"terrain {scene} {x} {z}") == dict(after, scene=scene)
                expect(f"undo {scene} channels")
                assert expect(f"terrain {scene} {x} {z}") == dict(before, scene=scene)
                expect(f"redo {scene} channels")
                assert expect(f"terrain {scene} {x} {z}") == dict(after, scene=scene)
                expect(f"undo {scene} channels")
                assert "guid=none" in observer.request(changes)
            expect("work", mode="active", owner=owner["session"])
        expect("work", mode="none", owner=0)
        print("Workspace round trips preserved paint, brush and history", after["rgba"],
              after["mix"], flush=True)
    if args.check_windows:
        viewport = f"panel {scene} viewport"
        layout = f"layout {scene}"
        assert client.request(f"v2 {viewport} dock") == "v2 error active_required"
        expect(viewport, open=1, visible=1, separate=1)
        with client.work(scene):
            def place(key, separate):
                cmd = f"panel {scene} {key}"
                action = " detach" if separate else " dock"
                expect(cmd + action, open=1)
                for _ in range(10):
                    state = expect(cmd, open=1)
                    if state["pending"] == "0" and state["visible"] == "1" and (
                            state["separate"] == str(int(separate))):
                        break
                else:
                    raise ValueError((key, action, state))
                expect(cmd + action, open=1, pending=0)
            for key in ("tools", "map", "placement", "particles"):
                cmd = f"panel {scene} {key}"
                initial = expect(cmd)["open"]
                place(key, True)
                expect(viewport, visible=1, separate=1)
                place(key, False)
                if initial == "0":
                    expect(cmd + " hide", open=0)
            expect(f"view {scene} matcap")
            for detached in (True, False, True, False):
                place("viewport", detached)
                for mode in ("quad", "single"):
                    expect(layout + " " + mode, layout=mode)
                    for _ in range(10):
                        size = expect(f"view {scene}")["viewport"]
                        target = expect(f"render {scene}")["target"]
                        if size == target and min(map(int, size.split("x"))) > 128:
                            break
                    else:
                        raise ValueError((mode, detached, size, target))
                    expect(f"ray {scene} .5 .5")
                    expect(f"pixels {scene} .25 .25 .75 .75", view="matcap")
                    print("Window", "detached" if detached else "docked", mode, size, flush=True)
    if args.check_probes:
        probe = f"probe {scene}"
        panel = f"panel {scene} probes"
        initial = expect(probe, armed=0)
        initial_panel = expect(panel)["open"]
        count = int(initial["count"])
        assert client.request(f"v2 {probe} camera") == "v2 error active_required"
        with client.work(scene):
            expect(probe + " arm", armed=1)
            expect("state", tool="probe")
            expect(probe + " set 1.75 9", lift=1.75, radius=9)
            # Check the resolved world positions on a live island viewport.
            for u, v in ((.5, .5), (.65, .62), (.38, .56)):
                pick = expect(f"ray {scene} {u} {v}")
                if pick["hit"] == "miss" or pick["hit"].startswith("bounds"):
                    raise ValueError(f"No contact for {u},{v}: {pick}")
                goal = list(map(float, pick["point"].split(",")))
                goal[1] += 1.75
                row = expect(f"{probe} place {u} {v}", count=count+1, influence=9)
                pos = list(map(float, row["position"].split(",")))
                assert math.dist(pos, goal) < .01, (pos, goal)
                assert client.request(f"v2 {probe} place {u} {v}") == "v2 error duplicate_probe"
                expect(probe, count=count+1, selected=row["selected"])
                print("Probe", pick["hit"], row["selected"], pos, "error m", math.dist(pos, goal),
                      flush=True)
                count += 1
            eye = expect(f"{probe} camera", count=count+1, influence=9)
            expect(f"undo {scene} tour")
            expect(probe, count=count)
            expect(f"redo {scene} tour")
            expect(probe, count=count+1, position=eye["position"])
            for i in range(4):
                expect(f"undo {scene} tour")
                expect(probe, count=count-i)
            expect(probe + " off", armed=0, count=initial["count"])
            if initial_panel == "0":
                expect(panel + " hide", open=0)
        print("Probe placement, camera, duplicate guard, undo/redo passed", flush=True)
    if args.check_pages or args.export_pages:
        pages = f"pages {scene}"
        assert client.request(f"v2 {pages} pause") == "v2 error active_required"
        with client.work(scene):
            expect(f"view {scene} lit")
            initial = expect(pages, pending=0, running=0, total=0)
            expect(f"{pages} hour 11.25", hour=11.25)
            fixed = expect(f"{pages} plan pivot 0 0 fixed 1 64", pages=1, keys=1)
            assert int(fixed["bytes"]) >= 8 * 1024**2
            for level in (2, 3):
                expect(f"{pages} plan pivot {level} 0 solar 2 64", pages=1, keys=10, issue="none")
            large = expect(f"{pages} plan terrain 1 4 solar 2 64", pages=81, keys=10, issue="over_budget")
            assert sum(int(large[k]) for k in ("clear", "storm", "heavy")) == 81
            assert client.request(f"v2 {pages} start terrain 1 4 solar 2 64") == "v2 error over_budget"
            expect(pages, total=0, pending=0, published=initial["published"])
            pin = f"probe {scene}"
            expect(f"{pin} camera")
            expect(f"{pages} plan pins 0 0 solar 1 64", pages=1)
            expect(f"undo {scene} tour")
            expect(f"{pages} plan pins 0 0 solar 1 64", pages=0, issue="no_pages")
            small = expect(f"{pages} plan terrain 1 0 solar 2 64", pages=1, keys=10, issue="none")
            print("Page plans", fixed, large, small, flush=True)
            expect(f"{pages} start terrain 1 0 solar 2 64", total=1, pending=1, running=1)
            expect(f"{pages} pause", running=0, pending=1)
            expect(f"{pages} resume", running=1)

            def complete():
                start = time.monotonic()
                seen = set()
                while time.monotonic() - start < 80:
                    state = expect(pages, total=1, keys=10, issue="none")
                    if state["pending"] == "0":
                        assert state["running"] == "0" and int(state["published"]) > 0, state
                        print("Solar page published", state, "observed keys", sorted(seen),
                              "seconds", round(time.monotonic() - start, 3), flush=True)
                        return
                    assert state["published"] == initial["published"] or state["published"] == "1"
                    seen.add(int(state["key"]))
                    time.sleep(.025)
                raise TimeoutError(f"Page did not publish: {state}, keys {seen}")
            complete()
            if args.export_pages or args.copy_resolution or args.copy_exchange:
                saved = expect(f"{pages} export", published=1)
                assert re.fullmatch(r"bakes/ddgi-[0-9]+", saved["folder"])
                output = args.project_copy / saved["folder"]
                names = (output / "ddgimanifest").read_text().splitlines()
                assert len(names) == 1 and re.fullmatch(r"c1_-?\d+_-?\d+_-?\d+\.ddgipage", names[0])
                payload = (output / names[0]).read_bytes()
                assert len(payload) == int(small["bytes"]) + 120
                assert int.from_bytes(payload[:4], "little") == 0x44444750
                assert int.from_bytes(payload[4:8], "little") == 2
                assert any(payload[120:]), "empty GPU payload"
                print("Solar export", saved, names, len(payload), flush=True)
            else:
                assert client.request(f"v2 {pages} export") == "v2 error project_read_only"
            expect(f"{pages} hour 18.5", pending=0, hour=18.5)
            expect(f"{pages} plan pivot 0 0 fixed 1 64", issue="mixed_schedules")
            expect(f"{pin} camera")
            expect(pages, pending=0)
            expect(f"offset {scene} 0 1 0")
            expect(pages, pending=0)
            expect(f"undo {scene} tour")
            expect(f"undo {scene} tour")
            expect(pages, pending=0)
            expect(f"{pages} refresh", running=1, pending=1)
            complete()
            expect(f"{pages} hour {initial['hour']}")
        print("DDGI pages: budget, local climate, pause, complete, retime, pins, refresh passed", flush=True)
    if args.check_particles:
        lab = f"particle {scene}"
        panel = f"panel {scene} particles"
        expect(lab, nodes=2, links=1, undo=0)
        expect(lab + " node", node=1, type="painted", next=2)
        expect(lab + " link", link=1, to=2)
        assert client.request(f"v2 {lab} stage solo 2") == "v2 error active_required"
        assert client.request(f"v2 {lab} add terrain 2") == "v2 error active_required"
        with client.work(scene):
            initial = expect(panel)["open"]
            if args.check_windows:
                place("particles", True)
            else:
                expect(panel + " show", open=1)
            expect(f"view {scene} lit")

            def preview(kind, count):
                for _ in range(25):
                    state = expect(lab)
                    if state["preview"] != "idle":
                        break
                print("Particles", state, flush=True)
                assert state["preview"] == kind and int(state["sprites"]) == count, state

            expect(lab + " add terrain 2", node=3, type="terrain")
            expect(lab + " undo", nodes=2, redo=1)
            expect(lab + " redo", nodes=3, undo=1)
            preview("ready", 9)
            expect(lab + " add emitter 3", node=4, type="emitter")
            stage = lab + " stage"
            assert client.request(f"v2 {stage} solo 1") == "v2 error invalid_emitter"
            expect(stage + " solo 4", stage="solo", solo=4)
            if args.check_windows:
                place("stage", True)
            expect(stage + " pause", playing=0)
            expect(stage + " restart", tick=0)
            for _ in range(25):
                state = expect(stage, tick=0, playing=0)
                if state["ready"] == "1":
                    break
            else:
                raise RuntimeError(f"No isolated particle target {state}")

            captured = 0

            def stage_image():
                nonlocal captured
                info = expect(stage + " pixels", size="512x320", profile="particles")
                if args.check_pixels:
                    from PIL import Image
                    with Image.open(args.check_pixels / f"particle-{captured}.png") as image:
                        assert image.size == (512, 320)
                        extrema = image.convert("RGB").getextrema()
                        for i, key in enumerate(("min", "max")):
                            assert ",".join(str(pair[i]) for pair in extrema) == info[key]
                    captured += 1
                return info
            empty = stage_image()
            assert empty["min"] == empty["max"], empty
            expect(stage + " step")
            expect(stage, tick=1, playing=0)
            expect(stage + " play", playing=1)
            for _ in range(150):
                if float(expect(stage)["time"]) >= 0.75:
                    break
            still = expect(stage + " pause", playing=0)
            expect(stage, tick=still["tick"])
            frozen = stage_image()
            print("Isolated emitter", still, frozen, flush=True)
            assert frozen["min"] != frozen["max"], frozen
            repeated = stage_image()
            assert (frozen["fnv"], frozen["frame"]) == (repeated["fnv"], repeated["frame"])
            expect(stage + " camera 35 17 4", camera="35,17,4")
            turned = stage_image()
            assert turned["fnv"] != frozen["fnv"], turned
            expect(stage + " camera 0 12 5")
            assert stage_image()["fnv"] == frozen["fnv"]
            expect(stage + " restart", tick=0, playing=0)
            assert stage_image()["fnv"] == empty["fnv"]
            expect(stage + " graph", stage="graph")
            expect(stage + " play")
            for _ in range(150):
                if float(expect(stage)["time"]) >= 0.75:
                    break
            expect(stage + " pause")
            group = stage_image()
            print("Isolated terrain", group, flush=True)
            assert group["min"] != group["max"] and group["fnv"] != frozen["fnv"]
            if args.check_windows:
                place("stage", False)
            expect(stage + " off", stage="off")
            assert client.request("v2 " + stage + " pixels") == "v2 error stage_unavailable"
            expect(lab, undo=2)
            expect(lab + " param 4 rate", value=18)
            expect(lab + " param 4 rate 45", value=45, changed=1)
            expect(lab + " undo", undo=2)
            expect(lab + " param 4 rate", value=18)
            expect(lab + " redo", undo=3)
            expect(lab + " move 3 -32 55", xy="-32,55")
            expect(lab + " undo", undo=3)
            expect(lab + " redo", undo=4)
            expect(lab + " connect 1 4", links=4)
            expect(lab + " insert 1", node=5, type="height")
            expect(lab + " undo", nodes=4, links=4)
            expect(lab + " redo", nodes=5, links=5)
            expect(lab + " link 1", to=5)
            for verb in ("connect 1 4", "connect 5 5", "connect 4 5"):
                assert client.request(f"v2 {lab} {verb}") == "v2 error invalid_link"
            expect(lab, nodes=5, links=5, undo=6)
            preview("limited", 11)
            expect(f"pixels {scene} .25 .25 .75 .75", view="lit")
            expect(lab + " undo", undo=5)
            expect(lab + " insert 2", node=5)
            expect(lab + " param 5 height 900000 999999", changed=1)
            preview("ready", 9)
            for count in reversed(range(7)):
                expect(lab + " undo", undo=count)
            expect(lab, nodes=2, links=1)
            preview("empty", 0)
            if args.check_windows:
                place("particles", False)
            if initial == "0":
                expect(panel + " hide", open=0)
            expect(f"view {scene} matcap")
    if args.check_layout:
        layout = f"layout {scene}"
        assert client.request(f"v2 {layout} focus") == "v2 error active_required"
        expect(layout, layout="single", panels=1)
        with client.work(scene):
            expect(f"view {scene} matcap")
            sizes = {}
            def measure(mode, split, panels):
                initial = expect(f"render {scene}")
                expect(layout + " " + mode, layout=split, panels=panels)
                expect(layout + " " + mode, layout=split, panels=panels)
                for _ in range(6):
                    view = expect(f"view {scene}", view="matcap")
                    extent = tuple(map(int, view["viewport"].split("x")))
                    result = expect(f"render {scene}", view="matcap")
                    target = tuple(map(int, result["target"].split("x")))
                    # TCP reads the resolved target, after internal render scaling.
                    if extent == target:
                        break
                else:
                    raise ValueError((mode, view, result))
                assert sizes.setdefault((split, panels), extent) == extent
                ray = expect(f"ray {scene} .5 .5")
                if ray["hit"] != "miss":
                    reproject(ray["point"].replace(",", " "), (.5, .5), "matcap", extent)
                expect(f"pixels {scene} .45 .45 .55 .55", view="matcap")
                for _ in range(8):
                    expect(f"render {scene}", target=result["target"])
                end = expect(f"render {scene}")
                print("Layout", split, panels, extent, target, "frames", initial["frame"],
                      result["frame"], end["frame"], ray["hit"], flush=True)
            measure("single", "single", 1)
            for mode in ("all", "main"):
                expect(layout + " helpers-" + mode, helpers=mode)
                measure("focus", "single", 0)
                measure("quad", "quad", 0)
                measure("panels", "quad", 1)
                measure("single", "single", 1)
                expect(layout, helpers=mode)
            expect(layout + " helpers-all", helpers="all")
            for full, small in ((("single", 0), ("single", 1)),
                                (("single", 0), ("quad", 0)),
                                (("single", 1), ("quad", 1))):
                assert all(a > b for a, b in zip(sizes[full], sizes[small])), sizes
    return drag_markers


def timing_summary(times):
    p95 = sorted(times)[math.ceil(.95 * len(times)) - 1]
    return (f"n={len(times)} median={statistics.median(times):.3f} "
            f"p95={p95:.3f} max={max(times):.3f} ms")


def profile_summary(text, drag_markers=()):
    """Report inclusive frame cost and nested work separately, including startup."""
    groups = {}
    markers = iter(drag_markers)
    marker = next(markers, None)
    publication = None
    armed = False
    for line in text.splitlines():
        if not line.startswith("[BrushFrame] "):
            continue
        row = dict(re.findall(r"(\w+)=(\S+)", line))
        frame = int(row["frame"])

        def add(group, field):
            groups.setdefault(group, []).append((float(row[field]), frame))

        # render reports the frame counter after it has advanced. The next
        # paint can land in that frame or later after some idle frames.
        if publication is not None:
            if frame != publication:
                raise ValueError(f"missing frame after mixed drag {publication - 1}")
            add("mixed/next_frame", "cpu")
            add("mixed/masks", "masks")
            publication = None
        if marker is not None:
            if frame == marker - 1:
                armed = row["cmd"] == "render"
            if frame >= marker and row["cmd"] != "none":
                if not armed or row["cmd"] != "paint":
                    raise ValueError(f"expected marked mixed drag at frame {frame}")
                armed = False
                add("mixed/frame", "cpu")
                add("mixed/handler", "tcp")
                publication = frame + 1
                marker = next(markers, None)
        add("all", "cpu")
        for field in ("capture", "png", "pixels", "recreate", "demand", "live"):
            if float(row[field]) > 0:
                add(field, field)
        if row["cmd"] != "none":
            add("tcp/" + row["cmd"], "tcp")
        elif row["tool"] != "idle":
            add("pointer/" + row["tool"] + "/" + row["action"], "cpu")
    if not groups:
        raise ValueError("no brush frame trace in the editor log")
    if marker is not None or publication is not None:
        raise ValueError("incomplete mixed drag trace")
    for group, samples in sorted(groups.items()):
        _, frame = max(samples)
        yield f"CPU {group} {timing_summary([ms for ms, _ in samples])} frame={frame}"


def run(args, prefs):
    key = secrets.token_hex(32)
    mode = "tcp-windows" if args.check_windows else "tcp-path" if args.check_path else "tcp"
    if args.check_box:
        mode += "-box"
    env = dict(os.environ, TOURMALINE_EDITOR_PREFS_DIR=prefs,
               TOURMALINE_EDITOR_BRUSH_REPLAY=mode,
               TOURMALINE_EDITOR_TCP_TOKEN=key, SDL_WINDOW_ACTIVATE_WHEN_SHOWN="0")
    env.pop("TOURMALINE_EDITOR_DESKTOP_GUID", None)
    env.pop("TOURMALINE_EDITOR_BRUSH_CAPTURE", None)
    if args.check_reopen:
        # Use the open-dialog dispatch before the first pointer edit. A
        # reload must release the previous world's resources before import.
        env["TOURMALINE_EDITOR_OPEN_AT"] = ";".join(
            f"{frame}:{args.scene.resolve()}" for frame in (24, 48))
        env.pop("TOURMALINE_EDITOR_OPEN_AT2", None)
        env["TOURMALINE_STRICT"] = "1"
    if args.profile and env.get("TOURMALINE_EDITOR_BRUSH_TRACE") != "2":
        env["TOURMALINE_EDITOR_BRUSH_TRACE"] = "1"
    if args.check_pixels:
        args.check_pixels.mkdir(parents=True, exist_ok=False)
        env["TOURMALINE_EDITOR_BRUSH_CAPTURE"] = str(args.check_pixels.resolve())
    exe = args.exe.resolve()
    cmd = [exe, "--project", args.project_copy.resolve(), "--scene", args.scene.resolve(),
           "--editor-tcp", "0", "--editor-tcp-actions", "--matcap=clay"]
    if args.copy_resolution or args.export_pages or args.copy_exchange:
        cmd.append("--editor-tcp-project")
    if args.present:
        cmd.extend(["--present", args.present])
    # Redirect both streams to a fresh log. Never leave a full pipe behind.
    with args.log.open("xb") as log, subprocess.Popen(
            cmd, cwd=exe.parent, env=env, stdin=subprocess.DEVNULL, stdout=log, stderr=log,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as editor:
        try:
            deadline = time.monotonic() + 180
            while time.monotonic() < deadline:
                text = args.log.read_text(encoding="utf-8", errors="replace")
                if "[BrushReplay] PASS ready for TCP" in text:
                    if args.check_windows:
                        assert "[WindowReplay]" in text and "hidden=1" in text
                    if args.check_path:
                        assert all(f"[PenReplay] {tool} hover, pressure, tilt, lift and leave OK" in text
                                   for tool in ("sculpt", "scatter", "channels")), text[-1500:]
                    break
                if editor.poll() is not None:
                    raise RuntimeError(f"replay stopped early, see {args.log}")
                time.sleep(.1)
            else:
                raise TimeoutError("pointer replay did not complete")
            port, = re.findall(r"TOURMALINE_EDITOR_TCP v1 127\.0\.0\.1 (\d+)", text)
            counts = {}
            for tool, initial, changed, restored in re.findall(
                    r"tool=(\w+) cycle=0 before=(\d+) after=(\d+) restored=(\d+) ok", text):
                assert initial == restored and int(changed) > int(initial)
                if tool != "scatter" or args.paint:
                    assert initial == "0", "the map painting fixture must start with no edits"
                counts[tool] = changed
            assert len(counts) == 3, counts
            if args.check_reopen:
                opens = text.count("[Editor] Tour opened: " + str(args.scene.resolve()))
                slots = re.findall(r"\[Editor\] Texture slots: (\d+) registered", text)
                assert opens == 3 and len(slots) == 3 and len(set(slots)) == 1, (opens, slots)
                print("Scene loads", opens, "streamed textures per load", slots[0])
            contacts = {tool: (x, z, value) for tool, x, z, value in re.findall(
                r"\[BrushContact\] (\w+) (\S+) (\S+) (\S+)", text)}
            assert contacts.keys() == {"sculpt", "scatter", "channels"}, contacts
            print("Pointer replay", counts, contacts, flush=True)
            mouse_boxes = {name: row.split() for name, row in re.findall(
                r"\[MarqueeReplay\] (quick|replace|add) ([0-9 ]+)", text)}
            if args.check_box:
                assert mouse_boxes.keys() == {"quick", "replace", "add"}, mouse_boxes.keys()
            markers = re.findall(r"\[BrushMarker\] (\S+) (\S+)", text)
            pins = re.findall(r"\[BrushPin\] ([0-9a-f]{32}) (\d+)", text)
            mouse_pin = None
            assert len(markers) == len(pins) <= 1, (markers, pins)
            if markers:
                rows = re.findall(r"\[BrushValue\] (\d+) (\S+)", text)
                assert [int(i) for i, _ in rows] == list(range(len(rows))), rows
                undo_index, = re.findall(r"\[BrushPinUndo\] (-?\d+)", text)
                mouse_pin = (*markers[0], *pins[0], int(undo_index), [float(v) for _, v in rows])
            if args.check_scatter_focus:
                assert mouse_pin and mouse_pin[-1], "aim the camera at a visible Scatter stroke"
            with Client(int(port)) as client:
                drag_frames = verify(client, key, counts, contacts, mouse_boxes, mouse_pin, args, prefs)
                if args.mixed_drags and len(drag_frames) != args.mixed_drags:
                    raise ValueError("missing mixed drag markers")
            if editor.wait(timeout=180):
                raise RuntimeError(f"editor exit failed, see {args.log}")
            if args.check_pixels:
                check_pointer_history(args.check_pixels)
            if args.profile:
                text = args.log.read_text(encoding="utf-8", errors="replace")
                for line in profile_summary(text, drag_frames):
                    print(line)
        finally:
            if editor.poll() is None:
                editor.terminate()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("project_copy", type=Path)
    parser.add_argument("scene", type=Path)
    parser.add_argument("log", type=Path, help="new file for the editor log")
    parser.add_argument("--profile", action="store_true",
                        help="trace CPU frame, pointer, TCP command and capture costs in milliseconds")
    parser.add_argument("--asset", help="expected registry match for a literal term")
    parser.add_argument("--nodes", type=int, nargs=2)
    parser.add_argument("--range-end", type=int, nargs=2, metavar=("NODE", "COUNT"))
    parser.add_argument("--sample-corner", type=float, nargs=2, metavar=("X", "Z"),
                        help="coarse R16 landscape test at a known grid corner")
    parser.add_argument("--paint", type=float, nargs=4, metavar=("X0", "Z0", "X1", "Z1"))
    parser.add_argument("--check-presets", action="store_true",
                        help="exercise the stock brush presets with --check-path and --paint")
    parser.add_argument("--check-path", action="store_true",
                        help="compare four HID pen contacts via SDL with a single TCP transaction")
    parser.add_argument("--check-pixels", type=Path, metavar="NEW_DIR",
                        help="save pointer captures and compare RGB regions after each TCP action "
                             "(needs Pillow and a stable preview)")
    parser.add_argument("--present", choices=("fifo", "mailbox", "immediate", "relaxed"),
                        help="request a presentation mode and report the active mode on startup")
    parser.add_argument("--check-resolution", action="store_true",
                        help="exercise grid, spacing and channel presets without saving")
    parser.add_argument("--copy-exchange", action="store_true",
                        help="exercise reviewed DCC import into a new terrain and scene in the "
                             "disposable project (needs NumPy and Pillow)")
    parser.add_argument("--copy-resolution", action="store_true",
                        help="also create a new terrain and scene in the disposable project")
    parser.add_argument("--export-pages", action="store_true",
                        help="also save and inspect a new DDGI bake folder in the disposable project")
    parser.add_argument("--check-pages", action="store_true",
                        help="exercise local DDGI page budgeting and solar publication (needs ray queries)")
    parser.add_argument("--check-probes", action="store_true",
                        help="place pinned cubemaps over terrain, verify positions and undo")
    parser.add_argument("--check-particles", action="store_true",
                        help="exercise the scene particle graph and live terrain emitter preview")
    parser.add_argument("--check-windows", action="store_true",
                        help="exercise separate hidden SDL windows and dock return with pen input")
    parser.add_argument("--check-layout", action="store_true",
                        help="exercise fullscreen I and quad V, live pixels and picking")
    parser.add_argument("--check-workspaces", action="store_true",
                        help="round-trip a dirty two-row ecotope stroke through asset workspaces")
    parser.add_argument("--check-pacing", action="store_true",
                        help="switch presentation and FPS limits, then restore and verify the viewport")
    parser.add_argument("--check-gpu", action="store_true",
                        help="read retired GPU pass snapshots across Lit and MatCap (needs timestamps)")
    parser.add_argument("--check-ray-cache", action="store_true",
                        help="require stable RT revisions through six Lit/MatCap cycles "
                             "(static scene with live ray tracing in Lit)")
    parser.add_argument("--check-hierarchy-batch", type=int, nargs=3,
                        metavar=("FIRST", "STEP", "COUNT"),
                        help="move up to 512 sibling IDs in an arithmetic progression")
    parser.add_argument("--check-hierarchy", type=int, nargs=2, metavar=("A", "B"),
                        help="group, move and restore two non-root siblings in the main scene region")
    parser.add_argument("--check-overview", action="store_true",
                        help="sample both ends of a scene-wide rectangle and select all hits")
    parser.add_argument("--check-box", action="store_true",
                        help="match one-frame and two-frame viewport drags and Shift-add over TCP")
    parser.add_argument("--check-foliage", action="store_true",
                        help="expect natural foliage covering most of the central viewport")
    parser.add_argument("--check-frame-delta", type=float, nargs=3, metavar=("X", "Y", "Z"),
                        default=(2, 3, -1), help="replay a measured gizmo translation for --check-frame")
    parser.add_argument("--check-frame", type=int, nargs=2, metavar=("A", "B"),
                        help="frame two movable nodes and verify their world matrices and pivot")
    parser.add_argument("--check-ground", type=int, nargs=2, metavar=("A", "B"),
                        help="snap two independent props over terrain by their origins and bases")
    parser.add_argument("--check-contact", type=int, nargs=2, metavar=("A", "B"),
                        help="snap two static props by their terrain contacts and verify history")
    parser.add_argument("--check-group", type=int, nargs=2, metavar=("A", "B"),
                        help="exercise two movable siblings or a parent and direct child")
    parser.add_argument("--check-scatter-history", action="store_true",
                        help="paint 9144 dabs across 72 rows around --paint and check undo/redo")
    parser.add_argument("--check-operations", action="store_true",
                        help="check the Highlands mixed-operation stroke against the mouse at -415 -8801")
    parser.add_argument("--check-filters", action="store_true",
                        help="verify blocked dabs on a sloped Highlands paint contact above base height")
    parser.add_argument("--check-wiring", action="store_true",
                        help="replace and restore the active default Scatter graph's density link")
    parser.add_argument("--check-scatter-focus", action="store_true",
                        help="cross the Scatter preview window in both directions around --paint")
    parser.add_argument("--check-reopen", action="store_true",
                        help="reload the same .tour twice in strict mode before pointer edits")
    parser.add_argument("--sculpt-session", action="store_true",
                        help="stack and undo 64 Highlands sculpt strokes and verify recovery files")
    parser.add_argument("--paint-session", action="store_true",
                        help="stack and undo 64 mixed World Map strokes on Highlands")
    parser.add_argument("--mixed-drags", type=int, choices=range(1, 129), metavar="RUNS",
                        help="profile 1 to 128 Highlands mixed-operation drags, implies "
                             "--check-operations and --profile")
    parser.add_argument("--wide-paint", type=int, nargs="?", const=1, default=0,
                        choices=range(1, 9), metavar="RUNS",
                        help="exercise multi-tile lines around the first --paint contact "
                             "(1 to 8 per layer within the hidden frame budget)")
    options = parser.parse_args()
    if options.check_pixels:
        if options.check_pixels.exists():
            parser.error("--check-pixels needs a new directory for the pointer captures")
        try:
            from PIL import Image, ImageStat
        except ImportError:
            parser.error("--check-pixels requires Pillow")
    if options.check_reopen and (options.scene.suffix.lower() != ".tour" or
                                 ";" in str(options.scene.resolve())):
        parser.error("--check-reopen needs a .tour path without semicolons")
    if options.sculpt_session and (not options.paint or options.paint[:2] != [-415, -8801]):
        parser.error("--sculpt-session requires the Highlands --paint start at -415 -8801")
    if options.paint_session:
        options.check_operations = True
    if options.mixed_drags:
        options.check_operations = options.profile = True
    if options.check_operations and (not options.paint or options.paint[:2] != [-415, -8801]):
        parser.error("--check-operations requires the Highlands --paint start at -415 -8801")
    if ((options.export_pages or options.copy_exchange) and options.check_resolution
            and not options.copy_resolution):
        parser.error("project writes cannot be combined with read-only resolution testing")
    if options.check_windows:
        options.check_path = True
        if options.check_box:
            parser.error("--check-windows cannot be combined with --check-box")
    if options.check_presets and not (options.paint and options.check_path):
        parser.error("--check-presets requires --paint and --check-path")
    if options.check_workspaces and not options.paint:
        parser.error("--check-workspaces requires --paint")
    if options.check_scatter_history and not options.paint:
        parser.error("--check-scatter-history requires --paint")
    if options.check_wiring:
        options.check_scatter_focus = True
    if options.check_scatter_focus and not options.paint:
        parser.error("--check-scatter-focus requires --paint")
    if options.wide_paint and not options.paint:
        parser.error("--wide-paint requires --paint")
    if options.range_end and not options.nodes:
        parser.error("--range-end requires --nodes")
    if not __debug__:
        parser.error("run without -O so checks are enabled")
    with tempfile.TemporaryDirectory(prefix="editor-tcp-") as directory:
        run(options, directory)
