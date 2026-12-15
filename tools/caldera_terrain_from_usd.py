#!/usr/bin/env python3
# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""caldera_terrain_from_usd: raster the terrain "height" meshes DIRECTLY from
the USD section assemblies into the terrain system's H-tiles + S-masks.

Replaces the broken stitcher (caldera_terrain_heightfield.py --stitch ->
island.height.png -> caldera_terrain_tiles.py). That pipeline normalized each
section independently, stitched them last-wins, and left 42 m seams. This tool
samples each section's canonical `height` grid in WORLD space (the assembly's
composed local-to-world transform) and writes the H/S tiles in one pass.

Run with the OpenUSD python (needs pxr):
  <usd_root>/python/python.exe tools/caldera_terrain_from_usd.py \
      --caldera-root G:/caldera_test/caldera \
      --out G:/caldera_test/terrain_src \
      [--world-size 4096] [--block 256] [--htile 1024] [--hres 1024] \
      [--origin-x <m>] [--origin-z <m>]
"""
from __future__ import annotations

import argparse
import glob
import math
import os
import struct
import sys
import zlib
from pathlib import Path

from pxr import Usd, UsdGeom, Gf


def _png_chunk(typ: bytes, data: bytes) -> bytes:
    return (struct.pack(">I", len(data)) + typ + data
            + struct.pack(">I", zlib.crc32(typ + data) & 0xFFFFFFFF))


def write_png_rgba(path: Path, w: int, h: int, rows: list[bytes]) -> None:
    raw = b"".join(b"\x00" + rows[y] for y in range(h))
    png = (b"\x89PNG\r\n\x1a\n"
           + _png_chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
           + _png_chunk(b"IDAT", zlib.compress(raw, 6))
           + _png_chunk(b"IEND", b""))
    path.write_bytes(png)


def discover_assemblies(caldera_root: Path) -> list[Path]:
    island = caldera_root / "map_source" / "prefabs" / "br" / "wz_vg" / "mp_wz_island"
    files: list[Path] = []
    for season in ("season_4", "season_5"):
        for p in sorted((island / "superterrrain" / season).glob("st_*.usd")):
            if ".terrain" in p.name or ".splined_models" in p.name:
                continue
            files.append(p)
    return files


class Section:
    __slots__ = ("minx", "miny", "spx", "spy", "nx", "ny", "h")

    def __init__(self, minx, miny, spx, spy, nx, ny, h):
        self.minx = minx; self.miny = miny
        self.spx = spx; self.spy = spy
        self.nx = nx; self.ny = ny
        self.h = h  # list[float|None], row-major ny*nx

    def sample(self, x, y):
        # bilinear over the world grid; None outside / at holes
        gx = (x - self.minx) / self.spx
        gy = (y - self.miny) / self.spy
        x0 = int(math.floor(gx)); y0 = int(math.floor(gy))
        if x0 < 0 or y0 < 0 or x0 >= self.nx - 1 or y0 >= self.ny - 1:
            return None
        fx = gx - x0; fy = gy - y0
        v00 = self.h[y0 * self.nx + x0]; v10 = self.h[y0 * self.nx + x0 + 1]
        v01 = self.h[(y0 + 1) * self.nx + x0]; v11 = self.h[(y0 + 1) * self.nx + x0 + 1]
        vals = [v00, v10, v01, v11]
        if any(v is None for v in vals):
            return None
        return (v00 * (1 - fx) + v10 * fx) * (1 - fy) + (v01 * (1 - fx) + v11 * fx) * fy


def extract_section(path: Path) -> Section | None:
    stage = Usd.Stage.Open(str(path))
    if not stage:
        return None
    for p in stage.Traverse():
        if p.IsA(UsdGeom.Mesh) and p.GetName() == "height":
            m = UsdGeom.Mesh(p)
            pts = m.GetPointsAttr().Get()
            if not pts or len(pts) == 0:
                return None
            world = m.ComputeLocalToWorldTransform(Usd.TimeCode.Default())
            # world-space X/Y (horizontal) and Z (height), row-major grid
            wpts = [world.Transform(Gf.Vec3d(float(q[0]), float(q[1]), float(q[2]))) for q in pts]
            xs = sorted(set(round(w[0], 6) for w in wpts))
            ys = sorted(set(round(w[1], 6) for w in wpts))
            if len(xs) < 2 or len(ys) < 2:
                return None
            spx = xs[1] - xs[0]; spy = ys[1] - ys[0]
            minx, miny = xs[0], ys[0]
            nx, ny = len(xs), len(ys)
            grid = [None] * (nx * ny)
            for w in wpts:
                ix = int(round((w[0] - minx) / spx)); iy = int(round((w[1] - miny) / spy))
                if 0 <= ix < nx and 0 <= iy < ny:
                    grid[iy * nx + ix] = w[2]
            return Section(minx, miny, spx, spy, nx, ny, grid)
    return None


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(prog="caldera_terrain_from_usd")
    ap.add_argument("--caldera-root", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--world-size", type=float, default=4096.0)
    ap.add_argument("--block", type=float, default=256.0)
    ap.add_argument("--htile", type=float, default=1024.0)
    ap.add_argument("--hres", type=int, default=1024)
    ap.add_argument("--origin-x", type=float, default=-1444.0)
    ap.add_argument("--origin-z", type=float, default=-1587.0)
    args = ap.parse_args(argv)

    mpu = 0.0254  # inches -> meters (the island authors inches)
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)

    assemblies = discover_assemblies(Path(args.caldera_root))
    sections = [s for s in (extract_section(a) for a in assemblies) if s is not None]
    if not sections:
        print("caldera_terrain_from_usd: no height meshes extracted", file=sys.stderr)
        return 2
    print(f"caldera_terrain_from_usd: {len(sections)} sections")

    # Union extent in stage units (inches), for the terrain meta.
    minx = min(s.minx for s in sections); maxx = max(s.minx + (s.nx - 1) * s.spx for s in sections)
    miny = min(s.miny for s in sections); maxy = max(s.miny + (s.ny - 1) * s.spy for s in sections)
    zs = [s.h[i] for s in sections for i in range(len(s.h)) if s.h[i] is not None]
    minz, maxz = min(zs), max(zs)
    base_y = minz * mpu
    range_y = (maxz - minz) * mpu

    world_size = args.world_size
    block = args.block
    htile = args.htile
    hres = args.hres
    tiles_per_axis = int(round(world_size / htile))
    blocks_per_axis = int(round(world_size / block))
    mres = 256
    origin_x = args.origin_x
    origin_z = args.origin_z
    texel_world = htile / float(hres)
    mtexel = block / float(mres)

    print(f"  baseY={base_y:.2f} range={range_y:.2f} origin=({origin_x},{origin_z}) "
          f"world={world_size:.0f}m")

    # World (Tourmaline) -> USD stage (inches): X_t = X_usd*mpu, Z_t = -Y_usd*mpu.
    def world_to_stage(x_t: float, z_t: float):
        return (x_t / mpu, -z_t / mpu)

    # Sample height at a world XZ: pick the first section with a non-hole value.
    def sample_height(x_t: float, z_t: float):
        sx, sy = world_to_stage(x_t, z_t)
        for s in sections:
            if s.minx <= sx < s.minx + (s.nx - 1) * s.spx and \
               s.miny <= sy < s.miny + (s.ny - 1) * s.spy:
                v = s.sample(sx, sy)
                if v is not None:
                    return (v - minz) / (maxz - minz)  # h01 in [0,1]
        return None

    # H tiles (RG16 height, RGBA8).
    for tz in range(tiles_per_axis):
        for tx in range(tiles_per_axis):
            rows = []
            for py in range(hres):
                row = bytearray()
                z = origin_z + (tz * hres + py + 0.5) * texel_world
                for px in range(hres):
                    x = origin_x + (tx * hres + px + 0.5) * texel_world
                    h01 = sample_height(x, z)
                    if h01 is None:
                        v16 = 0  # outside footprint / water -> baseY
                    else:
                        v16 = max(0, min(65535, int(round(h01 * 65535.0))))
                    row += bytes((v16 >> 8 & 0xFF, v16 & 0xFF, 0, 0))
                rows.append(bytes(row))
            write_png_rgba(out / f"h_{tx:02d}_{tz:02d}.png", hres, hres, rows)

    # S masks (RGBA8): A = coverage (255 land / 0 water), R = surface blend.
    for bz in range(blocks_per_axis):
        for bx in range(blocks_per_axis):
            rows = []
            for py in range(mres):
                row = bytearray()
                z = origin_z + (bz * mres + py + 0.5) * mtexel
                for px in range(mres):
                    x = origin_x + (bx * mres + px + 0.5) * mtexel
                    h01 = sample_height(x, z)
                    if h01 is None:
                        r, a = 0, 0
                    else:
                        r = int(round(255.0 * min(1.0, max(0.0, (h01 - 0.15) / 0.35))))
                        a = 255
                    row += bytes((r, 0, 0, a))
                rows.append(bytes(row))
            write_png_rgba(out / f"m_{bx:02d}_{bz:02d}.png", mres, mres, rows)

    meta_lines = [
        "# Tourmaline terrain source (engine text convention)",
        f"baseY={base_y}",
        f"range={range_y}",
        f"worldSize={world_size}",
        f"originX={origin_x}",
        f"originZ={origin_z}",
        f"hTileSize={htile}",
        f"hRes={hres}",
        f"gBlock={block}",
        "packing=rg16",
        "",
    ]
    (out / "terrain.meta").write_text("\n".join(meta_lines), encoding="utf-8")
    print(f"  wrote {tiles_per_axis * tiles_per_axis} H-tiles + "
          f"{blocks_per_axis * blocks_per_axis} masks + terrain.meta -> {out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
