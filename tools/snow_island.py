# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Build a local SnowIsland demo from a 40 km Cinder Sound terrain directory."""

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess

import numpy as np
from PIL import Image


def grade(source, target):
    """Cut the run in a copy of the heightfield, with raised banks over the patch rim."""
    if source.resolve() == target.resolve():
        raise ValueError("the snow variant needs a separate output directory")
    meta = dict(line.split("=", 1) for line in (source / "terrain.meta").read_text().splitlines())
    if (meta["packing"] != "rg16" or int(meta["worldSize"]) != 40000 or
            int(meta["hTileSize"]) != 10000 or int(meta["hRes"]) != 1024 or
            int(meta["originX"]) != -20000 or int(meta["originZ"]) != -20000):
        raise ValueError("expected Cinder Sound terrain")
    base, span = float(meta["baseY"]), float(meta["range"])
    if not base < 3200 < 3300 < base + span:
        raise ValueError("height range cannot represent the snow run")
    target.mkdir(parents=True, exist_ok=True)
    for path in [source / "terrain.meta", *source.glob("[hm]_??_??.png")]:
        shutil.copyfile(path, target / path.name)
    # Centre and grade match app/src/SnowIsland.h. The run lies inside
    # height tile (1, 1). Samples are at texel centres, including at the seam.
    tile = target / "h_01_01.png"
    with Image.open(tile) as image:
        rgba = np.array(image)
    axis = -10000 + (np.arange(1024) + .5) * (10000 / 1024)
    dx, dz = axis + 875, axis[:, None] + 125
    r = np.hypot(dx, dz)
    original = base + (rgba[..., 0].astype(float) * 256 + rgba[..., 1]) * (span / 65535)

    def smooth(x):
        t = np.clip(x, 0, 1)
        return t * t * (3 - 2 * t)

    bed = 3260 + .32 * dz - .75 + 2.8 * smooth((r - 16) / 13)
    height = bed + (original - bed) * smooth((r - 52) / 65)
    q = np.rint((height - base) * (65535 / span)).astype(np.uint16)
    rgba[..., 0], rgba[..., 1] = q >> 8, q & 255
    Image.fromarray(rgba).save(tile)


def sphere(folder):
    """Single opaque surface with painted stripes to make rolling visible."""
    folder.mkdir(parents=True, exist_ok=True)
    n = 64
    j, i = np.mgrid[0:n+1, 0:2*n+1]
    theta, phi = j.ravel() * (np.pi / n), i.ravel() * (np.pi / n)
    v = np.stack((np.sin(theta) * np.cos(phi), np.cos(theta),
                  np.sin(theta) * np.sin(phi)), axis=1).astype("<f4")
    uv = np.stack((phi / (2 * np.pi), theta / np.pi), axis=1).astype("<f4")
    color = np.tile(np.array([1., .14, .025, 1.], dtype="<f4"), (len(v), 1))
    color[np.abs(v[:, 1]) < .29] = [.024, .085, .20, 1.]
    color[np.abs(np.abs(v[:, 1]) - .29) < .055] = [1., .92, .68, 1.]
    a = (j * (2*n+1) + i)[:-1, :-1]
    b = a + 2*n+1
    indices = np.concatenate((np.stack((a, a+1, b), -1)[1:],
                              np.stack((a+1, b+1, b), -1)[:-1])).astype("<u2").ravel()
    views, accessors, data = [], [], bytearray()
    for k, (array, kind) in enumerate([(v, "VEC3"), (v, "VEC3"), (uv, "VEC2"),
                                       (color, "VEC4"), (indices, "SCALAR")]):
        views.append(dict(buffer=0, byteOffset=len(data), byteLength=array.nbytes))
        accessors.append(dict(bufferView=k, componentType=5123 if kind == "SCALAR" else 5126,
                              count=len(array), type=kind))
        data.extend(array.tobytes())
    accessors[0].update(min=[-1]*3, max=[1]*3)
    material = dict(name="Powder", pbrMetallicRoughness=dict(
        baseColorFactor=[.76, .83, .94, 1.], metallicFactor=0, roughnessFactor=.88))
    primitive = dict(attributes=dict(POSITION=0, NORMAL=1, TEXCOORD_0=2, COLOR_0=3),
                     indices=4, material=0)
    gltf = dict(asset=dict(version="2.0"), scene=0, scenes=[dict(nodes=[0])],
                nodes=[dict(name="Ball", mesh=0)], meshes=[dict(primitives=[primitive])],
                materials=[material], buffers=[dict(uri="SnowBall.bin", byteLength=len(data))],
                bufferViews=views, accessors=accessors)
    (folder / "SnowBall.bin").write_bytes(data)
    (folder / "SnowBall.gltf").write_text(json.dumps(gltf), encoding="utf-8")


def build(args):
    out = args.out.resolve()
    content = out / "content"
    shell = content / "models/BistroShell"
    ball = content / "models/SnowBall"
    grade(args.terrain, out / "terrain")
    shell.mkdir(parents=True, exist_ok=True)
    for path in args.shell.glob("BistroShell.*"):
        shutil.copyfile(path, shell / path.name)
    sphere(ball)
    zones = json.loads(args.zones.read_text(encoding="utf-8"))
    for key in ("bistros", "navigation"):
        zones.pop(key, None)
    zones["snowBumpsCm"] = 18
    zones["daylight"].update(sunAzimuth=72, sunElevation=32, sunColor=[1., .91, .80],
                             manualExposure=.000079, bloomIntensity=.04, skyIntensity=2650,
                             skyColor=[.41, .64, 1.], fogColor=[.53, .68, .86], fogDensity=.00018)
    (out / "zones.json").write_text(json.dumps(zones, indent=2), encoding="utf-8")
    tour = out / "SnowIsland.tour"
    lines = ['reference -root -n 0 -source "models/BistroShell/BistroShell.geometry" '
             '-name "SnowIsland";']
    for i, x in enumerate((-879, -875, -871)):
        lines.append('source -n 0 -p "models/SnowBall/SnowBall.geometry" '
                     f'-name "Roll{i}" -resident -t {x} 3265 -113 0 0 0;')
    tour.write_text("\n".join(lines) + "\n", encoding="utf-8")

    def run(name, *params):
        executable = name + (".exe" if os.name == "nt" else "")
        subprocess.run([args.bin.resolve() / executable, *params], cwd=args.bin, check=True)

    run("Import", ball / "SnowBall.gltf")
    run("Cook", content, "--tour", tour, "--lods", "off", "--lightmap", "off")
    run("Pak", content, "--tour", tour, "--terrain", out / "terrain",
        "--out-pak", out / "SnowIsland.pak")


def play(args):
    out = args.out.resolve()
    app = args.bin.resolve() / ("App.exe" if os.name == "nt" else "App")
    env = {k: v for k, v in os.environ.items() if not k.startswith("TOURMALINE_")}
    env.update(TOURMALINE_SNOW_ISLAND="1", TOURMALINE_BISTRO_TERRAIN_ZONES=str(out / "zones.json"),
               TOURMALINE_TERRAIN_WATER="29", TOURMALINE_TERRAIN_HFSHADOW="full",
               TOURMALINE_AUTO_EXPOSURE="0", TOURMALINE_DDGI="0", TOURMALINE_AA="off",
               TOURMALINE_BENCH_OUTPUT="3840x2160", TOURMALINE_RENDER_SCALE="0.75",
               TOURMALINE_CAM_POS="-874,3270,-106", TOURMALINE_CAM_FWD="-.06,-.45,-.89")
    subprocess.run([app, "--pak", out / "SnowIsland.pak", "--lean"], cwd=app.parent,
                   env=env, check=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--play", action="store_true", help="play an existing local build")
    parser.add_argument("--terrain", type=Path)
    parser.add_argument("--zones", type=Path)
    parser.add_argument("--shell", type=Path)
    parser.add_argument("--bin", type=Path, default=Path("out/build/x64-Release"))
    options = parser.parse_args()
    if options.play:
        play(options)
    elif options.terrain and options.zones and options.shell:
        build(options)
    else:
        parser.error("building requires --terrain, --zones and --shell")
