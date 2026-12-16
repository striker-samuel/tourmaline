#!/usr/bin/env python3
# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

"""Generate the height and placement inputs for the 40 km Bistro test scene.

The terrain occlusion cooker uses a 4096-square source. Keep that layout,
and derive the independent paint grid from the quantized height samples.
"""
import argparse
import json
from pathlib import Path

import numpy as np

from gen_terrain_tiles import write_png_rgba

WORLD = 40_000
ORIGIN = -WORLD // 2
H_TILE = 10_000
H_RES = 1024
BLOCK = 1000
MASK_RES = 256
BASE_Y = -96
HEIGHT_RANGE = 1024
PITCH = H_TILE / H_RES
SAMPLES = WORLD // H_TILE * H_RES
WATER_Y = 29.0
# A fixed lattice shared by every tile. Sample in world space so the
# neighbouring tiles need no edge blending or per-tile seeds.
_LATTICE = np.random.default_rng(0x40B15720).uniform(-1, 1, (2048, 2048)).astype(np.float32)


def noise(x, z):
    """Cubic value noise, continuous in both value and slope across cells."""
    ix, iz = np.floor(x).astype(np.int32), np.floor(z).astype(np.int32)
    u, v = x - ix, z - iz
    u, v = u * u * (3 - 2 * u), v * v * (3 - 2 * v)
    i, j = ix & 2047, iz & 2047
    right, down = (ix + 1) & 2047, (iz + 1) & 2047
    a = _LATTICE[j, i] * (1 - u) + _LATTICE[j, right] * u
    b = _LATTICE[down, i] * (1 - u) + _LATTICE[down, right] * u
    return a + (b - a) * v


def channel(z):
    """Meander in world metres. Keep the 3 km flight close to both banks."""
    return (335 * np.sin(z * 0.00072) + 108 * np.sin(z * 0.0016)
            + 125 * np.sin(z * 0.0048 + 0.6) + 22 * np.sin(z * 0.013))


def landscape(x, z, *, river_bed=False):
    """A sheltered flight corridor, broken foothills and folded outer ridges."""
    river = 600 * np.sin(z * 0.00072) + 230 * np.sin(z * 0.0016)
    d = (x - river) / 2100
    side = 1 - np.exp(-d * d)
    # Bend the drainage lines, then rotate successive octaves to break
    # axis alignment. The finest 38 m cells span roughly four H samples.
    u = x + 290 * noise(x / 830, z / 830) + 54 * noise(x / 215, z / 215)
    v = z + 260 * noise(x / 910 + 71, z / 910) + 46 * noise(x / 190, z / 190 + 42)
    ridge = (0.50 + 0.26 * np.cos(u * 0.00084 + v * 0.00032)
             + 0.15 * np.sin(v * 0.00142 - u * 0.0012)
             + 0.08 * np.cos(u * 0.0027 + v * 0.0018))
    broad = (side * (160 + 490 * ridge)
             + 23 * np.sin(z * 0.00085 + x * 0.00042)
             + 12 * np.cos(x * 0.002 + z * 0.001))
    step = broad / 46
    shelves = np.floor(step) + 0.5 + 0.5 * np.tanh(6 * (step % 1 - 0.5)) / np.tanh(3)
    # Only the valley floor keeps level shelves for the 100 m buildings.
    slope = 1 - np.exp(-9 * d * d)
    folds = 0
    for scale, amplitude in ((690, 106), (340, 52), (164, 24), (79, 10), (38, 4)):
        n = noise(u / scale + 91, v / scale - 135)
        folds += amplitude * (0.42 - np.abs(n))
        u, v = 0.8 * u + 0.6 * v, 0.8 * v - 0.6 * u
    hills = (1 - slope) * 46 * shelves + slope * broad
    hills += (0.012 + slope * (0.46 + 0.74 * side)) * folds
    # Scattered highland benches keep sites available away from the river.
    # Flatten the underlying relief only in the interiors of these patches.
    floor = 360 + 126 * noise(x / 4200 + 56, z / 4200 - 17)
    basin = np.clip((noise(x / 910 - 12, z / 910 + 8) - 0.04) * 2.2, 0, 1)
    grade = np.clip((162 - np.abs(broad - floor)) / 112, 0, 1)
    bench = basin * grade * np.minimum(1, side * 2)
    bench = bench * bench * (3 - 2 * bench)
    terrain = 32 + hills + bench * (floor + 0.022 * folds - hills)
    if not river_bed:
        return terrain
    # Cut a channel with gently sloping shelves near the waterline. Leave
    # low-lying basins connected to it and preserve the original uplands.
    width = 87 + 27 * np.sin(z * 0.006) + 13 * np.sin(z * 0.021 + 0.7)
    bank = np.abs(x - channel(z)) - width + 15 * noise(x / 80 + 45, z / 95)
    bed = WATER_Y + np.maximum(-8 + noise(x / 43, z / 72), bank * 0.135)
    blend = np.clip((bank - 16) / 170, 0, 1)
    blend = blend * blend * (3 - 2 * blend)
    return np.minimum(terrain, bed + blend * np.maximum(terrain - bed, 0))


def load_zones(path):
    """Same world-space boxes the viewer installs as environment volumes."""
    zones = json.loads(path.read_text(encoding="utf-8"))["zones"]
    if not 1 <= len(zones) <= 63:
        raise ValueError("expected 1..63 environment zones")
    for zone in zones:
        center, half = zone["center"], zone["halfExtent"]
        if (len(center) != 3 or len(half) != 3 or min(half) <= 0 or
                not np.isfinite([*center, *half, zone["yaw"], zone["feather"],
                                 zone["density"], zone["priority"]]).all() or
                zone["feather"] <= 0 or zone["density"] < 0 or zone["priority"] <= 0 or
                not zone["name"] or zone["ecotope"] not in ("wetland", "meadow", "heath")):
            raise ValueError(f"invalid zone: {zone}")
    # Match WorldEnvTiles' winner order. Stable ties keep file/node order.
    return sorted(zones, key=lambda zone: (-zone["priority"], np.prod(zone["halfExtent"])))


def _smooth(t):
    t = np.clip(t, 0, 1)
    return t * t * (3 - 2 * t)


def ecotopes(x, z, y, zones):
    """Return heath and wetland weights. Meadow takes the remaining share."""
    # Drainage dominates at the water's edge. Patchier soil and dry upland
    # benches carry on outside the authored river corridor.
    soil = noise(x / 286 + 26, z / 286 - 84) + 0.38 * noise(x / 68, z / 68)
    shore = _smooth((36 - y) / 6)
    wet = _smooth((43 - y + 7 * soil) / 13)
    heath = _smooth(0.28 + (y - 64) / 225 - 0.78 * soil)
    claimed = np.zeros_like(y, dtype=bool)
    for zone in zones:
        cx, cy, cz = zone["center"]
        hx, hy, hz = zone["halfExtent"]
        radius = zone["feather"]
        reach = np.hypot(hx, hz) + radius
        if (np.min(np.abs(x - cx)) > reach or np.min(np.abs(z - cz)) > reach):
            continue
        # Inverse of the runtime's right-handed Y rotation. Use the actual
        # surface height so a low fog bank doesn't also paint the cliff tops.
        angle = np.deg2rad(zone["yaw"])
        c, s = np.cos(angle), np.sin(angle)
        dx = np.maximum(0, np.abs(c * (x - cx) - s * (z - cz)) - hx)
        dz = np.maximum(0, np.abs(s * (x - cx) + c * (z - cz)) - hz)
        dy = np.maximum(0, np.abs(y - cy) - hy)
        w = _smooth(1 - np.sqrt(dx * dx + dy * dy + dz * dz) / radius)
        w[claimed] = 0
        claimed |= w > 0
        # Keep some natural variation even in the middle of a painted area.
        w *= 0.82
        wet += w * (float(zone["ecotope"] == "wetland") - wet)
        heath += w * (float(zone["ecotope"] == "heath") - heath)
    wet = np.maximum(wet, shore)
    return heath * (1 - wet), wet


def _mask(tx, tz, atlas, river_bed, zones):
    # Gather a halo from the same quantized heights that placement sees.
    # Eight probes at ~55 m catch slopes along diagonal streets as well.
    def axis(t):
        pos = t * BLOCK + (np.arange(MASK_RES) + 0.5) * (BLOCK / MASK_RES)
        p = pos / PITCH - 0.5
        index = np.floor(p).astype(int)
        start = index[0] - 6
        samples = np.clip(np.arange(start, index[-1] + 8), 0, SAMPLES - 1)
        return pos + ORIGIN, samples, index - start - 6, (p - index).astype(np.float32)

    x, ix, col, u = axis(tx)
    z, iz, row, v = axis(tz)
    if atlas is None:  # standalone tile generation
        h = landscape(ORIGIN + (ix[None, :] + 0.5) * PITCH,
                      ORIGIN + (iz[:, None] + 0.5) * PITCH, river_bed=river_bed)
        q = np.rint((h - BASE_Y) * (65535 / HEIGHT_RANGE))
    else:
        q = atlas[np.ix_(iz, ix)]
    h = BASE_Y + q.astype(np.float32) * (HEIGHT_RANGE / 65535)
    center = h[6:-6, 6:-6]
    rise = np.zeros_like(center)
    for dx, dz in ((6, 0), (-6, 0), (0, 6), (0, -6), (4, 4), (4, -4), (-4, 4), (-4, -4)):
        r, c = 6 + dz, 6 + dx
        patch = h[r:r + center.shape[0], c:c + center.shape[1]]
        np.maximum(rise, np.abs(patch - center), out=rise)

    def bilinear(field):
        a = field[:, col] * (1 - u) + field[:, col + 1] * u
        return a[row] * (1 - v[:, None]) + a[row + 1] * v[:, None]

    density = np.clip((6 - bilinear(rise)) / 5, 0, 1)
    if river_bed:
        # Reject the entire sampled footprint, including the downhill
        # edge of a building whose centre would otherwise be on dry land.
        density *= bilinear(center - rise) > WATER_Y + 0.75
    density *= np.maximum(np.abs(x), np.abs(z[:, None])) < WORLD / 2 - 100
    pixels = np.zeros((MASK_RES, MASK_RES, 4), dtype=np.uint8)
    if zones:
        heath, wet = ecotopes(x[None, :], z[:, None], bilinear(center), zones)
        pixels[..., 2] = np.rint(255 * wet)
        pixels[..., 0] = np.minimum(np.rint(255 * heath), 255 - pixels[..., 2])
    else:
        pixels[..., 0] = np.clip(25 + 96 * density + 0.14 * bilinear(center), 0, 255)
    pixels[..., 1] = np.rint(255 * density)
    pixels[..., 3] = 255
    return pixels


def sample_tile(tx, tz, height, atlas=None, *, river_bed=False, zones=None):
    if not height:
        return _mask(tx, tz, atlas, river_bed, zones)
    centres = (np.arange(H_RES) + 0.5) * PITCH
    x = ORIGIN + tx * H_TILE + centres[None, :]
    z = ORIGIN + tz * H_TILE + centres[:, None]
    value = np.rint((landscape(x, z, river_bed=river_bed) - BASE_Y) * (65535 / HEIGHT_RANGE))
    if value.min() < 0 or value.max() > 65535:
        raise ValueError("height outside RG16 range")
    q = value.astype(np.uint16)
    if atlas is not None:
        atlas[tz * H_RES:(tz + 1) * H_RES, tx * H_RES:(tx + 1) * H_RES] = q
    pixels = np.zeros((H_RES, H_RES, 4), dtype=np.uint8)
    pixels[..., 0] = q >> 8
    pixels[..., 1] = q & 255
    return pixels


def generate(out, *, river_bed=False, zones=None):
    out.mkdir(parents=True, exist_ok=True)
    atlas = np.empty((SAMPLES, SAMPLES), dtype=np.uint16)
    for prefix, size, res in (("h", H_TILE, H_RES), ("m", BLOCK, MASK_RES)):
        n = WORLD // size
        for tz in range(n):
            for tx in range(n):
                rgba = sample_tile(tx, tz, prefix == "h", atlas, river_bed=river_bed, zones=zones)
                path = out / f"{prefix}_{tx:02}_{tz:02}.png"
                write_png_rgba(path, res, res, [row.tobytes() for row in rgba])
        print(f"{prefix} grid {n} x {n} at {size} m", flush=True)
    meta = dict(baseY=BASE_Y, range=HEIGHT_RANGE, worldSize=WORLD, originX=ORIGIN,
                originZ=ORIGIN, hTileSize=H_TILE, hRes=H_RES, gBlock=BLOCK, packing="rg16")
    (out / "terrain.meta").write_text("".join(f"{k}={v}\n" for k, v in meta.items()),
                                      encoding="utf-8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--river", action="store_true", help="carve a channel for water at Y=29 m")
    parser.add_argument("--zones", type=Path, help="paint ecotopes from a river valley zone map")
    args = parser.parse_args()
    if args.zones and not args.river:
        parser.error("--zones requires --river")
    generate(args.out, river_bed=args.river, zones=load_zones(args.zones) if args.zones else None)
