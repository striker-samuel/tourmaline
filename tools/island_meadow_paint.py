"""Paint a dense pasture into the island's ECO2 table, before cooking.

Run on a copy of the source terrain folder. The brush only occupies unpainted,
open ground. The existing meadow placement rules also apply to this row.
"""
import argparse
import json
from pathlib import Path
import re
import struct

import cv2
import numpy as np


RUN = np.dtype([("n", "<u4"), ("mix", "u1", 8)])
NAME = b"Dense meadow"
# A little moisture between open dry pasture and sedge habitat. The terrain
# and grass shaders blend the damp meadow response continuously across rows.
SURFACE = bytes([0, 26])


def grass_graph(graph):
    """Keep authored shoreline, renderer, seed and sprite size intact."""
    nodes = graph["nodes"]
    cover, = (n for n in nodes if n.get("name") == "grassCover")
    scatter, = (n for n in nodes if n["type"] == "TerrainScatter")
    renderer, = (n for n in nodes if n["type"] == "GpuMeshInstances")
    # Increase the meadow response. Counterbalance the extra lanes on the
    # dry strand and marsh, where the old clump density was intentional.
    cover["values"]["value"] = 4.
    scatter["values"].update(meadow=1., heath=.015, wetland=.006)
    renderer["values"].update(meadowPockets=1., cardDensity=6.)
    return graph


def stamp(mix, bgra, dx, dz, radius, row):
    """Use world coordinates across tile boundaries. Leave crowns and holes intact."""
    r = np.hypot(dx, dz) / radius
    r += .057 * np.sin(.041 * dx + .025 * dz) + .035 * np.cos(.057 * dz - .017 * dx)
    t = np.clip((.9 - r) / .32, 0., 1.)
    weight = np.rint(255 * t*t*(3 - 2*t)).astype("u1")
    open_ground = (bgra[:, :, 1] == 0) & (bgra[:, :, 3] >= 128)
    select = open_ground & (weight > 0) & ~mix[:, :, 4:].any(axis=2)
    mix[select] = 0
    mix[select, 0] = row
    mix[select, 4] = weight[select]
    return int(np.count_nonzero(select))


def paint(folder, x, z, radius):
    if not np.isfinite([x, z, radius]).all() or radius <= 0:
        raise ValueError("Expected finite position and positive radius")
    meta = dict(line.split("=", 1) for line in (folder / "terrain.meta").read_text().splitlines() if "=" in line)
    block = float(meta["gBlock"])
    table = folder / "ecotopes.bin"
    data = table.read_bytes()
    magic, blocks, side, count, base, _, _ = struct.unpack_from("<4sIIB3B", data)
    if magic != b"ECO2" or blocks*block != float(meta["worldSize"]) or base >= count or count >= 32:
        raise ValueError("Expected island ECO2 table with meadow binding and spare row")
    pos = 16
    for _ in range(count):
        length = data[pos]
        if data[pos+1:pos+length+1] == NAME:
            raise ValueError("Dense meadow already painted")
        pos += length + 3
    output = bytearray(data[:pos])
    output[12] += 1
    output.extend(bytes([len(NAME)]) + NAME + SURFACE)
    changed = {}
    axis = (np.arange(side) + .5) * block / side
    for tile in range(blocks * blocks):
        j, i = divmod(tile, blocks)
        dx = float(meta["originX"]) + i * block - x
        dz = float(meta["originZ"]) + j * block - z
        start = pos
        size, = struct.unpack_from("<I", data, pos)
        pos += 4
        if size not in (0, side * side):
            raise ValueError("Invalid tile size")
        remaining = size
        while remaining:
            n, = struct.unpack_from("<I", data, pos)
            if not 0 < n <= remaining:
                raise ValueError("Invalid paint run")
            remaining -= n
            pos += RUN.itemsize
        if -radius-block < dx < radius and -radius-block < dz < radius:
            mask = cv2.imread(str(folder / f"m_{i:02}_{j:02}.png"), cv2.IMREAD_UNCHANGED)
            if mask is None or mask.shape != (side, side, 4):
                raise ValueError("Missing or incompatible terrain mask")
            if size:
                runs = np.frombuffer(data[start+4:pos], RUN)
                mix = np.repeat(runs["mix"], runs["n"], axis=0).reshape(side, side, 8)
            else:
                mix = np.zeros((side, side, 8), "u1")
            edited = stamp(mix, mask, dx + axis, dz + axis[:, None], radius, count)
            if edited:
                changed[i, j] = edited
                flat = mix.reshape(-1, 8)
                first = np.r_[0, np.flatnonzero(np.any(flat[1:] != flat[:-1], axis=1)) + 1]
                runs = np.empty(len(first), RUN)
                runs["n"] = np.diff(np.r_[first, len(flat)])
                runs["mix"] = flat[first]
                output.extend(struct.pack("<I", len(flat)) + runs.tobytes())
                continue
        output.extend(data[start:pos])
    if pos != len(data) or not changed:
        raise ValueError("Unexpected trailing data or no open meadow in brush")
    rules = folder / "ecotopes.placement"
    def inherit(match):
        line = match[0]
        return f"{line} {count}" if str(base) in line.rsplit('"', 1)[1].split() else line
    placement = re.sub(r'^rule "[^"]+"[ \d]+$', inherit, rules.read_text(encoding="utf-8"), flags=re.M)
    source = Path(__file__).parent / "procedurals" / "island_surface.procedural.meta"
    guid = dict(line.split("=", 1) for line in source.read_text().splitlines())["guid"]
    surface = folder / "effects" / (guid + ".procedural")
    graph = grass_graph(json.loads(surface.read_text(encoding="utf-8")))
    table.write_bytes(output)
    rules.write_bytes(placement.encode("utf-8"))
    surface.write_bytes((json.dumps(graph, indent=2) + "\n").encode("utf-8"))
    return changed


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("terrain", type=Path)
    parser.add_argument("--x", type=float, default=-3992.)
    parser.add_argument("--z", type=float, default=7008.)
    parser.add_argument("--radius", type=float, default=220.)
    args = parser.parse_args()
    print("Painted terrain texels by tile", paint(args.terrain, args.x, args.z, args.radius))
