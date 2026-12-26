#!/usr/bin/env python3
# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

"""Generate the height and placement inputs for the 40 km Bistro test scene.

The terrain occlusion cooker uses a 4096-square source. Keep that layout,
and derive the independent paint grid from the quantized height samples.
"""
import argparse
from pathlib import Path

import numpy as np

from gen_terrain_tiles import write_png_rgba
from map_nodes import read_valley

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


ISLAND_BASE = -512
ISLAND_RANGE = 5120
# Erosion deposits sediment in the caldera. Lower the exported terrain
# so the basin floods without changing a single height sample.
WM_BASE = ISLAND_BASE - (300 - WATER_Y)


def volcanic_island(x, z):
    """Cinder Sound. Distances are in metres, with sea level at Y=29."""
    # Warp the watershed before evaluating the cone. The periodic ridges
    # run down the flank without a seam at the atan2 branch cut.
    u = x + 390 * noise(x / 1800 + 8, z / 1800) + 77 * noise(x / 460, z / 460)
    v = z + 1950 + 310 * noise(x / 1300, z / 1300 + 9) + 66 * noise(x / 340, z / 340)
    a = np.arctan2(v, u)
    r = np.hypot(u, v)
    rim = 2430 + 270 * np.sin(3 * a) + 180 * np.cos(5 * a + 0.6)
    d = r - rim
    crest = (3220 + 380 * np.cos(5 * a + 1.8) + 320 * np.sin(3 * a)
             + 185 * np.cos(11 * a - 0.6))
    # A collapsed sector opens south into a drowned valley. Widen it
    # towards the ocean and curve its centreline around the lava benches.
    channel_width = 390 + np.maximum(v, 0) * 0.126
    axis = u - 510 * np.sin(v / 1280) + 220
    ravine = _smooth((v - 360) / 920) * np.exp(-np.power(axis / channel_width, 2))
    gullies = (np.abs(np.sin(14 * a + r * 0.00072 + 0.6 * np.sin(a * 5))) ** 0.55
               + 0.42 * np.abs(np.sin(32 * a - r * 0.00095)) - 1)
    flank = np.maximum(0, d)
    cone = (crest + 480 * gullies) * np.exp(-flank / 3420)
    # Near-vertical inner wall, deep crater lake and a resurgent plug.
    wall = _smooth((d + 950) / 950)
    cone *= wall * (1 - 0.97 * ravine)
    plug = 1070 * np.exp(-((u + 430) ** 2 + (v - 110) ** 2) / 320 ** 2)
    cone += plug
    # A deeply scalloped coast and detached parasitic cones.
    shore = (11100 + 1350 * np.sin(4 * a) + 840 * np.cos(7 * a)
             + 1550 * noise(x / 2250 - 57, z / 2250) - r)
    rock = 0
    for scale, amplitude in ((830, 230), (355, 115), (142, 56), (64, 21), (33, 8)):
        rock += amplitude * (0.36 - np.abs(noise(u / scale + 7, v / scale - 41)))
        u, v = 0.8 * u - 0.6 * v, 0.6 * u + 0.8 * v
    shelf = 205 * _smooth((shore + 75) / 220) - 278
    land = shelf + (cone + rock * (0.32 + 0.68 * wall)) * _smooth((shore + 1300) / 1400)
    for cx, cz, width, peak in ((-7350, 5910, 1210, 1650), (8700, 3520, 1750, 1940),
                                (-8650, -8170, 910, 1200), (5700, 10100, 640, 1150)):
        rad = np.hypot(x - cx, z - cz) / width
        land = np.maximum(land, peak * np.exp(-rad ** 1.45) + rock * 0.54 - 260)
    # Sheltered shelves for grass and settlements. Keep the centre of
    # the inlet submerged, with an irregular tidal margin at either side.
    for cx, cz, rx, rz, level in ((-1280, 3620, 910, 1210, 94),
                                  (1410, 2960, 940, 1720, 172),
                                  (410, 5480, 960, 1250, 37),
                                  (-3450, 6020, 1420, 1280, 265)):
        radius = np.hypot((x - cx) / rx, (z - cz) / rz)
        blend = _smooth((1.12 - radius) / 0.52)
        terrace = level + 3.8 * noise(x / 430, z / 430) + 0.006 * rock
        land += blend * (terrace - land)
    return land


def _encoding(island):
    return (ISLAND_BASE, ISLAND_RANGE) if island else (BASE_Y, HEIGHT_RANGE)


def load_zones(path):
    """Same world-space boxes the viewer installs as environment volumes."""
    data = read_valley(path)
    zones = data["zones"]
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


def _mask(tx, tz, atlas, river_bed, zones, island, base, span, sites=()):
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
        wx = ORIGIN + (ix[None, :] + 0.5) * PITCH
        wz = ORIGIN + (iz[:, None] + 0.5) * PITCH
        h = volcanic_island(wx, wz) if island else landscape(wx, wz, river_bed=river_bed)
        q = np.rint((h - base) * (65535 / span))
    else:
        q = atlas[np.ix_(iz, ix)]
    h = base + q.astype(np.float32) * (span / 65535)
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
    if river_bed or island:
        # Reject the entire sampled footprint, including the downhill
        # edge of a building whose centre would otherwise be on dry land.
        density *= bilinear(center - rise) > WATER_Y + 0.75
    if island:
        # Keep the summit barren and leave most of the shelves open.
        density *= 0.095 * (1 - _smooth((bilinear(center) - 250) / 260))
    density *= np.maximum(np.abs(x), np.abs(z[:, None])) < WORLD / 2 - 100
    pixels = np.zeros((MASK_RES, MASK_RES, 4), dtype=np.uint8)
    if zones or island:
        heath, wet = ecotopes(x[None, :], z[:, None], bilinear(center), zones or [])
        pixels[..., 2] = np.rint(255 * wet)
        pixels[..., 0] = np.minimum(np.rint(255 * heath), 255 - pixels[..., 2])
    else:
        pixels[..., 0] = np.clip(25 + 96 * density + 0.14 * bilinear(center), 0, 255)
    # Allow for the diagonal of the full block and a neighbouring shell.
    for site in sites:
        sx, _, sz = site["position"]
        if x[0] - 180 <= sx <= x[-1] + 180 and z[0] - 180 <= sz <= z[-1] + 180:
            density[np.hypot(x - sx, z[:, None] - sz) < 180] = 0
    pixels[..., 1] = np.rint(255 * density)
    pixels[..., 3] = 255
    return pixels


def sample_tile(tx, tz, height, atlas=None, *, river_bed=False, zones=None, island=False):
    if not height:
        return _mask(tx, tz, atlas, river_bed, zones, island, *_encoding(island))
    centres = (np.arange(H_RES) + 0.5) * PITCH
    x = ORIGIN + tx * H_TILE + centres[None, :]
    z = ORIGIN + tz * H_TILE + centres[:, None]
    base, span = _encoding(island)
    h = volcanic_island(x, z) if island else landscape(x, z, river_bed=river_bed)
    value = np.rint((h - base) * (65535 / span))
    if value.min() < 0 or value.max() > 65535:
        raise ValueError("height outside RG16 range")
    q = value.astype(np.uint16)
    if atlas is not None:
        atlas[tz * H_RES:(tz + 1) * H_RES, tx * H_RES:(tx + 1) * H_RES] = q
    pixels = np.zeros((H_RES, H_RES, 4), dtype=np.uint8)
    pixels[..., 0] = q >> 8
    pixels[..., 1] = q & 255
    return pixels


def world_machine_seed(path):
    """Write north-first absolute heights as a 16-bit grayscale PNG."""
    from PIL import Image

    atlas = np.empty((SAMPLES, SAMPLES), dtype=np.uint16)
    for tz in range(WORLD // H_TILE):
        for tx in range(WORLD // H_TILE):
            sample_tile(tx, tz, True, atlas, island=True)
    path.parent.mkdir(parents=True, exist_ok=True)
    Image.fromarray(atlas).save(path)


def world_machine_atlas(path):
    """Import a linear, full-range height export. No normalization or gamma."""
    from PIL import Image

    with Image.open(path) as src:
        if src.size != (SAMPLES, SAMPLES) or src.mode not in ("I;16", "I;16L", "I"):
            raise ValueError(f"expected a {SAMPLES}-square 16-bit grayscale PNG")
        values = np.asarray(src)
        if values.min() < 0 or values.max() > 65535 or values.min() == values.max():
            raise ValueError("invalid or flat World Machine heightfield")
        return values.astype(np.uint16)


def grade_bistros(atlas, sites):
    """Seat the 112 x 120 m street meshes on dry terraces in the WM atlas."""
    axis = ORIGIN + (np.arange(SAMPLES) + 0.5) * PITCH
    for site in sites:
        x, y, z = site["position"]
        # Include the offset street origin, the height sampling footprint
        # and a margin for grass. Ease into the original slope over 55 m.
        ix = np.flatnonzero(abs(axis - x) < 145)
        iz = np.flatnonzero(abs(axis - z) < 145)
        patch = np.ix_(iz, ix)
        d = np.maximum(abs(axis[ix] - x), abs(axis[iz, None] - z))
        weight = _smooth((140 - d) / 55)
        q = (y - 0.65 - WM_BASE) * 65535 / ISLAND_RANGE
        if (not ix.size or not iz.size or not WATER_Y + 1 < y or not 0 < q < 65535 or
                abs(x) + 145 >= WORLD / 2 or abs(z) + 145 >= WORLD / 2):
            raise ValueError("invalid Bistro terrace")
        atlas[patch] = np.rint(atlas[patch] * (1 - weight) + q * weight)


def bistro_tour(sites):
    """Use scene draws for RT and light reception. Only the shell is scattered."""
    lines = ['reference -root -n 0 -source "models/BistroShell/BistroShell.geometry" '
             '-name "CinderSound";']
    # Coordinates are local to the full-size Bistro, under its fixtures.
    lamps = (("Sconce", -10.47, 2.45, 6.55, 48000, 9, "1 0.46 0.18"),
             ("Cafe", -6.72, 3.28, 7.12, 38000, 11, "1 0.67 0.34"),
             ("Lantern", -11.92, 2.44, 9.22, 42000, 9, "1 0.52 0.21"),
             ("Garland", -15.29, 3.42, 10.66, 135000, 12, "1 0.37 0.12"),
             ("Arcade", -18.39, 3.99, 3.87, 92000, 12, "0.53 0.79 1"),
             ("Market", -20.79, 3.70, 12.34, 110000, 13, "1 0.60 0.28"))
    commands = []
    for i, site in enumerate(sites):
        name = site["ecotope"].capitalize()
        x, y, z = site["position"]
        yaw = site["yaw"]
        lines.append('source -n 0 -p "models/bistro_static/bistro_static.geometry" '
                     f'-name "{name}Bistro" -resident -t {x:g} {y:g} {z:g} 0 {yaw:g} 0;')
        # The imported Bistro has a half-turn about Y below its source
        # node. Fixture coordinates above are measured in glTF space.
        c, s = -np.cos(np.radians(yaw)), -np.sin(np.radians(yaw))
        for k, (label, dx, dy, dz, intensity, radius, rgb) in enumerate(lamps):
            pos = f"{x + c*dx + s*dz:.3f} {y+dy:.3f} {z + c*dz - s*dx:.3f}"
            commands.append(f'createLight -p 0 -name "{name}{label}" -at point '
                            f'-t {pos} {intensity} {radius} 0 0 0 0;')
            commands.append(f'setLightAttr -ref {i*len(lamps)+k} -at color -type "double3" -t {rgb};')
    return "\n".join(lines + commands) + "\n"


def generate(out, *, river_bed=False, zones=None, island=False, world_machine=None, sites=()):
    if island and river_bed:
        raise ValueError("the volcanic island and valley river use separate heightfields")
    base, span = _encoding(island)
    if world_machine:
        base = WM_BASE
    if world_machine and not island:
        raise ValueError("the World Machine elevation range requires --island")
    out.mkdir(parents=True, exist_ok=True)
    atlas = (world_machine_atlas(world_machine) if world_machine else
             np.empty((SAMPLES, SAMPLES), dtype=np.uint16))
    if sites:
        if not world_machine:
            raise ValueError("Bistro sites require World Machine heights")
        grade_bistros(atlas, sites)
    for prefix, size, res in (("h", H_TILE, H_RES), ("m", BLOCK, MASK_RES)):
        n = WORLD // size
        for tz in range(n):
            for tx in range(n):
                if prefix == "m":
                    rgba = _mask(tx, tz, atlas, river_bed, zones, island, base, span, sites)
                elif world_machine:
                    q = atlas[tz * res:(tz + 1) * res, tx * res:(tx + 1) * res]
                    rgba = np.zeros((res, res, 4), dtype=np.uint8)
                    rgba[..., 0], rgba[..., 1] = q >> 8, q & 255
                else:
                    rgba = sample_tile(tx, tz, True, atlas, river_bed=river_bed,
                                       zones=zones, island=island)
                path = out / f"{prefix}_{tx:02}_{tz:02}.png"
                write_png_rgba(path, res, res, [row.tobytes() for row in rgba])
        print(f"{prefix} grid {n} x {n} at {size} m", flush=True)
    meta = dict(baseY=base, range=span, worldSize=WORLD, originX=ORIGIN,
                originZ=ORIGIN, hTileSize=H_TILE, hRes=H_RES, gBlock=BLOCK, packing="rg16")
    (out / "terrain.meta").write_text("".join(f"{k}={v}\n" for k, v in meta.items()),
                                      encoding="utf-8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    destination = parser.add_mutually_exclusive_group(required=True)
    destination.add_argument("--out", type=Path)
    destination.add_argument("--wm-seed", type=Path, help="write the World Machine island input PNG")
    parser.add_argument("--wm-height", type=Path, help="use a 16-bit island height export from World Machine")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--island", action="store_true", help="generate the Cinder Sound volcanic island")
    mode.add_argument("--river", action="store_true", help="carve a channel for water at Y=29 m")
    parser.add_argument("--zones", type=Path, help="paint ecotopes from a zone map")
    parser.add_argument("--bistro-tour", type=Path,
                        help="grade Cinder Sound sites and write the matching detailed scene")
    args = parser.parse_args()
    if args.bistro_tour and (not args.wm_height or not args.out):
        parser.error("--bistro-tour requires --out and --wm-height")
    if args.wm_seed:
        if args.river or args.zones or args.wm_height:
            parser.error("--wm-seed writes only the initial volcanic heightfield")
        world_machine_seed(args.wm_seed)
        parser.exit()
    if args.wm_height and not args.island:
        parser.error("--wm-height requires --island")
    if args.island and not args.zones:
        args.zones = Path(__file__).resolve().parents[1] / "benchmarks/cinder_sound.tour"
    if args.zones and not (args.river or args.island):
        parser.error("--zones requires --river or --island")
    sites = ()
    if args.bistro_tour:
        sites = read_valley(args.zones)["bistros"]
        if sorted(s["ecotope"] for s in sites) != ["heath", "meadow", "wetland"]:
            parser.error("expected a Bistro in each ecotope")
    generate(args.out, river_bed=args.river, island=args.island, world_machine=args.wm_height,
             zones=load_zones(args.zones) if args.zones else None, sites=sites)
    if args.bistro_tour:
        # Keep the original transform order. The detailed geometry adds only sources and lights.
        components = [line for line in args.zones.read_text(encoding="utf-8").splitlines()
                      if not line.startswith("reference ")]
        args.bistro_tour.write_text(bistro_tour(sites).rstrip() + "\n" +
                                    "\n".join(components) + "\n", encoding="utf-8")
