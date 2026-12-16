#!/usr/bin/env python3
# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Emit a rectangular grid or a repeating Bistro tile as a .tour scene.

The grid scene carries the project's PRIMARY (.geometry) root reference
first (the recipe resolver's packer input) and then one non-root
`reference` line per cell, each with its own placeholder transform.
A referenced `.tour` scene is inlined per occurrence by
ApplySceneReferences, so the cell cost is a FULL copy of that scene
(nodes + pool rows), not a lightweight GPU instance.

  python tools/tour_grid.py \
      --source content/scenes/Sponza.tour \
      --root-source content/models/Sponza/Sponza.geometry \
      --columns 4 --rows 4 --spacing-x 40 --spacing-z 40 \
      --output ../Sponza/content/scenes/SponzaGrid.tour

For a fixed detail area, pass --project-root, --proxy-source (a
project-relative HlodBake glTF) and --detail-radius. Far cells share
one mesh in a generated sibling glTF. Import that file before cooking.
The rectangular grid keeps an extra primary root at the origin.
--layout bistro uses that root as one of its cells and rotates the
other three blocks of a repeating tile by 90, 180 and 270 degrees.
--span-km clips the repeating pattern to a square in world XZ instead
of counting rows along its rotated axes. It selects by source pivot.
--far-source and --far-radius combine whole distant 4x4 Bistro groups
in a second glTF. Import both generated files before cooking.
The default split is fixed at cook time. For a live pool, replace
--detail-radius with --detail-pool 5 and use the Bistro detail provider.
"""
from __future__ import annotations

import argparse
import base64
import json
import math
import struct
import sys
import tempfile
from contextlib import contextmanager
from pathlib import Path


def parser():
    p = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--source", required=True,
                   help="project-relative .tour scene (or .geometry) to "
                        "reference once per cell")
    p.add_argument("--root-source", default=None,
                   help="project-relative .geometry for the scene's -root "
                        "reference (the packer's primary input); omit only "
                        "when --source is already that geometry")
    p.add_argument("--proxy-source", type=Path,
                   help="project-relative HlodBake .gltf for cells outside the detail area")
    p.add_argument("--far-source", type=Path,
                   help="second, coarser HlodBake .gltf for complete distant 4x4 Bistro groups")
    p.add_argument("--far-radius", type=float, metavar="METRES",
                   help="use --far-source beyond this XZ radius, keeping partial groups intact")
    p.add_argument("--detail-pool", type=int, metavar="SLOTS",
                   help="Bistro live mode: retain all proxy pivots and add recyclable full "
                        "sources. Replaces the fixed --detail-radius. Requires a far batch.")
    p.add_argument("--project-root", type=Path, help="output project containing --proxy-source")
    p.add_argument("--detail-radius", type=float, metavar="METRES",
                   help="keep full sources within this XZ radius of the grid origin "
                        "(fixed at authoring time, requires --proxy-source)")
    p.add_argument("--layout", choices=("rectangular", "bistro"), default="rectangular",
                   help="Bistro uses a fixed four-block tile and even grid dimensions")
    p.add_argument("--span-km", type=float, metavar="KM",
                   help="Bistro only, world-space square side in kilometres "
                        "(alternative to --columns and --rows)")
    p.add_argument("--columns", type=int,
                   help="cells along +X (default 1000)")
    p.add_argument("--rows", type=int,
                   help="cells along +Z (default 1000)")
    p.add_argument("--spacing-x", type=float,
                   help="X distance between cell origins, metres (default 40)")
    p.add_argument("--spacing-z", type=float,
                   help="Z distance between cell origins, metres (default 40)")
    p.add_argument("--origin-y", type=float, default=0.0,
                   help="cell origin Y, metres (default 0)")
    p.add_argument("--name-prefix", default="Cell",
                   help="placeholder name prefix (default Cell)")
    p.add_argument("--instance", action="store_true",
                   help="mark each cell as a hierarchical scene instance "
                        "(`-instance`): a shared prototype + per-cell placement, "
                        "not a full inline copy (requires the loader to consume it)")
    p.add_argument("--output", required=True, type=Path,
                   help="destination .tour path")
    p.add_argument("--dry-run", action="store_true",
                   help="print the plan without writing the scene")
    return p


# Metres in the original Bistro glTF frame, yaw in positive Y quarter turns.
# Fit against the XZ footprint including the projecting waterfront. The tile
# basis vectors are perpendicular and the four copies rotate about their own
# source origins. See docs/gpu_scene_hlod.md for the seam check.
BISTRO_U = (154, -55)
BISTRO_V = (-BISTRO_U[1], BISTRO_U[0])
BISTRO_TILE = (((0, 0, 0), (77, -38, 3)), ((38, 77, 1), (115, 39, 2)))


def bistro_placement(row, col):
    """Signed cell indices relative to the primary root. Return X, Z and yaw."""
    i, u = divmod(col, 2)
    j, v = divmod(row, 2)
    x, z, turns = BISTRO_TILE[v][u]
    return (x + i * BISTRO_U[0] + j * BISTRO_V[0],
            z + i * BISTRO_U[1] + j * BISTRO_V[1], turns)


def bistro_window(half):
    """Conservative cell count for a clipped square, including off-center pivots."""
    # Invert the orthogonal tile basis. A protruding subcell can bring
    # a pivot inside the square even when the tile origin falls outside.
    reach = max(max(abs(x), abs(z)) for row in BISTRO_TILE for x, z, _ in row)
    u, v = BISTRO_U
    limit = math.ceil((half + reach) * (abs(u) + abs(v)) / (u * u + v * v))
    return 4 * (limit + 1)


def cells(args):
    half = args.span_km * 500 if args.span_km is not None else None
    for row in range(args.rows):
        j = row - args.rows // 2
        for col in range(args.columns):
            i = col - args.columns // 2
            if args.layout == "bistro":
                x, z, turns = bistro_placement(j, i)
                if half is not None and not (-half <= x < half and -half <= z < half):
                    continue
            else:
                x = (col - (args.columns - 1) * 0.5) * args.spacing_x
                z = (row - (args.rows - 1) * 0.5) * args.spacing_z
                turns = 0
            yield row, col, x, z, turns


def proxy_node(name, x, y, z, turns):
    node = {"name": name, "mesh": 0, "translation": [x, y, z]}
    if turns:
        angle = turns * math.pi / 4
        node["rotation"] = [0, math.sin(angle), 0, math.cos(angle)]
    return node


@contextmanager
def staged_text(output):
    """Keep the old output intact if generation fails."""
    with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", newline="\n",
                                     dir=output.parent, delete=False) as f:
        tmp = Path(f.name)
        try:
            yield f
            f.close()
            tmp.replace(output)
        finally:
            f.close()
            tmp.unlink(missing_ok=True)


def load_proxy(root, source, name):
    path = (root / source).resolve()
    relative = path.relative_to(root.resolve())
    model = json.loads(path.read_text(encoding="utf-8"))
    if (not isinstance(model, dict) or not isinstance(model.get("asset"), dict) or
            model["asset"].get("generator") != "Tourmaline HlodBake" or
            not isinstance(model.get("meshes"), list) or len(model["meshes"]) != 1):
        raise ValueError("expected one HlodBake mesh")
    batch = relative.with_name(relative.stem + "_" + name + ".gltf")
    output = root / batch
    if output.exists():
        existing = json.loads(output.read_text(encoding="utf-8"))
        if (not isinstance(existing, dict) or not isinstance(existing.get("asset"), dict) or
                existing["asset"].get("generator") != "Tourmaline tour_grid"):
            raise ValueError(f"refusing to overwrite {output}")
    return model, batch


GROUP = 4


def yaw_pair(x, z, turns):
    return ((x, z), (z, -x), (-x, -z), (-z, x))[turns]


def bake_group(model, source):
    """Replicate the HlodBake interleaved mesh, preserving UVs and winding."""
    vertex = struct.Struct("<8f")
    index = struct.Struct("<I")
    try:
        buffer, = model["buffers"]
        vb, ib = model["bufferViews"]
        pos, normal, uv, indices = model["accessors"]
        count = pos["count"]
        blob = source.with_suffix(".bin").read_bytes()
        if (buffer["uri"] != source.with_suffix(".bin").name or
                buffer["byteLength"] != len(blob) or vb["buffer"] != 0 or ib["buffer"] != 0 or
                vb["byteStride"] != vertex.size or vb.get("byteOffset", 0) != 0 or
                vb["byteLength"] != count * vertex.size or
                [a["bufferView"] for a in model["accessors"]] != [0, 0, 0, 1] or
                [a["type"] for a in model["accessors"]] != ["VEC3", "VEC3", "VEC2", "SCALAR"] or
                any(a["componentType"] != 5126 for a in (pos, normal, uv)) or
                [a["byteOffset"] for a in (pos, normal, uv)] != [0, 12, 24] or
                [a["count"] for a in (normal, uv)] != [count, count] or
                indices["componentType"] != 5125 or count <= 0 or
                indices.get("byteOffset", 0) != 0 or ib["byteLength"] != indices["count"] * index.size or
                indices["count"] % 3 or ib["byteOffset"] != count * vertex.size or
                len(blob) != count * vertex.size + indices["count"] * index.size):
            raise ValueError("unexpected HlodBake mesh layout")
    except (IndexError, KeyError, TypeError) as exc:
        raise ValueError("invalid HlodBake mesh metadata") from exc
    corners = [i for i, in index.iter_unpack(blob[ib["byteOffset"]:])]
    if not corners or max(corners) >= count:
        raise ValueError("invalid HlodBake indices")
    vertices, faces = bytearray(), bytearray()
    source_vertices = memoryview(blob)[:ib["byteOffset"]]
    for row in range(GROUP):
        for col in range(GROUP):
            tx, tz, turns = bistro_placement(row, col)
            base = len(vertices) // vertex.size
            for x, y, z, nx, ny, nz, u, v in vertex.iter_unpack(source_vertices):
                x, z = yaw_pair(x, z, turns)
                nx, nz = yaw_pair(nx, nz, turns)
                vertices.extend(vertex.pack(x + tx, y, z + tz, nx, ny, nz, u, v))
            for i in corners:
                faces.extend(index.pack(base + i))
    for a in model["accessors"]:
        a["count"] *= GROUP * GROUP
    # Bound the rounded float32 positions actually stored in the mesh.
    lo, hi = [math.inf] * 3, [-math.inf] * 3
    for values in vertex.iter_unpack(vertices):
        for axis in range(3):
            lo[axis] = min(lo[axis], values[axis])
            hi[axis] = max(hi[axis], values[axis])
    pos.update(min=lo, max=hi)
    vb.update(byteLength=len(vertices))
    ib.update(byteOffset=len(vertices), byteLength=len(faces))
    # Keep one atomic glTF output alongside the input atlas.
    encoded = base64.b64encode(vertices + faces).decode("ascii")
    model["buffers"] = [{"byteLength": len(vertices) + len(faces),
                         "uri": "data:application/octet-stream;base64," + encoded}]


def far_groups(args):
    """Only combine whole groups outside the near radius and inside the crop."""
    counts = {}
    for row, col, x, z, _ in cells(args):
        if math.hypot(x, z) > args.far_radius:
            key = ((row - args.rows // 2) // GROUP, (col - args.columns // 2) // GROUP)
            counts[key] = counts.get(key, 0) + 1
    return {key for key, n in counts.items() if n == GROUP * GROUP}


def proxy_batch(root, model, batch, placements):
    """Keep the repeated exterior in one mesh shared by all its placements."""
    model["nodes"] = placements
    model["scenes"] = [{"nodes": list(range(len(placements)))}]
    model["asset"]["generator"] = "Tourmaline tour_grid"
    output = root / batch
    with staged_text(output) as f:
        json.dump(model, f, indent=2, allow_nan=False)
        f.write("\n")
    print(f"tour_grid: import {output} before cooking")
    return batch.with_suffix(".geometry").as_posix()


def main(argv=None):
    args = parser().parse_args(argv)
    tiled = args.layout == "bistro"
    if args.detail_pool is not None:
        if (not tiled or not args.far_source or not args.proxy_source or
                args.detail_radius is not None or not 1 <= args.detail_pool <= 64):
            print("tour_grid: --detail-pool requires 1..64 slots, both Bistro proxies "
                  "and no fixed --detail-radius", file=sys.stderr)
            return 2
        args.detail_radius = 0
    if args.span_km is not None:
        if (not tiled or args.columns is not None or args.rows is not None or
                not math.isfinite(args.span_km * 500 * sum(map(abs, BISTRO_U))) or
                args.span_km <= 0):
            print("tour_grid: use a finite positive --span-km with --layout bistro "
                  "and omit row/column counts", file=sys.stderr)
            return 2
        args.columns = args.rows = bistro_window(args.span_km * 500)
    if args.columns is None:
        args.columns = 1000
    if args.rows is None:
        args.rows = 1000
    if args.columns <= 0 or args.rows <= 0:
        print("tour_grid: --columns/--rows must be positive", file=sys.stderr)
        return 2
    if tiled and (args.columns % 2 or args.rows % 2 or args.origin_y != 0 or
                  args.spacing_x is not None or args.spacing_z is not None or
                  not args.source.lower().endswith(".geometry") or
                  args.root_source not in (None, args.source)):
        print("tour_grid: Bistro requires even dimensions, one .geometry source, "
              "origin Y=0 and the built-in spacing", file=sys.stderr)
        return 2
    if args.spacing_x is None:
        args.spacing_x = 40.0
    if args.spacing_z is None:
        args.spacing_z = 40.0
    if (args.proxy_source is None) != (args.detail_radius is None):
        print("tour_grid: specify --proxy-source and --detail-radius together", file=sys.stderr)
        return 2
    if args.proxy_source is not None and (
        args.project_root is None or args.proxy_source.is_absolute() or
        args.proxy_source.suffix.lower() != ".gltf" or args.instance or
        not math.isfinite(args.detail_radius) or args.detail_radius < 0 or
        not math.isfinite(args.spacing_x) or not math.isfinite(args.spacing_z) or
        not math.isfinite(args.origin_y) or args.output.suffix.lower() != ".tour"
    ):
        print("tour_grid: expected --project-root, HlodBake .gltf, .tour output, "
              "flat references, finite coordinates and nonnegative radius",
              file=sys.stderr)
        return 2
    if not args.source.lower().endswith((".tour", ".geometry", ".gltf", ".glb")):
        print("tour_grid: --source must be a .tour scene or model artifact",
              file=sys.stderr)
        return 2
    root_source = args.root_source
    if not root_source:
        if not args.source.lower().endswith(".geometry"):
            print("tour_grid: --root-source is required when --source is not "
                  "a .geometry (the recipe resolver takes references[0] as "
                  "the packer's primary input)", file=sys.stderr)
            return 2
        root_source = args.source

    dimensions = (f"{args.span_km:g} km square" if args.span_km is not None
                  else f"{args.columns} x {args.rows}")
    groups = set()
    if args.far_source is not None or args.far_radius is not None:
        if (not tiled or not args.proxy_source or not args.far_source or
                args.far_source.is_absolute() or args.far_source.suffix.lower() != ".gltf" or
                args.far_radius is None or not math.isfinite(args.far_radius) or
                args.far_radius <= args.detail_radius):
            print("tour_grid: --far-source requires Bistro with a proxy and a larger "
                  "finite --far-radius", file=sys.stderr)
            return 2
    if args.proxy_source:
        try:
            model, batch = load_proxy(args.project_root, args.proxy_source, args.output.stem)
            if args.far_source:
                far, far_batch = load_proxy(args.project_root, args.far_source, args.output.stem)
                if batch == far_batch:
                    raise ValueError("use distinct near and far proxy sources")
                bake_group(far, args.project_root / args.far_source)
                groups = far_groups(args)
                if args.detail_pool and (not groups or (0, 0) in groups):
                    raise ValueError("live detail requires both complete far groups and single cells")
        except (ValueError, OSError) as exc:
            print(f"tour_grid: {exc}", file=sys.stderr)
            return 2

    if args.detail_pool:
        # The primary batch owns every individual pivot, including the origin.
        root_source = batch.with_suffix(".geometry").as_posix()
    if args.dry_run:
        count = (sum(1 for _ in cells(args)) if args.span_km is not None
                 else args.rows * args.columns)
        print(f"tour_grid: {dimensions} = {count} cells")
        if args.proxy_source:
            if args.detail_pool:
                print(f"  live   : {args.detail_pool} recyclable detail slots")
            else:
                print(f"  proxy  : {args.proxy_source} beyond {args.detail_radius:g} m")
        if args.far_source:
            print(f"  far    : {len(groups)} groups of {GROUP * GROUP} blocks")
        print(f"  root   : {root_source}")
        print(f"  source : {args.source}")
        if tiled:
            print(f"  tiles  : XZ basis {BISTRO_U}, {BISTRO_V} m, including the primary root")
        else:
            print(f"  extent : {args.columns * args.spacing_x:.1f} x "
                  f"{args.rows * args.spacing_z:.1f} m")
        print(f"  output : {args.output}")
        return 0

    args.output.parent.mkdir(parents=True, exist_ok=True)
    written = 0
    proxies = []
    distant = []
    with staged_text(args.output) as f:
        f.write(f"//Name: {args.output.name}\n")
        f.write("//Generated by tools/tour_grid.py\n")
        f.write(f"reference -root -n 0 -source \"{root_source}\" "
                f"-name \"{args.name_prefix}Root\";\n")
        f.write("fileInfo -k \"application\" -v \"tourmaline-tour\";\n")
        f.write("fileInfo -k \"product\" -v \"Tourmaline\";\n")
        f.write("fileInfo -k \"version\" -v \"1\";\n")
        for slot in range(args.detail_pool or 0):
            f.write(f'source -n 0 -p "{args.source}" -name "{args.name_prefix}Detail{slot}" '
                    '-resident;\n')
        for row, col, x, z, turns in cells(args):
            written += 1
            if tiled and not args.detail_pool and x == z == 0:
                continue  # already emitted as the primary source
            name = f"{args.name_prefix}_{row:04d}_{col:04d}"
            if groups:
                j, v = divmod(row - args.rows // 2, GROUP)
                i, u = divmod(col - args.columns // 2, GROUP)
                if (j, i) in groups:
                    if u == v == 0:
                        distant.append(proxy_node(name, x, 0, z, 0))
                    continue
            if args.proxy_source and (args.detail_pool or math.hypot(x, z) > args.detail_radius):
                proxies.append(proxy_node(name, x, args.origin_y, z, turns))
                continue
            inst = " -instance" if args.instance else ""
            rotation = f" 0 {turns * 90} 0" if turns else ""
            f.write(f'reference{inst} -n 0 -source "{args.source}" -name "{name}" '
                    f'-t {x:g} {args.origin_y:g} {z:g}{rotation};\n')
        if proxies:
            geometry = proxy_batch(args.project_root, model, batch, proxies)
            if not args.detail_pool:
                f.write(f'source -n 0 -p "{geometry}" -name "{args.name_prefix}Exterior" -resident;\n')
        if distant:
            geometry = proxy_batch(args.project_root, far, far_batch, distant)
            f.write(f'source -n 0 -p "{geometry}" -name "{args.name_prefix}Far" -resident;\n')
    if args.proxy_source:
        grouped = len(distant) * GROUP * GROUP
        detail = (f"{args.detail_pool} live slots" if args.detail_pool else
                  f"{written - len(proxies) - grouped} detail cells")
        print(f"tour_grid: {detail}, {len(proxies)} "
              f"proxy cells, {grouped} far cells in {len(distant)} groups")
    print(f"tour_grid: wrote {written} cells ({dimensions}) to {args.output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
