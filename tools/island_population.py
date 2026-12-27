"""Ecotope-driven dressing of the 40 km island in forest_descent.

The optional local library combines npz prototypes from island_prototypes
with PBR textures in sources/<asset>. No asset download or account needed
during a build. Scattering uses world coordinates across tile boundaries.
"""
from collections import Counter, defaultdict
from functools import partial
from island_blade import blade
from rock_sheet import period_metres, sheet_paths
from island_materials import build_surfaces
import hashlib
import math
import shutil
import struct
import subprocess

import cv2
import numpy as np

from forest_descent import _groves, load_height
from island_waters import COURSES, bank_radius, channel
from nvforest_scene import Model, png, read, write

TIMBER = ("snag", "windfall", "twig")


def route_clearance(x, z, route):
    """Distance to the protected run, including its start and runout."""
    s = route["origin"][2] - z
    center = np.interp(s / route["spacing"], np.arange(len(route["lateral"])), route["lateral"])
    return np.hypot(x - center, s - np.clip(s, 0, route["length"]))


def plant_copses(density, copses, x, z, y, route, sea):
    """Raise the canopy probability in artist-defined woodland pockets.

    These are strokes in the normal terrain mask. Leave actual tree choice
    to the placement graph and apply water, slope and road exclusions last.
    """
    for cx, cz, radius, amount in copses:
        if (cx+radius < x.min() or cx-radius > x.max() or
                cz+radius < z.min() or cz-radius > z.max()):
            continue
        dist = np.hypot(x-cx, z-cz) / radius
        edge = .24*_groves(x/31, z/31) + .13*_groves(z/13, -x/13)
        weight = np.clip((1.-dist)/.56 + edge, 0., 1.)
        weight *= np.clip((1.-dist)*8., 0., 1.)
        # Keep low coastal sand, bare peaks and the protected run clear.
        weight *= np.clip((y-sea-7.)/18., 0., 1.) * np.clip((2340.-y)/300., 0., 1.)
        weight *= np.clip((route_clearance(x, z, route)-90.)/55., 0., 1.)
        density[:] = np.maximum(density, np.rint(255*amount*weight))


def lowland_mask(original, x, z, y, route):
    """Paint dry and damp clearings, protecting the course and coverage."""
    out = original.copy()
    coverage = np.clip((route_clearance(x, z, route) - 78) / 160, 0, 1)
    coverage *= np.clip((y - 50) / 90, 0, 1) * np.clip((1490 - y) / 500, 0, 1)
    density = original[:, :, 1] / 255.
    moisture = .55 + .38 * _groves(x/660, z/660) + .21 * _groves(x/197, z/197)
    scrub = np.clip(.98 - moisture - density, 0, 1) ** 2
    # Openings become golden grass. In closed stands the ground picks up
    # the cooler, darker wetland material instead of yellow dune sand.
    red = original[:, :, 2] * scrub
    blue = np.minimum(255 - red, np.maximum(original[:, :, 0], 208 * density * moisture))
    for c, target in ((2, red), (0, blue)):
        out[:, :, c] = np.rint(original[:, :, c] * (1-coverage) + target * coverage)
    # In the lowlands the strand row is bare sand. Above the tree line
    # the same red channel is masked by rock and snow, not desert.
    sand = np.clip((out[:, :, 2].astype("f") - 61) / 66, 0, 1)
    dunes = sand * np.clip((1000-y)/120, 0, 1) * np.clip((route_clearance(x,z,route)-78)/40, 0, 1)
    out[:, :, 1] = np.rint(original[:, :, 1] * (1-dunes))
    return out


def cell_noise(key, lane=0):
    """Stable [0,1) variates from uint32 cell ids. Matches TerrainBumps at lane 0."""
    key = key + np.uint32((lane * 0x9e3779b9) & 0xffffffff)
    key = (key ^ (key >> 16)) * np.uint32(0x7feb352d)
    key = (key ^ (key >> 15)) * np.uint32(0x846ca68b)
    return (key >> 8).astype("f") / np.float32(16777216)


def bump_field(xz):
    """Match TerrainBumps in terrain_tracks.hlsli at the static ground contacts."""
    xz = np.asarray(xz, dtype=np.float32)
    axes = np.array([[.8, -.6], [.6, .8]], dtype="f")
    uv = xz @ axes / np.float32(4.6)
    cell = np.floor(uv)
    t = uv - cell
    s, v = (t*t*(3-2*t)).T
    x, z = cell.astype("i4").view("u4").T
    dx, dz = np.uint32(0x9e3779b9), np.uint32(0x85ebca6b)

    key = x * dx + z * dz + np.uint32(137)
    return ((1.-v) * ((1.-s)*cell_noise(key) + s*cell_noise(key+dx)) +
            v * ((1.-s)*cell_noise(key+dz) + s*cell_noise(key+dx+dz)))


def near_ground(height, xz, bumps, water):
    """Height of the static near bed before tracks and view-dependent relief.

    Sample the 128-quad kilometre tiles first. The fine mesh splits each
    cell along its anti-diagonal, so a heightmap lookup at the root itself
    would bury or float short herbs on convex or concave terrain.
    """
    from island_skirts import terrain_y
    points = np.asarray(xz, dtype=float).reshape(-1, 2)
    spacing = 1000 / 128
    coord = (points+20000)/spacing
    cell = np.floor(coord)
    uv = coord - cell
    upper = np.sum(uv, axis=1) > 1
    u, v = np.where(upper[:, None], 1.-uv, uv).T
    a = (cell+upper[:, None])*spacing - 20000
    step = np.where(upper, -spacing, spacing)[:, None]
    b, c = a + step*[1, 0], a + step*[0, 1]
    y = (1.-u-v)*terrain_y(height, a) + u*terrain_y(height, b) + v*terrain_y(height, c)
    mask = np.clip((y-water-.15)/1.15, 0., 1.)
    return y + bumps * bump_field(points) * mask*mask*(3.-2.*mask)


def clear_rock_footprints(sites):
    """Keep woodland stems clear of local boulders, including satellite rocks."""
    from scipy.spatial import cKDTree

    rows = list(sites)
    stones = np.array([(x, z, .48 * size) for kind, x, _, z, _, size, _ in rows
                       if kind in ("moraine", "erratic", "tor", "bank", "cobble", "shelf", "pavement", "shoal",
                                   "rapid", "ledge", "riverbed", "spill", "rib", "taluschip", "crag", "headland", "lakeblock", "lakeshard", "roadrock", "roadwall", "turfchip")])
    if not len(stones):
        yield from rows
        return
    tree = cKDTree(stones[:, :2])
    reach = np.max(stones[:, 2])
    roots = {"woodfern": .15, "oxalis": .22, "wood": .28,
             "shrub": .18, "fern": .15, "grass": .12, "bankgrass": .16, "driftwood": .28,
             "washwood": .45, "lakewood": .42, "rush": .21, "wrack": .5,
             "banktuft": .24, "bankheath": .12, "laketuft": .32, "rivergrass": .32, "plantain": .23, "brushwood": .22, "roadtuft": .055, "roadheath": .12,
             "snag": .28, "windfall": .48, "twig": .45}
    for row in rows:
        kind, x, _, z, _, size, _ = row
        if kind in roots:
            base = size * roots[kind]
            nearby = tree.query_ball_point([x, z], reach + base)
            if any((u-x)**2 + (v-z)**2 < (r+base)**2 for u, v, r in stones[nearby]):
                continue
        yield row


def scatter(height, density, route, waterways=True, seed=18471, *, sand, snow_line,
            oxalis=False, timber=()):
    """Yield family, x, y, z, yaw, longest axis, vertical stretch."""
    from scipy.spatial import cKDTree
    from scipy.ndimage import map_coordinates

    rng = np.random.default_rng(seed)
    if waterways:
        river = np.vstack([channel(c) for c in COURSES])
        tree = cKDTree(river[:, :2])

    def sample(field, p):
        return map_coordinates(field, ((p[:, ::-1]+20000) * (len(field)/40000) - .5).T,
                               order=1, mode="nearest").astype(float)

    def sites(p):
        y = sample(height, p)
        dx = sample(height, p+[6, 0]) - sample(height, p-[6, 0])
        dz = sample(height, p+[0, 6]) - sample(height, p-[0, 6])
        wet = y - 29.
        if waterways:
            d, k = tree.query(p)
            wet = np.where(d < river[k, 3]*1.3 + 30, np.minimum(wet, y-river[k, 2]), wet)
        return y, np.hypot(dx, dz)/12, np.arctan2(dx, dz), wet, sample(density, p)/255

    # Along-slope clusters on bluffs. Avoid dressing every slope with
    # the same interval of outcrops or with a single repeated rotation.
    p = rng.uniform(-15500, 15500, (90000, 2))
    y, slope, yaw, wet, canopy = sites(p)
    # Each candidate has a fixed chance of receiving a clump. Draw offsets,
    # sizes and angles before testing the terrain masks. Filtering the pool
    # first would move every subsequent clump after a local terrain edit.
    kinds = [
        ("ridge", (slope > .51) & (slope < 1.65) & (y < 2750) & (wet > 38), .034, 4, 42, 33, 155),
        ("talus", (slope > .14) & (slope < .79) & (wet > 4) & (y < 1880), .046, 4, 24, 4, 23),
        ("coast", (y > 28) & (y < 83) & (slope < .7), .355, 5, 23, 3, 21),
        ("wood", (canopy > .42) & (slope < .38), .155, 2, 9, 1.3, 3.8),
        ("shrub", (canopy > .16) & (slope < .44) & (y < 1250), .089, 6, 7, 1.1, 4.1),
    ]

    def clump(family, centers, n, spread, lo, hi, eligible=None, *, stumps=None):
        q = np.repeat(centers, n, axis=0)
        q += rng.normal(0, spread, q.shape)
        size = np.exp(rng.uniform(np.log(lo), np.log(hi), len(q)))
        if family == "ridge":
            angle = rng.normal(0, .28, len(q))
            stretch = rng.uniform(1., 1.52, len(q))
        else:
            angle = rng.uniform(-math.pi, math.pi, len(q))
            stretch = rng.uniform(.72, 1.15, len(q)) if family == "moraine" else np.ones(len(q))
        if eligible is not None:
            use = np.repeat(eligible, n)
            if not use.any():
                return
            q, size, angle, stretch = q[use], size[use], angle[use], stretch[use]
        h, grade, direction, above, forest = sites(q)
        ok = route_clearance(*q.T, route) > 42 + size
        if stumps is not None:
            # Keep the root flare bare. Let a few plants reach through
            # the ends of the woody roots, away from the stem itself.
            r = np.linalg.norm(q-np.repeat(centers, n, axis=0), axis=1)
            ok &= (r > np.repeat(stumps, n)*.28) & (r < 5.)
        if family == "ridge":
            ok &= (grade > .32) & (grade < 1.75) & (above > .35*size) & (h < 2870)
            angle += direction
        elif family == "nunatak":
            ok &= (grade < 1.55) & (h > 1700)
        elif family in ("moraine", "woodfern", "oxalis", *TIMBER):
            # Understory is patchy. Check the displaced point, not just
            # the parent clump, against the final canopy and snow line.
            limit = min(1050., snow_line-590.) if snow_line > 0 else 1050.
            ok &= (above > 2.5) & (forest > .20) & (grade < .44) & (h < limit)
            if family != "moraine":
                # Copper tree tint alone can resolve to 94/255 heath.
                ok &= (forest > .37) & (grade < .31) & (sample(sand, q) <= 97)
                if family == "oxalis":
                    ok &= (forest > .42) & (grade < .22) & (h < 880)
                elif family in TIMBER:
                    ok &= (above > 7.) & (forest > .42) & (grade < .28)
        elif family in ("wood", "shrub", "fern", "grass"):
            ok &= (above > 1.) & (grade < .58) & (h < 1550)
            if family == "wood":
                ok &= forest > .18
            else:
                # A bank can end in a beach or rise into snow. Reject the
                # final jittered point, including its material footprint.
                dry = sample(sand, q) / 255.
                ok &= dry < (.31 if family == "fern" else .45)
                ceiling = min(1100., snow_line - 590.) if snow_line > 0 else 1100.
                ok &= h < ceiling
                if family == "fern":
                    ok &= (above < 45.) & (grade < .44)
        else:
            ok &= (above > -.18*size) & (grade < .95)
        for i in np.flatnonzero(ok):
            yield family, q[i, 0], h[i], q[i, 1], angle[i], size[i], stretch[i]

    for stream, (family, mask, chance, n, spread, lo, hi) in enumerate(kinds, 1):
        rng = np.random.default_rng([seed, stream])
        group = rng.random(len(p)) < chance
        yield from clump(family, p[group], n, spread, lo, hi, mask[group])
    # Broken fingers of exposed stone in wind-scoured snow. Keep the
    # course exclusion but carry these forms all the way up the summit.
    rng = np.random.default_rng([seed, 10])
    caps = rng.random(len(p)) < .47
    yield from clump("nunatak", p[caps], 4, 17, 4., 25., (y[caps] > 1980) & (slope[caps] < 1.32))
    summit = rng.uniform((-890,-5330),(120,-4600),(290,2))
    yield from clump("nunatak", summit, 3, 5, 1.1, 7.)
    # Accents below the tree line only where the underlying ground permits.
    rng = np.random.default_rng([seed, 11])
    low = rng.random(len(p)) < .19
    strand = (y < 790) & (wet > 0) & (wet < 160) & (slope < .38)
    yield from clump("shingle", p[low], 3, 5, .82, 4.7, strand[low])
    if waterways:
        for i, course in enumerate(COURSES):
            c = channel(course)
            tangent = np.gradient(c[:, :2], axis=0)
            side = tangent[:, ::-1] * [-1, 1]
            side /= np.linalg.norm(side, axis=1, keepdims=True)
            for sign in (-1, 1):
                rng = np.random.default_rng([seed, 12, i, int(sign > 0)])
                for family, n, spread, setback, lo, hi in [
                    ("bank", 4, 14, 7, 2., 19.), ("fern", 4, 5, 29, 1., 2.4),
                    ("grass", 5, 3, 19, .65, 1.65), ("shrub", 3, 6, 58, 1.6, 4.3)
                ]:
                    idx = rng.choice(len(c), len(c)//2, replace=False)
                    edge = c[:, 3] * rng.uniform(.91, 1.10, len(c)) + setback
                    yield from clump(family, (c[:, :2] + sign*side*edge[:, None])[idx],
                                     n, spread, lo, hi)

    # Boulders, fern colonies and occasional broken timber along the
    # lower woodland slopes. Keep this final stream independent of the
    # shoreline and waterway budgets so editing a river cannot move it.
    rng = np.random.default_rng(seed + 1747)
    line = min(1040., snow_line-590.) if snow_line > 0 else 1040.
    eligible = (canopy > .32) & (y > 115) & (y < line) & (slope < .39) & (wet > 12)
    active = rng.random(len(p)) < .34
    patches, eligible = p[active], eligible[active]
    yield from clump("moraine", patches, 1, 1.2, 1.9, 5.2, eligible)
    yield from clump("moraine", patches, 3, 3.2, .47, 1.88, eligible)
    yield from clump("woodfern", patches, 4, 3.8, .69, 1.48, eligible)
    yield from clump("wood", patches[::3], 1, 5., .83, 2.45, eligible[::3])
    if oxalis:
        yield from clump("oxalis", patches[::2], 7, 2.6, .24, .52, eligible[::2])
    # Windthrow lives in small, irregular pockets under closed crowns. Give
    # each family its own stream so adding a scan never moves the other props.
    if timber:
        rng = np.random.default_rng([seed, 21])
        broken = rng.random(len(p)) < .61
        under = (canopy > .42) & (wet > 8) & (y < line) & (slope < .32)
        roots = []
        for i, (family, stride, count, spread, lo, hi) in enumerate((
                ("snag", 3, 1, 2., 1.15, 3.8),
                ("windfall", 2, 1, 3., 2.4, 5.7),
                ("twig", 1, 4, 3.7, .56, 1.78))):
            if family in timber:
                rng = np.random.default_rng([seed, 22+i])
                for row in clump(family, p[broken][::stride], count, spread,
                                 lo, hi, under[broken][::stride]):
                    if family == "snag":
                        roots.append((row[1], row[3], row[5]))
                    yield row
        # A local windbreak collects fern colonies in its lee. Key each
        # pocket separately so cutting one tree leaves distant sites fixed.
        for x, z, size in roots:
            rng = np.random.default_rng(struct.unpack("<4I", struct.pack("<dd", x, z)))
            if rng.random() < .18:
                continue
            center = np.array([[x, z]])
            yield from clump("woodfern", center, 8, 1.77, .44, 1.12, stumps=[size])
            if oxalis:
                yield from clump("oxalis", center, 6, 1.57, .22, .39, stumps=[size])


def meadow_stone(height, levels, sand, density, route, snow_line, bumps, sea, seed=6228):
    """Short runs of partly exposed granite in the open pasture.

    Each train follows one fracture, with smaller, lower crowns at its
    ends. Check the actual ground at every displaced site, so a group
    cannot spill across a bank into water, a dune or the descent.
    """
    from island_skirts import terrain_y

    rng = np.random.default_rng(seed)
    q = rng.uniform(-15500., 15500., (124000, 2))
    # Add a second, more closely spaced belt on the pasture above
    # the long lake shores. Draw from their authored centre lines.
    if levels is not None:
        belts = []
        for i, course in enumerate(COURSES):
            river = channel(course)
            lake = river[river[:, 2] == river[np.argmax(river[:, 3]), 2]]
            bank = np.random.default_rng([seed, i, 17])
            tangent = np.gradient(lake[:, :2], axis=0)
            side = tangent[:, ::-1] * [-1., 1.]
            side /= np.linalg.norm(side, axis=1, keepdims=True)
            index = bank.integers(len(lake), size=800)
            distance = (lake[index, 3] + bank.uniform(24., 235., len(index))) * bank.choice([-1, 1], len(index))
            belts.append(lake[index, :2] + side[index]*distance[:, None] + bank.uniform(-18., 18., (len(index), 2)))
        q = np.vstack([q, *belts])
    bearing = .18 + 1.64*_groves(*(q/660.).T)
    strike = np.column_stack((np.cos(bearing), np.sin(bearing)))
    # Draw all offsets before filtering. The size of one painted clearing
    # must not change any other rock's identity.
    dist = np.array([0., -1., 1.]) * rng.uniform(1.34, 3.8, (len(q), 3))
    across = rng.uniform(-.72, .72, dist.shape)
    sites = q[:, None] + strike[:, None]*dist[..., None]
    sites += strike[:, None, ::-1]*[-1., 1.]*across[..., None]
    yaw = rng.uniform(-.38, .38, dist.shape) - bearing[:, None]
    scale = rng.uniform(1.85, 3.9, dist.shape)*[1., .61, .74]
    stretch = rng.uniform(.87, 1.39, dist.shape)
    # Keep the axis of the fracture but reverse some exposed faces so
    # a group cannot read as a row of identical, parallel slabs.
    yaw += np.random.default_rng([seed, 81]).integers(2, size=dist.shape)*math.pi
    valid = rng.random(dist.shape) < [1., .79, .58]
    valid &= (_groves(*(q/111.).T) > .28)[:, None]
    q, yaw, scale, stretch = sites[valid], yaw[valid], scale[valid], stretch[valid]
    h = near_ground(height, q, bumps, sea)
    grade = np.linalg.norm(surface_grade(height, q, bumps, sea), axis=1)
    ceiling = min(845., snow_line-590.) if snow_line > 0 else 845.
    # Require meadow or the grassier side of the coastal transition.
    ok = (terrain_y(density, q) < 33) & (terrain_y(sand, q) < 78)
    ok &= (grade < .26) & (h > sea+6.) & (h < ceiling)
    ok &= route_clearance(*q.T, route) > 42.+scale
    if levels is not None:
        # Max over a footprint first. Linear filtering against the dry
        # sentinel otherwise underestimates the height at the shore.
        flood = cv2.dilate(levels, np.ones((3, 3), "u1"))
        water = terrain_y(flood, q)*(5120./65535.) - 512.
        ok &= h > water + 2. + scale
    for i in np.flatnonzero(ok):
        yield "erratic", q[i, 0], h[i], q[i, 1], yaw[i], scale[i], stretch[i]


def bank_scatter(height, levels, sand, route, snow_line, bumps, sea, *, tall_grass, seed=6302, shoals=False, flotsam=False):
    """Find both shores on the rendered bed, then keep the final jittered contacts in band."""
    from scipy.ndimage import map_coordinates
    from island_skirts import terrain_y

    def clearance(q):
        texels = ((q[:, ::-1]+20000) * (len(levels)/40000) - .5).T
        level = map_coordinates(levels, texels, order=1, output=float, mode="nearest")
        level = level * (5120./65535.) - 512.
        return near_ground(height, q, bumps, sea) - level

    for i, course in enumerate(COURSES):
        p = channel(course)
        arc = np.r_[0., np.linalg.norm(np.diff(p[:, :2], axis=0), axis=1).cumsum()]
        for sign in (-1, 1):
            rng = np.random.default_rng([seed, i, int(sign > 0)])
            s = np.arange(245., arc[-1]-120., 11.)
            s += rng.uniform(-5., 5., len(s))
            c = np.column_stack([np.interp(s, arc, values) for values in p.T])
            tangent = np.gradient(c[:, :2], axis=0)
            tangent /= np.linalg.norm(tangent, axis=1, keepdims=True)
            side = tangent[:, ::-1] * [-sign, sign]
            lo, hi = .42*c[:, 3], 1.25*c[:, 3] + 30
            for _ in range(13):
                mid = .5*(lo+hi)
                inside = clearance(c[:, :2] + side*mid[:, None]) < 0
                lo, hi = np.where(inside, mid, lo), np.where(inside, hi, mid)
            shore = c[:, :2] + side*hi[:, None]
            valid = (c[:, 2] > sea + 18) & (np.abs(clearance(shore)) < .18)
            # A waterline search may find a dry midstream rock rib. It can
            # carry cobbles, but reeds and stranded wood need an outer bank.
            steep = np.interp(s, arc, -np.gradient(p[:, 2], arc)) > .09
            bank = bank_radius(*shore.T, c[:, 3])
            outer = ~steep | (hi >= np.maximum(.735*c[:, 3], bank-1.6))
            # Gravel bars and exposed headlands, separated by open reaches.
            bar = _groves(shore[:, 0]/58., shore[:, 1]/58.)
            for kind, copies, chance, size0, size1, inland in (
                    ("cobble", 1, .61, .8, 3.65, .05),
                    ("cobble", 4, .44, .17, .85, .58),
                    ("driftwood", 1, .225, .75, 2.45, 1.6),
                    ("bankgrass", 4, .38, .52, 1.42, 6.2)):
                plant = kind == "bankgrass"
                if plant and not tall_grass:
                    continue
                prob = chance + np.clip(bar, -.48, .48) * (-.45 if plant else .61) * min(1., chance*3.)
                # Consume the same samples even where a changed section
                # of the terrain has removed or added a valid beach.
                idx = np.repeat(np.arange(len(s)), copies)
                chosen = valid & (rng.random(len(s)) < prob)
                if plant or kind == "driftwood":
                    chosen &= outer
                q = (shore[idx] + rng.normal(0, 1.9, (len(idx), 1))*tangent[idx] +
                     rng.normal(inland, 1.3 if plant else .66, (len(idx), 1))*side[idx])
                size = np.exp(rng.uniform(np.log(size0), np.log(size1), len(q)))
                h = near_ground(height, q, bumps, sea)
                dry = clearance(q)
                dx = terrain_y(height, q+[4, 0]) - terrain_y(height, q-[4, 0])
                dz = terrain_y(height, q+[0, 4]) - terrain_y(height, q-[0, 4])
                grade = np.hypot(dx, dz) / 8.
                keep = chosen[idx] & (route_clearance(*q.T, route) > 42 + size)
                angle = rng.uniform(-math.pi, math.pi, len(q))
                stretch = np.ones(len(q))
                if plant:
                    keep &= (dry > .84) & (dry < 4.8) & (grade < .53)
                    keep &= h < (min(980., snow_line-590.) if snow_line > 0 else 980.)
                    keep &= terrain_y(sand, q) < 70
                elif kind == "driftwood":
                    keep &= (dry > .04) & (dry < 1.4) & (grade < .42) & (h < 1200.)
                    # glTF yaw maps +X to (cos(yaw), -sin(yaw)) in XZ.
                    # Lay the log across the grade, never up the bank.
                    angle = np.arctan2(dx, dz) + rng.normal(0, .16, len(q))
                else:
                    keep &= (dry > -.13*size) & (dry < 1.55) & (grade < .82)
                    stretch = rng.uniform(.72, 1.15, len(q))
                for j in np.flatnonzero(keep):
                    yield kind, q[j, 0], h[j], q[j, 1], angle[j], size[j], stretch[j]

            if flotsam:
                # The high water mark collects splintered wood where flow
                # slows on gently sloping shelves. Use a separate stream
                # so the additional layer never perturbs existing stones.
                wood = np.random.default_rng([seed, i, int(sign > 0), 34])
                idx = np.repeat(np.arange(len(s)), 3)
                anchor = shore + wood.uniform(1., 5., (len(s), 1))*side
                q = (anchor[idx] + wood.normal(0., .95, (len(idx), 1))*tangent[idx] +
                     wood.normal(0., .52, (len(idx), 1))*side[idx])
                size = wood.uniform(.72, 2.6, len(q)) * np.tile([1., .64, .48], len(s))
                dry = clearance(q)
                bed = near_ground(height, q, bumps, sea)
                grade = surface_grade(height, q, bumps, sea)
                angle = np.arctan2(grade[:, 0], grade[:, 1]) + wood.normal(0., .42, len(q))
                choose = wood.random(len(s)) < np.clip(.25-.31*bar, .05, .49)
                keep = valid[idx] & outer[idx] & choose[idx] & (np.linalg.norm(grade, axis=1) < .42)
                keep &= (dry > .24) & (dry < 1.33) & (bed < 1060.) & (bed > sea+9.)
                keep &= route_clearance(*q.T, route) > 42 + size
                for j in np.flatnonzero(keep):
                    yield "washwood", q[j, 0], bed[j], q[j, 1], angle[j], size[j], 1.

            if not shoals:
                continue
            # Gravel bars point along the flow. Anchor each fan to the local
            # waterline and grade the sizes outward from its leading stone.
            # Precompute offsets before applying masks to keep sites stable.
            fan = np.random.default_rng([seed, i, int(sign > 0), 33])
            size = np.exp(fan.uniform(np.log(.81), np.log(3.9), len(s)))
            anchor = (shore + fan.uniform(-3., 3., (len(s), 1))*tangent -
                      fan.uniform(.08, 2.8, (len(s), 1))*side)
            chosen = valid & (fan.random(len(s)) < np.clip(.46 + .9*bar, .08, .9))
            k = 6
            idx = np.repeat(np.arange(len(s)), k)
            offset = np.tile([0., .62, -.67, 1.08, 1.63, -1.27], len(s))
            radius = size[idx] * np.tile([1., .49, .31, .26, .15, .16], len(s))
            axis = tangent[idx] * (offset*size[idx])[:, None]
            q = anchor[idx] + axis + fan.normal(0., .29, (len(idx), 1))*side[idx]*size[idx, None]
            angle = np.arctan2(-tangent[idx, 1], tangent[idx, 0]) + fan.normal(0., .71, len(idx))
            stretch = fan.uniform(.64, 1.08, len(q))
            h = near_ground(height, q, bumps, sea)
            dry = clearance(q)
            slope = np.linalg.norm(surface_grade(height, q, bumps, sea), axis=1)
            keep = chosen[idx] & (route_clearance(*q.T, route) > 42 + radius)
            keep &= (dry > -.52*radius) & (dry < .84) & (slope < .79) & (h > sea + 8)
            for j in np.flatnonzero(keep):
                yield "shoal", q[j, 0], h[j], q[j, 1], angle[j], radius[j], stretch[j]


# Outcrops around the western inlet, from the lake head to the gorge.
# x, z, width and relative height. Breaks let wooded gullies reach the water.
WEST_SCARPS = (
    (-6828, -3675, 96, 1.18), (-6715, -3584, 146, 1.28),
    (-6618, -3428, 92, 1.49), (-6545, -3415, 118, 1.76),
    (-6452, -3408, 165, 1.36), (-6380, -3315, 94, 1.72),
    (-6355, -3182, 103, 1.24), (-6223, -3130, 144, 1.43),
    (-6148, -3067, 77, 1.23),
)


def lake_scarps(height, levels, route, *, anchors=WEST_SCARPS):
    """Match the strike of each jointed spur to its local valley wall."""
    from island_skirts import terrain_y

    points = np.asarray(anchors, dtype=float)
    if not points.size:
        return
    centers = points[:, :2]
    dx = terrain_y(height, centers+[30, 0]) - terrain_y(height, centers-[30, 0])
    dz = terrain_y(height, centers+[0, 30]) - terrain_y(height, centers-[0, 30])
    uphill = np.arctan2(dx, dz)
    rows = []
    for (x, z, width, tall), angle in zip(points, uphill):
        # The parent, a shorter split shoulder and the detached lower steps
        # share a fracture direction. A change to a neighbouring spur must
        # never move the joints of this one.
        rng = np.random.default_rng(struct.unpack("<4I", struct.pack("<dd", x, z)))
        if route_clearance(x, z, route) <= width + 42.:
            continue
        side = rng.choice([-1., 1.])
        along = np.array([math.cos(angle), -math.sin(angle)])
        down = along[::-1] * [1., -1.]
        for row, (offset, drop, scale, lift) in enumerate((
                (0., 0., 1., 1.), (.38, .11, .71, .91), (-.18, .41, .67, 1.13),
                (.26, .62, .52, .87), (-.26, .84, .42, .77))):
            origin = [x, z] + width*(side*offset*along + drop*down)
            if row:
                origin += width*rng.uniform(-.08, .08, 2)
                scale *= rng.uniform(.86, 1.16)
            rows.append((*origin, angle+rng.uniform(-.27, .27), width*scale, tall*lift))
    if not rows:
        return
    xz = np.asarray(rows)[:, :2]
    ground = terrain_y(height, xz)
    water = terrain_y(levels, xz)*(5120./65535.) - 512.
    slope = np.hypot(terrain_y(height, xz+[12, 0])-terrain_y(height, xz-[12, 0]),
                     terrain_y(height, xz+[0, 12])-terrain_y(height, xz-[0, 12]))/24.
    width = np.asarray(rows)[:, 3]
    place = (ground > np.maximum(494., water) + width*.72) & (ground < 1100.)
    place &= (slope > .53) & (slope < 2.85)
    place &= route_clearance(*xz.T, route) > width + 42.
    for (x, z, yaw, size, stretch), y, ok in zip(rows, ground, place):
        if ok:
            yield "crag", x, float(y), z, float(yaw), size, stretch


def lake_margin(height, levels, sand, route, bumps, sea, *, features, seed=76849, courses=COURSES):
    """Dress both sides of level reaches, including coves missed by the centre line."""
    from island_skirts import terrain_y
    from scipy.ndimage import map_coordinates
    from scipy.special import ndtri

    def water(q):
        coord = ((q[:, ::-1] + 20000.) * (len(levels)/40000.) - .5).T
        return map_coordinates(levels, coord, order=1, mode="nearest", output=float) * (5120./65535.) - 512.

    def bed(q):
        return near_ground(height, q, bumps, sea)

    for course in courses:
        # The widest control point names the lake. Only use actual
        # plateau water in the ribbon, avoiding rapids and dry valleys.
        line = np.asarray(course)
        level = line[np.argmax(line[:, 3]), 2]
        lake = line[line[:, 2] == level]
        if len(lake) < 2 or level <= sea+8.:
            continue
        reach = lake[:, 3].max()*1.25 + 64.
        # Trace the same near triangles as the runtime. In contrast to
        # one offset per river station this also finds sheltered inlets.
        step = 1000./128.
        lo = np.floor((lake[:, :2].min(axis=0)-reach) / step).astype(int)
        hi = np.ceil((lake[:, :2].max(axis=0)+reach) / step).astype(int)
        z, x = np.mgrid[lo[1]:hi[1]+1, lo[0]:hi[0]+1]
        q = np.stack((x, z), axis=-1)*step
        rise = bed(q.reshape(-1, 2)).reshape(x.shape) - level
        contacts, keys = [], []
        for axis in (0, 1):
            y = np.moveaxis(rise, axis, 0)
            p = np.moveaxis(q, axis, 0)
            edges = (y[:-1] > 0) != (y[1:] > 0)
            a, b = p[:-1][edges], p[1:][edges]
            f = y[:-1][edges] / (y[:-1][edges] - y[1:][edges])
            contacts.append(a + (b-a)*f[:, None])
            # Key by the global grid edge, including its direction. A local
            # change to a cove must not rearrange any other reach.
            ex, ez = np.rint((a+20000.)/step).astype("u4").T
            keys.append(2*(ez*5121+ex)+axis)
        shore = np.concatenate(contacts)
        if not len(shore):
            continue
        # Reject the hidden part of the mathematical isoline. A point
        # is a shoreline only where the local mesh also touches water.
        live = (np.abs(water(shore)-level) < .1) & (np.abs(bed(shore)-level) < .48)
        shore = shore[live]
        edges = np.concatenate(keys)[live]
        if not len(shore):
            continue
        slope = surface_grade(height, shore, bumps, sea)
        up = slope / np.maximum(.001, np.linalg.norm(slope, axis=1, keepdims=True))
        across = up[:, ::-1]*[-1., 1.]
        bars = _groves(shore[:, 0]/31., shore[:, 1]/31.)
        # Group size, spacing and rise vary with exposure. Separate
        # streams keep the rock positions independent of plant assets.
        for lane, kind, copies, chance, inland, width, length in (
                (0, "lakeblock", 3, .61, 4.65, 3.92, 2.64),
                (1, "lakeshard", 5, .76, -.13, 1.38, 2.27),
                (2, "lakewood", 1, .42, 3.23, 2.4, 1.88),
                (3, "rush", 5, .56, 1.82, 1.12, 1.36),
                (4, "lakebar", 3, .71, .76, .9, 2.45),
                (5, "banktuft", 4, .57, 3.42, 1.53, 1.65),
                (6, "plantain", 2, .38, 4.03, 1.44, 1.18),
                (7, "laketuft", 6, .69, 6.72, 2.67, 2.24)):
            if kind not in features:
                continue
            # Three shared draws per cluster and four per child.
            base = seed + 32*lane
            def draw(k):
                return cell_noise(edges, base+k).astype(float)
            def children(k):
                return np.column_stack([draw(3+4*j+k) for j in range(copies)]).ravel()
            def normal(u):
                return ndtri(u + .5/16777216.)

            ix = np.repeat(np.arange(len(shore)), copies)
            plants = kind in ("rush", "banktuft", "plantain", "laketuft")
            want = np.clip(chance + (-.72 if plants else .65)*bars, .08, .94)
            keep = (draw(0) < want)[ix]
            # Keep large rocks close to the high water mark on steep
            # banks. Allow them to spill across flats and gravel tongues.
            distance = (inland + width*normal(draw(1)))[:, None]
            if kind == "lakeblock":
                distance *= np.clip(.34/np.maximum(np.linalg.norm(slope, axis=1), .01), .25, 1.)[:, None]
            origin = shore + up*distance
            q = origin[ix] + across[ix]*length*normal(children(0))[:, None]
            q += up[ix]*(.59*length)*normal(children(1))[:, None]
            h = bed(q)
            level_here = water(q)
            clearance = h - level_here
            grade = surface_grade(height, q, bumps, sea)
            tilt = np.linalg.norm(grade, axis=1)
            keep &= np.abs(level_here-level) < .1
            keep &= tilt < (1.42 if kind == "lakeblock" else 1.08)
            yaw = np.arctan2(grade[:, 0], grade[:, 1])
            stretch = np.ones(len(ix))
            if kind == "lakeblock":
                size = (1.74 + 2.7*draw(2))[ix]*np.tile([1., .58, .38], len(shore))
                yaw += .59*normal(children(2))
                stretch = .89 + .42*children(3)
                keep &= (clearance > .38) & (clearance < 6.7)
            elif kind == "lakeshard":
                size = (.83 + 1.03*draw(2))[ix]*np.tile([1., .8, .57, .51, .38], len(shore))
                yaw += np.pi*(2*children(2)-1)
                stretch = .82 + .39*children(3)
                keep &= (clearance > -.64*size) & (clearance < .94)
            elif kind == "lakewood":
                size = 1.65 + 2.36*children(3)
                yaw += .33*normal(children(2)) + np.pi*(draw(2) > .5)
                keep &= (clearance > .3) & (clearance < 2.) & (tilt < .45)
            elif kind == "lakebar":
                # Keep the shoal in a narrow band that crosses the waterline.
                size = .66 + .67*children(3)
                yaw += .52*normal(children(2)) + np.pi*(children(0) > .5)
                keep &= (clearance > -.21) & (clearance < 1.48)
            elif kind == "laketuft":
                # Seed-bearing grass on the dry lip above the sedges.
                # Preserve patches of bare shingle and steep cuts.
                size = (.73 + .59*draw(2))[ix] * (.76 + .61*children(3))
                yaw += np.pi*(2*children(2)-1)
                keep &= (clearance > .84) & (clearance < 5.2)
                keep &= (terrain_y(sand, q) < 70) & (tilt < .61) & (h < 870.)
            elif kind in ("plantain", "banktuft"):
                flower = kind == "plantain"
                size = (.19 + .27*children(3)) if flower else (.36 + .53*children(3))
                yaw += np.pi*(2*children(2)-1)
                keep &= (clearance > (.81 if flower else .38)) & (clearance < 3.15)
                keep &= (terrain_y(sand, q) < 70) & (tilt < (.38 if flower else .59)) & (h < 870.)
            else:
                size = .31 + .65*children(3)
                yaw += np.pi*(2*children(2)-1)
                # Apply this after jitter, so no dry heath or deep water
                # inherits a rush just because the parent was in range.
                keep &= (clearance > .27) & (clearance < 1.42) & (tilt < .43)
                keep &= (terrain_y(sand, q) < 70) & (h < 870.)
            keep &= route_clearance(*q.T, route) > 42. + size
            for j in np.flatnonzero(keep):
                yield kind, q[j, 0], h[j], q[j, 1], yaw[j], size[j], stretch[j]


def step_outcrops(lip, into, height, ribbons, route, bumps, sea):
    """Choose one crest along each broken bed, spaced by its measured span."""
    from island_waters import water_at

    # The return bank of a side channel only exists beside a surviving
    # rib. Look back towards the main current for an exposed shoulder.
    samples = lip[:, None, :] + into[:, None, :]*np.array([6., 10., 14.])[None, :, None]
    ground = near_ground(height, samples.reshape(-1, 2), bumps, sea).reshape(samples.shape[:2])
    water = water_at(ribbons, samples, sea).reshape(ground.shape)
    rise = ground - water
    grades = np.abs(rise[:, 2]-rise[:, 0]) / 8.
    keep = (rise[:, 1] > 3.2) & (rise[:, 1] < 14.) & (grades < 1.)
    keep &= np.all(water > sea+22., axis=1) & (np.min(rise, axis=1) > .35)
    center = samples[:, 1]
    keep &= route_clearance(*center.T, route) > 85.
    score = np.minimum(rise[:, 1], 8.) - .28*grades
    selected = []
    for j in np.argsort(-score, kind="stable"):
        if not keep[j]:
            continue
        width = 24. + 1.28*score[j]
        if any(np.sum((center[j]-other)**2) < (.49*(width+size))**2 for other, size in selected):
            continue
        selected.append((center[j], width))
        angle = math.atan2(-into[j, 0], -into[j, 1])
        yield "riverbed", *map(float, (center[j, 0], ground[j, 1], center[j, 1], angle, width, 1.))


def rapid_steps(probes, rise, up, height, ribbons, sand, route, bumps, sea, features):
    """Dress the exposed side of a rib between two arms of a rapid.

    A dry-to-wet crossing looking OUT from the channel axis is a second
    bank facing away from the main flow. Select a high shoulder behind
    each crossing and a deep enough channel in front. Keep the stream
    open and align the successive shelves to the same local strike.
    """
    rows, edge = np.nonzero((rise[:, :-1] >= 0.) & (rise[:, 1:] < 0.))
    if not len(rows):
        return
    behind = np.maximum(edge-2, 0)
    ahead = np.minimum(edge+2, rise.shape[1]-1)
    keep = (rise[rows, behind] > 1.55) & (rise[rows, ahead] < -.25)
    rows, edge = rows[keep], edge[keep]
    if not len(rows):
        return
    t = rise[rows, edge]/(rise[rows, edge]-rise[rows, edge+1])
    lip = probes[rows, edge]*(1.-t[:, None]) + probes[rows, edge+1]*t[:, None]
    if "riverbed" in features:
        yield from step_outcrops(lip, -up[rows], height, ribbons, route, bumps, sea)
    # Offset a lower step beneath a larger, partially embedded sheet.
    # Only small angular debris sits at the scoured toe.
    yield from step_clusters(lip, -up[rows], height, ribbons, sand, route, bumps, sea, features, (
            ("ledge", .78, 5.85, .3, 8.4, .26),
            ("ledge", .62, 2.65, 1.6, 5.3, .32),
            ("rapid", .69, 1.2, -.9, 2.8, .83),
            ("lakeshard", .74, .6, .1, 1.61, 1.05),
            ("lakeshard", .61, 3.9, 1.1, 1.44, 1.08),
            ("riverbar", .91, 1.6, -.15, .84, 1.),
            ("riverbar", .84, 3.1, -1.68, .68, 1.),
            ("rivergrass", .42, 8.3, .68, .93, 1.)), seed=5100)
    # The opposite bank catches gravel and low fragments, not a second
    # row of massive ledges. Find the first positive crossing after the
    # wet interval. A missing crossing means the branch is still open.
    outer = (rise[rows] >= 0.) & (np.arange(rise.shape[1]) > edge[:, None]+1)
    j = np.flatnonzero(outer.any(axis=1))
    if not len(j):
        return
    k = outer[j].argmax(axis=1)
    a, b = rows[j], k-1
    w = -rise[a, b]/(rise[a, k]-rise[a, b])
    bank = probes[a, b]*(1.-w[:, None]) + probes[a, k]*w[:, None]
    yield from step_clusters(bank, up[a], height, ribbons, sand, route, bumps, sea, features,
                             (("spill", .64, .18, .64, 1.68, .89),
                              ("lakeshard", .71, .37, -.92, 1.23, .95),
                              ("riverbar", .96, .76, .3, .81, 1.),
                              ("riverbar", .90, 1.56, -1.14, .74, 1.),
                              ("riverbar", .74, 2.8, .7, .82, 1.),
                              ("riverbar", .56, 4.65, -1.2, .70, 1.)), seed=5260)


def step_clusters(lip, into, height, ribbons, sand, route, bumps, sea, features, layers, *, seed):
    from island_skirts import terrain_y
    from island_waters import water_at

    along = into[:, ::-1]*[-1., 1.]
    x, z = np.floor(lip*2.).astype("i4").view("u4").T
    keys = x*np.uint32(73856093) ^ z*np.uint32(19349663)
    heading = np.arctan2(-along[:, 1], along[:, 0]) + .46*_groves(lip[:, 0]/29., lip[:, 1]/23.)
    for lane, (kind, chance, offset, drift, width, stretch) in enumerate(layers):
        if kind not in features:
            continue
        def draw(k):
            return cell_noise(keys, seed + 8*lane+k).astype(float)
        chosen = draw(0) < chance
        size = width * (.72 + .62*draw(1))
        q = lip + into*(offset+(1.05 if kind == "spill" else 2.55)*(draw(2)-.5))[:, None] + along*(drift+2.7*(draw(3)-.5))[:, None]
        yaw = heading + (draw(4)-.5)*(.47 if kind == "ledge" else 4.2)
        ground = near_ground(height, q, bumps, sea)
        level = water_at(ribbons, q, sea)
        above = ground - level
        gradient = np.linalg.norm(surface_grade(height, q, bumps, sea), axis=1)
        low = 2.45 if kind == "rivergrass" else .62 if kind == "ledge" else -.22
        slope = .56 if kind == "rivergrass" else 1.08
        chosen &= (above >= low) & (above < 10.) & (level > sea+22.) & (gradient < slope)
        chosen &= (terrain_y(sand, q) < 70) & (route_clearance(*q.T, route) > 42. + size)
        aspect = stretch * (.82 + .39*draw(5))
        for j in np.flatnonzero(chosen):
            yield kind, q[j, 0], ground[j], q[j, 1], yaw[j], size[j], aspect[j]


def spaced_sites(points, active, priority, keys, radius):
    """Select local maxima. Break equal priorities independently of input order."""
    from scipy.spatial import cKDTree

    ids = np.flatnonzero(active)
    if len(ids) < 2:
        return ids
    a, b = cKDTree(points[ids]).query_pairs(radius, output_type="ndarray").T
    i, j = ids[a], ids[b]
    # Two bends can share a quantized shoreline key.
    x, z = points.T
    first = (keys[i] > keys[j]) | ((keys[i] == keys[j]) &
                                   ((x[i] > x[j]) | ((x[i] == x[j]) & (z[i] > z[j]))))
    wins = (priority[i] > priority[j]) | ((priority[i] == priority[j]) & first)
    keep = np.ones(len(ids), dtype=bool)
    keep[np.where(wins, b, a)] = False
    return ids[keep]


def rock_strike(grade, slope, dip=None):
    """Uphill and joint directions for non-flat ground in XZ."""
    uphill = grade/slope[:, None]
    strike = uphill[:, ::-1]*[1., -1.]
    if dip is not None:
        strike = np.cos(dip[:, None])*strike + np.sin(dip[:, None])*uphill
    return uphill, strike


def rapid_fringe(shore, up, keys, height, ribbons, sand, route, bumps, sea, features):
    """Drained pockets on the banks of mountain streams, above the spray.

    Start with selected groups along the flow. Look for an actual bench
    above the active gravel bar before distributing the individual crowns.
    """
    from island_skirts import terrain_y
    from island_waters import water_at

    if not features.intersection(("bankheath", "rivergrass")):
        return
    across = np.arange(2., 19., 1.)
    q = shore[:, None, :] + across[None, :, None] * up[:, None, :]
    p = q.reshape(-1, 2)
    water = water_at(ribbons, p, sea)
    rise = near_ground(height, p, bumps, sea) - water
    grade = np.linalg.norm(surface_grade(height, p, bumps, sea), axis=1)
    target = np.repeat(2.28 + 1.86*cell_noise(keys, 311), len(across))
    error = np.abs(rise-target) + .61*grade
    error[(water <= sea+22.) | (grade > .82) | (rise < 1.94) | (terrain_y(sand, p) >= 67)] = np.inf
    error = error.reshape(q.shape[:2])
    ix = np.flatnonzero((error.min(axis=1) < 1.15) & (cell_noise(keys, 312) < .63))
    if not len(ix):
        return
    p = q[ix, error[ix].argmin(axis=1)]
    along = up[ix, ::-1]*[-1., 1.]
    for kind, count, size, seed in (("rivergrass", 7, .85, 421), ("bankheath", 3, .50, 563)):
        if kind not in features:
            continue
        child = (np.repeat(keys[ix], count) ^
                 np.tile(np.arange(count, dtype="u4"), len(ix))*np.uint32(2654435761))

        def draw(lane):
            return cell_noise(child, seed + lane).reshape(-1, count)

        shift = 1.46 if kind == "rivergrass" else 1.04
        longitudinal = shift*(draw(0)+draw(1)-1.)
        lateral = .98*(draw(2)+draw(3)-1.)
        roots = (p[:, None, :] + along[:, None, :]*longitudinal[:, :, None]
                 + up[ix, None, :]*lateral[:, :, None]).reshape(-1, 2)
        ground = near_ground(height, roots, bumps, sea)
        level = water_at(ribbons, roots, sea)
        slope = np.linalg.norm(surface_grade(height, roots, bumps, sea), axis=1)
        gap = ground-level
        keep = (gap >= 1.85) & (gap < 5.3) & (slope < .82) & (level > sea+22.)
        keep &= (terrain_y(sand, roots) < 67) & (route_clearance(*roots.T, route) > 46.)
        # Do not pile alpha-tested crowns on top of one another. Keep a
        # local maximum of an independent priority field within each patch.
        ids = spaced_sites(roots, keep, draw(7).ravel(), child, .38*size)
        yaw = 2.*np.pi*draw(4).ravel()
        scale = size*(.68+.54*draw(5).ravel())
        stretch = .71+.41*draw(6).ravel()
        for j in ids:
            yield kind, *map(float, (roots[j, 0], ground[j], roots[j, 1], yaw[j], scale[j], stretch[j]))


def rapid_spurs(shore, up, keys, height, ribbons, density, sand, route, bumps, sea, features):
    """Expose runs of bedrock on steep, sparsely wooded valley sides."""
    from island_skirts import terrain_y
    from island_waters import water_at

    if "spill" not in features or density is None or not len(shore):
        return
    # Look above each flood bench. On a meandering bank the next point
    # can be outside the ribbon, so measure rise from the local shoreline
    # and check the water under every candidate independently.
    base = near_ground(height, shore, bumps, sea)
    along = up[:, ::-1]*[-1., 1.]
    distance = 25. + 59.*cell_noise(keys, 2301)
    p = shore + up*distance[:, None] + along*(cell_noise(keys, 2302)-.5)[:, None]*7.
    y = near_ground(height, p, bumps, sea)
    grade = surface_grade(height, p, bumps, sea)
    fall = np.linalg.norm(grade, axis=1)
    active = (y-base > 14.) & (y-base < 64.) & (y < 970.) & (fall > .47) & (fall < 1.32)
    active &= (terrain_y(density, p) < 68) & (terrain_y(sand, p) < 95)
    active &= (route_clearance(*p.T, route) > 61.) & (y-water_at(ribbons, p, sea) > 13.)
    # Leave space for open ground between the ribs. Suppress weaker
    # neighbours in world space so that two bends don't double the rock.
    priority = cell_noise(keys, 2303) + .21*fall
    ix = spaced_sites(p, active, priority, keys, 16.)
    if not len(ix):
        return
    uphill, strike = rock_strike(grade[ix], fall[ix])
    heading = np.arctan2(-strike[:, 1], strike[:, 0]) + .68*(cell_noise(keys[ix], 2304)-.5)
    span = 3.35 + 5.85*cell_noise(keys[ix], 2305)
    # A jointed face and smaller fallen blocks downslope. Keep heather
    # in the shoulders, where the finer soil collects away from the scree.
    for lane, (kind, lateral, climb, ratio, chance) in enumerate((
            ("spill", 0., 0., 1., 1.),
            ("spill", -.61, .10, .62, .83),
            ("spill", .45, -.22, .58, .88),
            ("spill", -.26, -.62, .30, .71),
            ("spill", .26, -.83, .25, .48),
            ("bankheath", -.81, -.48, .12, .94),
            ("bankheath", .81, .21, .14, .87),
            ("brushwood", .62, .34, .27, .61))):
        if kind not in features:
            continue
        def draw(k):
            return cell_noise(keys[ix], 2310+lane*8+k)
        scatter = 0. if lane == 0 else .36
        offset = (strike * (lateral+scatter*(draw(0)-.5))[:, None]
                  + uphill * (climb+scatter*(draw(1)-.5))[:, None])
        q = p[ix] + offset*span[:, None]
        bed = near_ground(height, q, bumps, sea)
        slope = np.linalg.norm(surface_grade(height, q, bumps, sea), axis=1)
        size = span*ratio*(.81+.38*draw(2))
        yaw = heading + (draw(3)-.5)*(.34 if lane < 3 else 3.84)
        stretch = .67+.44*draw(4)
        woody = kind != "spill"
        valid = (draw(5) < chance) & (slope < (.84 if woody else 1.37)) & (bed < 980.)
        valid &= (terrain_y(sand, q) < (76 if woody else 99)) & (terrain_y(density, q) < 92)
        valid &= (bed-base[ix] > 10.) & (bed-water_at(ribbons, q, sea) > 9.)
        valid &= route_clearance(*q.T, route) > 42.+size
        for j in np.flatnonzero(valid):
            yield kind, *map(float, (q[j, 0], bed[j], q[j, 1], yaw[j], size[j], stretch[j]))


def ravine_shelves(shore, up, keys, height, ribbons, density, sand, route, bumps, sea, features):
    """Narrow joints on the steep, open flanks above a rapid."""
    from island_skirts import terrain_y
    from island_waters import water_at

    if "rib" not in features or density is None or not len(shore):
        return
    base = near_ground(height, shore, bumps, sea)
    bands = 6
    row = np.repeat(np.arange(len(shore)), bands)
    across = np.tile(np.arange(bands, dtype="u4"), len(shore))
    key = keys[row] ^ (across*np.uint32(2654435761))
    offset = 21. + (across + cell_noise(key, 3301))*14.
    p = (shore[row] + up[row]*offset[:, None]
         + up[row, ::-1]*[1., -1.]*(cell_noise(key, 3302)-.5)[:, None]*6.)
    y = near_ground(height, p, bumps, sea)
    grade = surface_grade(height, p, bumps, sea)
    slope = np.linalg.norm(grade, axis=1)
    gap = y-base[row]
    disjoint = _groves(p[:, 0]/43., p[:, 1]/39.)
    active = (gap > 11.) & (gap < 84.) & (slope > .52) & (slope < 1.65)
    active &= (y < 980.) & (terrain_y(density, p) < 70) & (terrain_y(sand, p) < 102)
    active &= (y-water_at(ribbons, p, sea) > 10.) & (route_clearance(*p.T, route) > 58.)
    active &= disjoint > -.24
    priority = cell_noise(key, 3303) + .21*slope
    ix = spaced_sites(p, active, priority, key, 7.2)
    if not len(ix):
        return
    # Fracture runs obliquely to the contour. Use the same strike in a
    # neighbourhood to read as exposed stratigraphy instead of rubble.
    uphill, strike = rock_strike(grade[ix], slope[ix], .39 + .55*disjoint[ix])
    heading = np.arctan2(-strike[:, 1], strike[:, 0])
    span = 2.45 + 3.35*cell_noise(key[ix], 3304)
    for lane, (kind, count, lateral, climb, spread, scale, chance) in enumerate((
            ("rib", 1, 0., 0., 0., 1., 1.),
            ("taluschip", 3, -.48, -.13, .86, 1.34, .82),
            ("taluschip", 3, .46, -.09, 1.22, 1.10, .58),
            ("rivergrass", 8, .26, .64, 1.82, .93, .90),
            ("bankheath", 6, .67, .21, 1.48, .72, .84),
            ("brushwood", 2, -.48, -.54, .85, 1.01, .56),
            ("rivergrass", 4, -.23, -.75, 1.35, .79, .64),
            ("slopebar", 2, .07, -.46, 1.58, .59, .74))):
        if kind not in features:
            continue
        selected = np.repeat(np.flatnonzero(cell_noise(key[ix], 3320+lane) < chance), count)
        if not len(selected):
            continue
        child = (key[ix[selected]] ^ np.tile(np.arange(count, dtype="u4"),
                                             len(selected)//count)*np.uint32(2654435761))

        def draw(k):
            return cell_noise(child, 3360+8*lane+k)

        plants = kind in FOLIAGE
        q = (p[ix] + (strike*lateral+uphill*climb)*span[:, None])[selected]
        q += (strike[selected]*(draw(0)+draw(1)-1.)[:, None]
              + uphill[selected]*(draw(2)+draw(3)-1.)[:, None]) * spread
        bed = near_ground(height, q, bumps, sea)
        grade = np.linalg.norm(surface_grade(height, q, bumps, sea), axis=1)
        size = span[selected] if kind == "rib" else scale*(.78+.49*draw(4))
        angle = heading[selected] + (draw(5)-.5)*(.21 if kind == "rib" else 3.57)
        stretch = (.80 if kind == "rib" else .94) + .29*draw(6)
        accept = (grade < (1.09 if plants else 1.68)) & (bed < 985.)
        accept &= (terrain_y(sand, q) < (81 if plants else 105))
        accept &= (bed-water_at(ribbons, q, sea) > 7.) & (route_clearance(*q.T, route) > 42.+size)
        ids = spaced_sites(q, accept, draw(7), child, .48*scale) if plants else np.flatnonzero(accept)
        for j in ids:
            yield kind, *map(float, (q[j, 0], bed[j], q[j, 1], angle[j], size[j], stretch[j]))


def rock_pockets(contacts, clear, height, density, sand, ribbons, route, bumps, sea, features):
    """Set dry grass, heath and loose chips along an outcrop's actual toe."""
    from island_skirts import terrain_y
    from island_waters import water_at
    from scipy.spatial import cKDTree

    if not contacts or not features.intersection({"rivergrass", "bankheath", "slopebar"}):
        return
    # Trace the outside of each convex terrain intersection. Alternate
    # gravel with pockets of old grass instead of forming a complete ring.
    keys, sections = zip(*contacts)
    rim = np.asarray(sections)
    n = rim.shape[1]
    # The same polygon survives a reorder of other groups in the cook.
    count = np.clip(np.ceil(np.ptp(rim, axis=1).max(axis=1)*.84), 3, 10).astype(int)
    parent = np.repeat(np.arange(len(rim)), count)
    lane = np.arange(len(parent)) - np.repeat(count.cumsum()-count, count)
    phase = cell_noise(np.asarray(keys, dtype="u4"), 3422)
    key = np.asarray(keys, dtype="u4")[parent] ^ (lane.astype("u4")*np.uint32(2654435761))
    u = n*(phase[parent] + (lane + .65*cell_noise(key, 3423))/count[parent])
    segment = np.floor(u).astype(int)
    start = rim[parent, segment % n]
    step = rim[parent, (segment+1) % n] - start
    origin = start + step*(u-segment)[:, None]
    tangent = step / np.maximum(1.e-6, np.linalg.norm(step, axis=1, keepdims=True))
    out = tangent[:, ::-1]*[1., -1.]
    interior = np.sum(out*(origin-rim.mean(axis=1)[parent]), axis=1) < 0.
    out[interior] *= -1.
    occupied = [(x,z) for kind, x, _, z, *_ in clear
                if kind in FOLIAGE or kind in ("taluschip", "spill", "lakebar", "slopebar")]
    tree = cKDTree(occupied) if occupied else None
    cover = cell_noise(key, 3424)
    for k, (kind, replicas, lo, hi, size) in enumerate((
            ("bankheath", 4, .00, .33, .71),
            ("rivergrass", 4, .33, .72, .83),
            ("slopebar", 1, .72, 1., .49))):
        if kind not in features:
            continue
        pick = np.repeat(np.flatnonzero((cover >= lo) & (cover < hi)), replicas)
        if not len(pick):
            continue
        child = key[pick] ^ (np.arange(len(pick), dtype="u4")%replicas)*np.uint32(2246822519)

        def roll(i):
            return cell_noise(child, 3430 + k*10 + i)

        along = (roll(0)-.5)*1.76
        away = .22 + .92*roll(1)*roll(2)
        q = origin[pick] + tangent[pick]*along[:, None] + out[pick]*away[:, None]
        level = near_ground(height, q, bumps, sea)
        slope = np.linalg.norm(surface_grade(height, q, bumps, sea), axis=1)
        valid = (slope < 1.15) & (level < 985.) & (level-water_at(ribbons, q, sea) > 7.)
        valid &= (terrain_y(density, q) < 86) & (terrain_y(sand, q) < 81)
        valid &= route_clearance(*q.T, route) > 44.
        if tree is not None:
            valid &= tree.query(q)[0] > .43
        ids = spaced_sites(q, valid, roll(3), child, .38)
        angle = np.arctan2(-tangent[pick, 1], tangent[pick, 0]) + (roll(4)-.5)*3.
        scale = size*(.68+.54*roll(5))
        stretch = .88+.35*roll(6)
        for j in ids:
            yield kind, *map(float, (q[j, 0], level[j], q[j, 1], angle[j], scale[j], stretch[j]))


def rapid_margin(height, ribbons, sand, route, bumps, sea, *, features, density=None, courses=COURSES):
    """Dress both banks of the steep inlets above the island's three lakes."""
    from island_skirts import terrain_y
    from island_waters import water_at
    from scipy.special import ndtri

    # Probe the visible edge of the ribbon, not the valley centre line.
    # Ignore the exposed islands in the middle when finding the high bank.
    banks = []
    for path in courses:
        line = channel(path)
        level = line[np.argmax(line[:, 3]), 2]
        arc = np.r_[0., np.linalg.norm(np.diff(line[:, :2], axis=0), axis=1).cumsum()]
        stations = np.arange(0., arc[-1], 3.5)
        grade = np.interp(stations, arc, -np.gradient(line[:, 2], arc))
        centers = np.column_stack([np.interp(stations, arc, v) for v in line.T])
        keep = (grade > .16) & (centers[:, 2] > level+9.) & (centers[:, 2] < min(level+385., 900.))
        if not keep.any():
            continue
        tangent = np.column_stack([np.interp(stations[keep], arc, v)
                                   for v in np.gradient(line[:, :2], arc, axis=0).T])
        tangent /= np.maximum(.001, np.linalg.norm(tangent, axis=1, keepdims=True))
        across = tangent[:, ::-1] * [1., -1.]
        centers = centers[keep]
        reach = centers[:, 3, None] * np.linspace(.62, 1.37, 25)
        for side in (-across, across):
            banks.append((centers[:, :2], side, reach))

    if not banks:
        return
    center, up, reach = (np.vstack(v) for v in zip(*banks))
    probes = center[:, None, :] + up[:, None, :]*reach[:, :, None]
    q = probes.reshape(-1, 2)
    water = water_at(ribbons, q, sea)
    rise = (near_ground(height, q, bumps, sea)-water).reshape(reach.shape)
    yield from rapid_steps(probes, rise, up, height, ribbons, sand, route, bumps, sea, features)
    wet = rise < 0.
    rows = np.flatnonzero(wet.any(axis=1) & ~wet[:, -1])
    if not len(rows):
        return
    i = reach.shape[1]-1-wet[rows, ::-1].argmax(axis=1)
    t = -rise[rows, i]/(rise[rows, i+1]-rise[rows, i])
    shore = probes[rows, i]*(1.-t[:, None]) + probes[rows, i+1]*t[:, None]
    up = up[rows]
    along = up[:, ::-1]*[-1., 1.]
    x, z = np.floor(shore*2.).astype("i4").view("u4").T
    keys = x*np.uint32(73856093) ^ z*np.uint32(19349663)
    yield from rapid_fringe(shore, up, keys, height, ribbons, sand, route, bumps, sea, features)
    yield from rapid_spurs(shore, up, keys, height, ribbons, density, sand, route, bumps, sea, features)
    yield from ravine_shelves(shore, up, keys, height, ribbons, density, sand, route, bumps, sea, features)
    exposure = _groves(shore[:, 0]/28., shore[:, 1]/23.)
    # Small stones collect at the water's edge. Rooted plants sit
    # farther up on shelves beyond the passing wave crests.
    for lane, (kind, count, chance, offset, spread, lo, hi, slope, scale) in enumerate((
            ("riverbar", 6, .69, 3.4, 4.1, -.26, 4.9, .92, .59),
            ("lakeshard", 4, .60, 2.8, 4.6, -.28, 4.4, 1., 1.48),
            ("lakeblock", 3, .32, 7.7, 6.3, .18, 8.5, 1.15, 3.18),
            ("rivergrass", 8, .74, 10.5, 4.9, 1.85, 8.9, .79, 1.29),
            ("brushwood", 4, .47, 14., 6.5, 2.3, 10., .74, 1.35),
            ("plantain", 4, .36, 8., 4.3, 1.68, 5.3, .52, .35),
            # Tall shrubs establish above the flood shelves in patches
            # of finer sediment. Keep breaks between groups for bare rock.
            ("brushwood", 5, .46, 22., 6.4, 4.4, 16., .78, 1.74),
            ("rivergrass", 8, .68, 19.5, 6.2, 4.4, 14., .77, 1.45))):
        if kind not in features:
            continue
        plants = kind in FOLIAGE
        choice = chance + exposure*(-.47 if plants else .48)
        ix = np.repeat(np.flatnonzero(cell_noise(keys, 657+lane) < choice), count)
        if not len(ix):
            continue
        # Key the satellites by their parent instead of consuming one
        # random stream for the whole river. A moved bank stays local.
        child = keys[ix] ^ np.tile(np.arange(count, dtype="u4"), len(ix)//count)*np.uint32(2654435761)
        def draw(k):
            return cell_noise(child, 3719+8*lane+k).astype(float) + .5/16777216.
        q = (shore[ix] + up[ix]*(offset + spread*ndtri(draw(0)))[:, None]
             + along[ix]*(1.85*ndtri(draw(1)))[:, None])
        ground = near_ground(height, q, bumps, sea)
        level = water_at(ribbons, q, sea)
        rise = ground - level
        gradient = np.linalg.norm(surface_grade(height, q, bumps, sea), axis=1)
        size = scale*(.59 + .83*draw(2))
        yaw = np.pi*(2.*draw(3)-1.)
        stretch = .78 + .41*draw(4)
        ok = (rise >= lo) & (rise < hi) & (level > sea+22.) & (gradient < slope)
        ok &= (terrain_y(sand, q) < (67 if plants else 88))
        ok &= route_clearance(*q.T, route) > 42. + size
        for j in np.flatnonzero(ok):
            yield kind, q[j, 0], ground[j], q[j, 1], yaw[j], size[j], stretch[j]


def rapid_bank_variants(sites, groups, courses=COURSES, *, palette=None):
    """Use complete scan atlases beside a fast reach, including paired small outcrops."""
    from scipy.spatial import cKDTree

    scans = sorted((path, key) for group in ("roadwall", "roadslab")
                   for path, key in groups.get(group, ()) if key.startswith("Aset_rock_"))
    # Volcanic outcrops dominate the upper course. The river also exposes
    # granitic erratics. Leave the rounded coastal and lake sets alone.
    basalt = [s for s in scans if s[1].startswith("Aset_rock_volcanic_")]
    # Pair smaller rocks with the full scan by stem, except for red
    # sandstone. The steep reaches cut the grey intrusive shelf, so use
    # pieces of that same rock there when its native atlases are available.
    paired = {key: (path, key) for path, key in groups.get("bankscan", ())} if palette else {}
    granite = sorted((p, k) for p, k in groups.get("ledge", ()) if k.startswith("Aset_rock_granite_"))
    small = palette and (granite or paired)
    banks = [(x, z, size) for kind, x, _, z, _, size, _ in sites
             if kind == "bank" and (small if size < 4. else scans)]
    if not banks:
        return {}
    samples = []
    for path in courses:
        line = channel(path)
        arc = np.r_[0., np.linalg.norm(np.diff(line[:, :2], axis=0), axis=1).cumsum()]
        stations = np.arange(0., arc[-1], 8.)
        grade = np.interp(stations, arc, -np.gradient(line[:, 2], arc))
        section = np.column_stack([np.interp(stations, arc, v) for v in line.T])
        # Include the flats in the search. An adjacent steep segment
        # should never claim the bank at the outlet of a level lake.
        samples.append(np.column_stack((section[:, :2], section[:, 3], grade)))
    if not samples:
        return {}
    reaches = np.vstack(samples)
    distance, index = cKDTree(reaches[:, :2]).query([(x, z) for x, z, _ in banks])
    selected = {}
    for (x, z, size), d, (_, _, width, grade) in zip(banks, distance, reaches[index]):
        if grade < .09 or abs(d-width) > .14*width+38.:
            continue
        a, b = struct.unpack("<II", hashlib.blake2b(struct.pack("<dd", x, z), digest_size=8).digest())
        if size < 4.:
            _, _, mesh, _ = prototype_at("bank", x, z, palette, groups)
            prefix = mesh.stem.partition("_LOD")[0]
            match = paired.get(prefix)
            if granite and prefix.startswith("Aset_rock_sandstone_"):
                match = granite[b % len(granite)]
            if match:
                selected["bank", x, z] = "spill", *match
            continue
        pool = basalt if basalt and a & 1 else scans
        selected["bank", x, z] = "spill", *pool[b % len(pool)]
    return selected


def rapid_scatter(height, levels, route, bumps, sea, seed=49321):
    """Cluster fractured volcanic blocks on exposed ribs and in the shallows."""
    from scipy.ndimage import map_coordinates
    for i, course in enumerate(COURSES):
        rng = np.random.default_rng([seed, i])
        p = channel(course)
        arc = np.r_[0., np.linalg.norm(np.diff(p[:, :2], axis=0), axis=1).cumsum()]
        # Sample in metres to avoid concentrations at spline control points.
        s = np.arange(270., arc[-1]-140., 2.45)
        s += rng.uniform(-1.22, 1.22, len(s))
        grade = np.interp(s, arc, -np.gradient(p[:, 2], arc))
        s = s[grade > .13]
        if not len(s):
            continue
        c = np.column_stack([np.interp(s, arc, v) for v in p.T])
        tangent = np.column_stack([np.interp(s, arc, v) for v in np.gradient(p[:, :2], arc, axis=0).T])
        tangent /= np.linalg.norm(tangent, axis=1, keepdims=True)
        across = tangent[:, ::-1] * [1., -1.]
        anchor = c[:, :2] + across * (rng.uniform(-.86, .86, len(s)) * c[:, 3])[:, None]
        # A leading face and broken fragments, with overlapping edges.
        width = rng.uniform(4.5, 11.6, len(s))
        idx = np.repeat(np.arange(len(s)), 5)
        scale = width[idx] * np.tile([1., .57, .41, .26, .17], len(s))
        offset = np.tile([0., .54, -.53, .9, -.78], len(s))
        q = anchor[idx] + width[idx, None] * (across[idx]*offset[:, None] +
                                              tangent[idx]*rng.normal(0., .23, (len(idx), 1)))
        yaw = np.arctan2(-across[idx, 1], across[idx, 0]) + rng.normal(0., .43, len(idx))
        stretch = rng.uniform(.72, 1.2, len(idx))
        uv = ((q[:, ::-1]+20000) * (len(levels)/40000) - .5).T
        surface = map_coordinates(levels, uv, order=1, output=float) * (5120./65535.) - 512.
        bed = near_ground(height, q, bumps, sea)
        slope = np.linalg.norm(surface_grade(height, q, bumps, sea), axis=1)
        exposed = bed - surface
        keep = (exposed > -.31*scale) & (exposed < 9.) & (slope < 1.1)
        keep &= (bed > sea+22.) & (route_clearance(*q.T, route) > 42 + scale)
        for j in np.flatnonzero(keep):
            yield "rapid", q[j, 0], bed[j], q[j, 1], yaw[j], scale[j], stretch[j]


def ledge_scatter(height, levels, route, bumps, sea, seed=39015):
    """Anchor flattened outcrops to the tops of midstream bedrock ribs."""
    from scipy.ndimage import map_coordinates

    def contact(points):
        uv = ((points[:, ::-1]+20000) * (len(levels)/40000) - .5).T
        level = map_coordinates(levels, uv, order=1, output=float) * (5120./65535.) - 512.
        bed = near_ground(height, points, bumps, sea)
        return bed, bed-level

    for i, course in enumerate(COURSES):
        rng = np.random.default_rng([seed, i])
        p = channel(course)
        arc = np.r_[0., np.linalg.norm(np.diff(p[:, :2], axis=0), axis=1).cumsum()]
        s = np.arange(270., arc[-1]-140., 12.)
        s += rng.uniform(-3., 3., len(s))
        s = s[np.interp(s, arc, -np.gradient(p[:, 2], arc)) > .132]
        if not len(s):
            continue
        centers = np.column_stack([np.interp(s, arc, v) for v in p.T])
        t = np.column_stack([np.interp(s, arc, v) for v in np.gradient(p[:, :2], arc, axis=0).T])
        t /= np.linalg.norm(t, axis=1, keepdims=True)
        for sign in (-1, 1):
            side = t[:, ::-1] * [sign, -sign]
            cross = np.linspace(.18, .80, 8)
            probes = centers[:, None, :2] + side[:, None, :] * (centers[:, 3:]*cross)[:, :, None]
            _, dy = contact(probes.reshape(-1, 2))
            score = dy.reshape(probes.shape[:2]) + rng.uniform(-1.6, 1.6, probes.shape[:2])
            best = score.argmax(axis=1)
            rows = np.arange(len(s))
            sites = probes[rows, best]
            active = dy.reshape(score.shape)[rows, best] > 1.15
            # A common strike and a little offset give each group a cleft
            # and a broken downstream foot. Keep open runs between shelves.
            active &= rng.random(len(s)) < .83
            heading = np.arctan2(-side[:, 1], side[:, 0]) + rng.normal(0., .23, len(s))
            span = rng.uniform(11., 22., len(s))
            for along, across, ratio in ((0., 0., 1.), (.34, .18, .77), (-.18, -.56, .53)):
                width = span*ratio
                points = sites + span[:, None]*(t*along + side*across)
                ground, gap = contact(points)
                gradient = surface_grade(height, points, bumps, sea)
                angle = heading + rng.normal(.16, .14, len(s))
                rise = rng.uniform(.26, .53, len(s))
                valid = active & (gap > -.048*width) & (gap < 14.) & (ground > sea+22.)
                valid &= np.linalg.norm(gradient, axis=1) < 1.
                valid &= route_clearance(*points.T, route) > 42 + width
                for j in np.flatnonzero(valid):
                    yield "ledge", points[j, 0], ground[j], points[j, 1], angle[j], width[j], rise[j]


SCAN_PLANTS = {"ForestFern", "BlackOxalis", "TallGrass", "BankTuft", "Plantain", "FloweringHeath", "MoorGrass", "Brushwood"}


def landmark_variants(roads, palette, groups, source=None):
    """Resolve named landmarks against their own palette before placing any props."""
    selected = {}
    periods = {}
    if roads is None:
        return selected
    if roads.outcrops:
        from island_spall import PROFILE_NAMES, Neighbor, spall
        from scipy.spatial import cKDTree
        rock = {site: Neighbor(*site[1:], yaw, width, rise, PROFILE_NAMES.index(profile))
                for site, (yaw, width, rise, profile) in roads.outcrops.items()}
        masses = list(rock.values())
        nearby = cKDTree([(r.x, r.z) for r in masses])
    for site, stem in roads.prototypes.items():
        family = site[0]
        if family == "crag":
            if source is not None and stem not in periods:
                periods[stem] = period_metres(source / stem / stem)
            period = periods.get(stem)
            if site in roads.outcrops:
                # The profile is part of the authored shape. Keep placement
                # identity and material lookup shared with continuous ledges.
                r = rock[site]
                neighbors = [masses[i] for i in nearby.query_ball_point((r.x, r.z), 8.)
                             if masses[i] != r]
                build = partial(spall, profile=r.profile, period_metres=period or 1.,
                                neighbors=neighbors)
            else:
                build = partial(blade, weathering=True, period_metres=period)
            selected[site] = (family, build, stem)
            continue
        matches = [(group, path, key) for group in set(palette.get(family, ()))
                   for path, key in groups.get(group, ()) if path.stem == stem]
        if len(matches) != 1:
            raise ValueError(f"Expected one {family} prototype named {stem}, found {len(matches)}")
        selected[site] = matches[0]
    return selected


def prototype_at(family, x, z, palette, groups, *, surf=False, variant=None, colony=None):
    """Keep the variant and node label stable when earlier sites disappear."""
    digest = hashlib.blake2b(family.encode() + struct.pack("<dd", x, z), digest_size=8).digest()
    if variant is not None:
        return f"{family}_{digest.hex()}", *variant
    a, b = struct.unpack("<II", digest)
    choices = palette[family]
    group = choices[a % len(choices)]
    # Optional breaker rocks occupy a subset of the actual ocean margin.
    # Keep the base groups intact so enabling this set never changes the
    # variant for a different ecotope or an inland part of the bluff.
    if family == "coast" and surf and groups.get("surf") and (b & 3) == 0:
        group = "surf"
        b >>= 2
    if not groups.get(group):
        raise ValueError(f"Missing prototype family {group}")
    index = 2*colony + (b & 1) if group == "moor" and colony is not None else b % len(groups[group])
    path, key = groups[group][index]
    return f"{family}_{digest.hex()}", group, path, key


def alpine_groups(sites, height, route, snow_line, bumps, sea):
    """Seat ledges across the grade and scatter broken chips on their flanks."""
    roots = []
    for site in sites:
        family, x, y, z, yaw, size, stretch = site
        if family == "nunatak" and snow_line > 0 and y > snow_line+45:
            roots.append((x, z, size, yaw))
        else:
            yield site
    if not roots:
        return
    p = np.asarray(roots)
    centers = p[:, :2]
    h = near_ground(height, centers, bumps, sea)
    dx, dz = surface_grade(height, centers, bumps, sea).T
    for (x, z, size, yaw), y, gx, gz in zip(p, h, dx, dz):
        tangent = math.atan2(gx, gz)
        if math.hypot(gx, gz) > .27:
            yaw = tangent + .22*yaw
        yield "rime", x, y, z, yaw, size, 1.
        if size < 2.45 or y < snow_line+280:
            continue
        # Local seed keeps the rockfall independent of earlier mask rejects.
        seed = struct.unpack("<4I", struct.pack("<dd", x, z))
        rng = np.random.default_rng(seed)
        if rng.random() > (.87 if y > snow_line+1700 else .30):
            continue
        n = rng.integers(3, 8)
        offsets = rng.normal(0., .18*size, (n, 2))
        offsets[:, 0] += rng.choice([-1., 1.]) * rng.uniform(.41, .89, n) * size
        offsets[:, 1] -= rng.uniform(.01, .59, n) * size
        c, s = math.cos(tangent), math.sin(tangent)
        q = [x, z]+offsets @ np.array([[c, -s], [s, c]])
        scales = np.minimum(size*.26, 2.4) * np.exp(rng.uniform(-1.6, .35, n))
        vals = near_ground(height, q, bumps, sea)
        valid = (route_clearance(*q.T, route) > 42+scales) & (vals > snow_line+45)
        angles = tangent + rng.normal(0, .66, n)
        stretch = rng.uniform(.72, 1.37, n)
        for i in np.flatnonzero(valid):
            yield "spall", q[i, 0], vals[i], q[i, 1], angles[i], scales[i], stretch[i]


def frost_scree(sites, height, route, snow_line, bumps, sea):
    """Fractured ledges and short runs of grit around exposed outcrops.

    Preserve the existing rock field when a new set of scans is mounted.
    Tilt each fragment at its own contact, including the outermost chips
    which can land on a different pitch or beyond the snow line.
    """
    rubble = []
    for site in sites:
        yield site
        kind, x, y, z, yaw, size, stretch = site
        if kind != "rime" or snow_line <= 0 or y < snow_line+420 or size < 4.:
            continue
        rng = np.random.default_rng([753, *struct.unpack("<4I", struct.pack("<dd", x, z))])
        exposed = min(1., (y-snow_line-420)/1350.)
        if rng.random() > .13+.77*exposed:
            continue
        # The long axis of the broken beds follows the strike of the
        # parent. Fine chips sit in one or two pockets beyond its ends.
        c, s = math.cos(yaw), math.sin(yaw)
        along = np.array([c, -s])
        across = np.array([s, c])
        side = rng.choice([-1., 1.])
        for flank in (side, -side):
            if flank != side and rng.random() < (.61 if size < 12. else .10):
                continue
            centre = (np.array([x, z]) + size * (flank * rng.uniform(.31, .54)*along
                      + rng.uniform(-.27, .27)*across))
            scale = min(3.1, size * rng.uniform(.18, .42))
            for j in range(rng.integers(4, 9)):
                if j == 0:
                    family = "frostledge"
                    pos, length = centre, scale
                else:
                    family = "frostchip"
                    pos = centre + scale*(flank*along*rng.uniform(.25,1.35) + across*rng.normal(0.,.26))
                    length = rng.uniform(.11, .43) * scale
                rubble.append((family, pos, yaw+rng.normal(0., .14 if not j else .53),
                               length, rng.uniform(.81, 1.19)))
    if not rubble:
        return
    points = np.array([r[1] for r in rubble])
    bed = near_ground(height, points, bumps, sea)
    grade = np.linalg.norm(surface_grade(height, points, bumps, sea), axis=1)
    margin = route_clearance(*points.T, route)
    for i, (family, (x, z), yaw, size, stretch) in enumerate(rubble):
        if (margin[i] > 42.+size and bed[i] > snow_line+45. and
                grade[i] < (.72 if family == "frostledge" else 1.12)):
            yield family, x, bed[i], z, yaw, size, stretch


def snow_shoulders(height, density, route, snow_line, bumps, sea, levels=None, *, seed=9236):
    """Short runs of exposed bedrock on the snowy shoulders of the descent.

    Place the spurs on separate sides and leave gaps across the fall line.
    All checks use the final fragment location, including the runout and
    the smaller stones below the lower end of each rib.
    """
    if snow_line <= sea or route["length"] <= 0:
        return
    from island_skirts import terrain_y

    points = []
    for side in (-1, 1):
        rng = np.random.default_rng([seed, int(side > 0)])
        distance = np.cumsum(rng.uniform(26., 92., math.ceil(route["length"]/26.)))
        distance = distance[distance < route["length"]]
        axis = np.interp(distance/route["spacing"], np.arange(len(route["lateral"])), route["lateral"])
        for x, s in zip(axis, distance):
            origin = [x + side*rng.uniform(54., 105.), route["origin"][2] - s]
            turn = rng.uniform(-.76, .76)
            along = np.array([math.cos(turn), -math.sin(turn)])
            scale = rng.uniform(4.5, 11.)
            for j in range(rng.integers(3, 7)):
                length = scale * (.73**j)
                pos = origin + along * (j * .47 * scale) - [0., rng.uniform(0., .3)*scale]
                points.append(("rime", pos, length, turn, rng.uniform(.87, 1.28)))
                for _ in range(rng.integers(2, 5)):
                    drop = rng.uniform(.16, .86)*scale
                    chip = pos + along * rng.uniform(-.41, .41)*scale - [0., drop]
                    points.append(("spall", chip, rng.uniform(.88, 2.45),
                                   turn+rng.normal(0., .65), rng.uniform(.75, 1.25)))
    if not points:
        return
    xz = np.array([item[1] for item in points])
    bed = near_ground(height, xz, bumps, sea)
    grade = surface_grade(height, xz, bumps, sea)
    margin = route_clearance(*xz.T, route)
    valid = (bed > snow_line+55.) & (bed < snow_line+1380.) & (np.abs(xz).max(axis=1) < 19980.)
    valid &= (np.linalg.norm(grade, axis=1) < 1.15) & (terrain_y(density, xz) < 80.)
    if levels is not None:
        valid &= bed > terrain_y(levels, xz)*(5120./65535.) - 512. + 12.
    for i in np.flatnonzero(valid):
        family, (x, z), size, turn, stretch = points[i]
        if margin[i] <= 42. + size:
            continue
        gx, gz = grade[i]
        yaw = math.atan2(gx, gz) + turn * (.38 if family == "rime" else 1.)
        yield family, x, bed[i], z, yaw, size, stretch


def cliff_supports(rim, outline, size):
    """Find projecting shoulders outside the cut, in the horizontal plane."""
    angles = np.arange(24)*(2.*np.pi/24)
    normal = np.column_stack((np.cos(angles), np.sin(angles)))
    # Support distances relative to the actual section, independent of
    # world coordinates. A rooted wall needs no additional large stones.
    center = rim.mean(axis=0)
    reach = (outline-center) @ normal.T
    excess = reach.max(axis=0) - ((rim-center) @ normal.T).max(axis=0)
    chosen = []
    for i in np.argsort(-excess):
        if excess[i] < .042*size or len(chosen) == 2:
            break
        edge = outline[reach[:, i].argmax()]
        if any(np.linalg.norm(edge - p) < .32*size for p in chosen):
            continue
        chosen.append(edge)
        # Close only part of the gap so that the lip still casts a shadow.
        width = min(.32*size, .14*size+1.6*excess[i])
        yield edge - .19*width*normal[i], normal[i], width


def rockfall(exposures, height, levels, route, bumps, sea, snow_line, supports=()):
    """Cluster fractured blocks and smaller slide debris at cliff contacts."""
    from scipy.ndimage import map_coordinates
    candidates = []
    for seed, rim, scale in exposures:
        rng = np.random.default_rng(seed)
        # A few broken joints per cliff. Sample between rim points and
        # keep bedded slabs aligned with the local strike of the cliff.
        center = rim.mean(axis=0)
        count = 2 if scale < 96. else 4
        # Cover the shoulders too. Purely independent choices sometimes
        # put every block behind the same face, leaving both ends exposed.
        phase = rng.uniform(0., len(rim))
        pick = (phase + np.arange(count)*(len(rim)/count) + rng.uniform(-.91, .91, count))
        for i in pick.astype(int) % len(rim):
            step = rim[(i+1) % len(rim)] - rim[i]
            along = step/max(np.linalg.norm(step), 1.e-6)
            root = rim[i] + step*rng.uniform(.1, .9)
            outward = along[::-1]*[1., -1.]
            if (root-center) @ outward < 0:
                outward *= -1.
            base = rng.uniform(.097, .185)*scale
            for f in (1., .49, .24, .12, .06):
                length = base*f
                offset = base * (rng.uniform(.13, .86)-.65*f)
                spread = base * rng.normal(0., .62-.55*f)
                x, z = root + outward*offset + along*spread
                yaw = math.atan2(-along[1], along[0]) + rng.normal(0., 1.-.73*f)
                candidates.append((x, z, yaw, length, rng.uniform(.7, 1.24)))
    loose = len(candidates)
    for root, direction, width in supports:
        seed = struct.unpack("<4I", struct.pack("<dd", *root))
        rng = np.random.default_rng(seed)
        tangent = direction[::-1]*[1., -1.]
        for scale, along, out in ((1., 0., 0.), (.61, .38, .24), (.37, -.35, .29)):
            x, z = root + width*(tangent*along+direction*out)
            yaw = math.atan2(*direction) + rng.uniform(-.45, .45)
            candidates.append((x, z, yaw, width*scale, rng.uniform(.87, 1.32)))
    if not candidates:
        return
    rows = np.asarray(candidates)
    points, scale = rows[:, :2], rows[:, 3]
    h = near_ground(height, points, bumps, sea)
    margin = h-sea
    if levels is not None:
        uv = ((points[:, ::-1]+20000) * (len(levels)/40000) - .5).T
        water = map_coordinates(levels, uv, order=1, output=float)*(5120./65535.) - 512.
        margin = np.minimum(margin, h-water)
    grade = np.linalg.norm(surface_grade(height, points, bumps, sea), axis=1)
    valid = (grade < 1.22) & (margin > scale*.4 + .35) & (h < snow_line-590.)
    valid &= route_clearance(*points.T, route) > 42.+scale
    for i in np.flatnonzero(valid):
        x, z, yaw, length, stretch = rows[i]
        family = "rockfall" if i < loose else "buttress"
        yield (family, x, h[i], z, yaw, length, stretch), h[i]


def surface_grade(height, xz, bumps, sea):
    return np.column_stack([(near_ground(height, xz+d, bumps, sea) -
                             near_ground(height, xz-d, bumps, sea))*.25 for d in np.eye(2)*2.])


def talus_grade(grade, height_ratio):
    # bed_rotation applies its own partial tilt (0.77) and angle limit.
    slab = min(1., max(0., (.52 - height_ratio) / .32))
    return np.asarray(grade) * (.66 + .52 * slab)


def bed_rotation(yaw, grade):
    """Compose glTF yaw with a partial tilt toward the terrain normal."""
    gx, gz = grade
    mag = math.hypot(gx, gz)
    half = .5*math.atan(.77 * min(mag, 1.45))
    k = math.sin(half) / max(mag, 1.e-9)
    c, s = math.cos(.5*yaw), math.sin(.5*yaw)
    return [-k*(gz*c+gx*s), math.cos(half)*s, k*(gx*c-gz*s), math.cos(half)*c]


def settle_prop(vertices, position, scale, rotation, bed_sample, *, margin=.16):
    """Keep the bottom embedded and the top exposed as the near mesh refines."""
    from scipy.spatial.transform import Rotation

    # The low point of a scanned root can be well away from its pivot.
    # Evaluate the final orientation against the actual sloping triangles.
    points = Rotation.from_quat(rotation).apply(vertices * scale) + position
    clearances = points[:, 1] - bed_sample(points[:, ::2])
    bottom, top = float(clearances.min()), float(clearances.max())
    # The terrain displacement clamps at 14 cm. Keep a little headroom
    # for interpolation. Centre thinner props across the ground plane.
    margin = min(margin, .5*(top-bottom))
    return position[1] + min(-bottom-margin, max(0., margin-top))


def seat_grass(shape, position, scale, rotation, bed_sample):
    """Lower only the tufts that lack enough root contact on the near bed."""
    vertices, indices = shape
    roots = vertices[np.unique(indices)] if len(indices) else vertices
    return min(position[1], settle_prop(roots, position, scale, rotation, bed_sample, margin=.02))


def fallen_log(vertices):
    """Put the long axis along X and keep the lowest bark at the origin."""
    out = vertices.copy()
    extent = np.ptp(vertices[:, :3], axis=0)
    if np.argmax(extent) == 1:
        for i in (0, 3):
            out[:, i], out[:, i+1] = vertices[:, i+1], -vertices[:, i]
    elif np.argmax(extent) == 2:
        for i in (0, 3):
            out[:, i], out[:, i+2] = vertices[:, i+2], -vertices[:, i]
    out[:, 0] -= .5*(out[:, 0].max()+out[:, 0].min())
    out[:, 1] -= out[:, 1].min()
    return out


def rest_branch(vertices, indices):
    """Lay the thin side of a crooked branch down, preserving its grain."""
    # A bent branch can have the correct longest axis and still sit like
    # an arch. Roll it around the long axis to minimize vertical thickness.
    points = vertices[:, :3].astype(float)
    points -= points.mean(axis=0)
    _, axes = np.linalg.eigh(points.T @ points)
    x = axes[:, 2]
    theta = np.arange(64) * (np.pi / 64)
    candidates = axes[:, :2] @ np.stack((np.cos(theta), np.sin(theta)))
    up = candidates[:, np.argmin(np.ptp(points @ candidates, axis=0))]
    if np.median(points @ up) > (np.max(points @ up)+np.min(points @ up))*.5:
        up = -up
    basis = np.stack((x, up, np.cross(x, up)), axis=1)
    p = points @ basis
    p -= (p.min(axis=0)+p.max(axis=0))*.5
    p[:, 1] -= p[:, 1].min()
    p /= np.ptp(p[:, 0])
    # Project sides and top separately, always along the fibres (texture V).
    # Split the projection seams before meshoptimizer generates the LODs.
    faces = p[indices].reshape(-1, 3, 3)
    n = np.cross(faces[:, 1]-faces[:, 0], faces[:, 2]-faces[:, 0])
    planes = np.array([[2, 1], [2, 0], [1, 0]])[np.argmax(abs(n), axis=1)]
    uv = np.take_along_axis(faces, planes[:, None, :], axis=2).reshape(-1, 2)*1.8
    v = np.column_stack((p[indices], vertices[indices, 3:6] @ basis, uv)).astype("f")
    unique, remap = np.unique(v, axis=0, return_inverse=True)
    return unique, remap.ravel().astype("u4")


def mossy_base(vertices, depth, *, lichen=False):
    """Local cavity tint and moss on the low, upward-facing side of timber or stone."""
    x, y, z = vertices[:, :3].T
    h = y/max(float(y.max()), 1.e-6)
    soil = np.clip(1.-(h-depth)*4., 0., 1.)
    shade = 1.-.56*soil*soil
    damp = np.clip(.55 + .31*np.sin(x*31.+z*25.) + .27*np.cos(z*52.-x*13.+y*49.), 0., 1.)
    moss = soil * damp * np.clip(.27 + vertices[:, 4], 0., 1.)
    tint = np.ones((len(vertices), 4), dtype="f")
    tint[:, :3] = shade[:, None] * (1.-moss[:, None]*[.46, .06, .71])
    if lichen:
        # Pale green colonies collect on the exposed upper faces.
        grain = np.sin(33*x+25*y)+np.sin(43*z-21*y)+.55*np.cos(81*x+64*z)
        crust = np.clip((grain - .84)*1.46, 0., 1.)*np.clip(vertices[:, 4]+.28, 0., 1.)
        tint[:, :3] *= (1.-crust[:, None]*[.41, .15, .55])
    return tint


def splash_zone(nodes, ribbons, sea):
    """Classify the water-exposed toe of each shelf after seating it.

    A single material variant per source lets all wet copies share a
    mesh and textures. Test the actual TRV1 surface on the downslope side
    to avoid carrying spray up the entire bank.
    """
    from island_waters import water_at
    from scipy.spatial.transform import Rotation

    if not nodes:
        return np.empty(0, bool)
    origins = np.array([n["translation"] for n in nodes])
    scales = np.array([n["scale"] for n in nodes])
    rotation = Rotation.from_quat([n["rotation"] for n in nodes]).as_matrix()
    # The origin sits part way up the base. Also probe the shoulder and
    # both flanks, allowing for tilt and rising water on the upstream side.
    offsets = np.array([[0., 0., 0.], [.29, .075, 0.], [-.29, .075, 0.],
                        [0., .075, .29], [0., .075, -.29]])
    points = origins[:, None, :] + np.einsum("nik,nk,mk->nmi", rotation, scales, offsets)
    water = water_at(ribbons, points[:, :, ::2].reshape(-1, 2), sea).reshape(points.shape[:2])
    return np.min(points[:, :, 1] - water, axis=1) < 1.15


def bank_contact_tint(vertices, *, soaked=False):
    """Keep the original lichen on the crown. Damp stone darkens near the foot."""
    tint = waterworn_stone(vertices)
    tint[:, :3] *= [.79, .84, .89]
    if soaked:
        x, y, z = vertices[:, :3].T
        h = y / max(float(y.max()), 1.e-6)
        # Shared broad capillary transition, broken up by mineral seams.
        # This is a material gradient, independent of the animated crests.
        h = h + .028*np.sin(21.*x + 13.*z + 11.*y)
        wet = np.clip((.79-h)/.24, 0., 1.)
        wet = wet*wet*(3.-2.*wet)
        tint[:, :3] *= 1. - wet[:, None]*[.56, .45, .35]
    return tint


def damp_bank_feet(model, feet, rules, ribbons, bed_sample, sea):
    """Use one additional colour stream per scan where the river reaches its toe."""
    from island_waters import water_at

    if not feet:
        return
    # The buried pivot can be metres below a dry slope. Check the actual
    # seated perimeter in one batch, including the upstream end of the rim.
    rims = np.asarray([rim for _, rim, _ in feet])
    xz = rims.reshape(-1, 2)
    water = water_at(ribbons, xz, sea)
    near = (water > sea+22.) & (bed_sample(xz) <= water+.42)
    # Only use a shared soaked foot when most of the perimeter gets wet.
    # A single dipping corner should not darken the uphill shoulder.
    soaked = near.reshape(rims.shape[:2]).mean(axis=1) > .5
    variants = {}
    for (node, _, vertices), wet in zip(feet, soaked):
        key = node["mesh"]
        if wet:
            if key not in variants:
                source = model.doc["meshes"][key]
                prim, = source["primitives"]
                color = model.accessor(bank_contact_tint(vertices, soaked=True))
                variant = dict(prim, attributes=dict(prim["attributes"], COLOR_0=color))
                variants[key] = len(model.doc["meshes"])
                model.doc["meshes"].append(dict(source, name=source["name"]+"_toe", primitives=[variant]))
            node["mesh"] = variants[key]
        rules["bank"].add(node["mesh"])


def spray_materials(doc, placed, rules, ribbons, sea):
    """Use the same atlases and vertex accessors on both sides of the spray line."""
    nodes = [node for family, node in placed]
    meshes, materials = doc["meshes"], doc["materials"]
    wet_mesh, wet_surface = {}, {}
    # Rebuild each affected family from its final instances. A stone
    # found only in spray has no dry mesh in the cooked scene. The
    # same scan may still have dry placements under another rule.
    for family, node in placed:
        rules[family].discard(node["mesh"])
    for (family, node), wet in zip(placed, splash_zone(nodes, ribbons, sea)):
        key = node["mesh"]
        if not wet:
            rules[family].add(key)
            continue
        if key not in wet_mesh:
            base = meshes[key]
            prim, = base["primitives"]
            mat = prim["material"]
            if mat not in wet_surface:
                original = materials[mat]
                pbr = dict(original["pbrMetallicRoughness"])
                pbr.update(roughnessFactor=.44, baseColorFactor=[.57, .64, .70, 1.])
                wet_surface[mat] = len(materials)
                materials.append(dict(original, name=original["name"]+"_spray", pbrMetallicRoughness=pbr))
            wet_mesh[key] = len(meshes)
            meshes.append(dict(base, name=base["name"]+"_spray",
                               primitives=[dict(prim, material=wet_surface[mat])]))
        node["mesh"] = wet_mesh[key]
        rules[family].add(wet_mesh[key])


def wash_stones(library):
    """Small scans on exposed river gravel, ordered independently of the cook."""
    rows = []
    for path in sorted((library / "prototypes/wash/painted").glob("Aset_rock_*_S_*_LOD0-0.npz")):
        name = path.stem.split("_LOD")[0]
        if not all((library / "sources" / name / layer).is_file()
                   for layer in ("Diffuse.png", "nor_gl.png", "Rough.png")):
            raise ValueError(f"Incomplete cobble material for {name}")
        with np.load(path, allow_pickle=False) as data:
            length = float(data["extentMetres"])
        if not math.isfinite(length) or length <= 0.:
            raise ValueError(f"Bad cobble extent for {name}")
        rows.append((path, name, length))
    return rows


def cobble_variant(stones, x, z, width):
    """Keep the original site key and pick a scan near its intended size.

    A 20 cm pebble blown up to a metre shows oversized mineral grains.
    Limit enlargement and keep some smaller pieces between the boulders.
    """
    digest = hashlib.blake2b(struct.pack("<dd", x, z), digest_size=8).digest()
    variant, spread = struct.unpack("<II", digest)
    target = width * (.64 + .36 * (spread / 4294967296.))
    pool = [p for p in stones if .46*target <= p[2] <= 2.2*target] or stones
    path, key, length = pool[variant % len(pool)]
    return ("wash", path, key), min(1.86*length, target)


def ledge_prototypes(library, replacement):
    """Replace each projected scan in place, keeping seeded choices stable."""
    root = library / "prototypes/ledge"
    fallback = {p.stem.split("_LOD")[0]: (p, replacement)
                for p in sorted(root.glob("Aset_rock_granite_*.npz"))}
    for path in sorted((root / "painted").glob("Aset_rock_granite_*_LOD0-0.npz")):
        key = path.stem.split("_LOD")[0]
        if not all((library / "sources" / key / name).is_file()
                   for name in ("Diffuse.png", "nor_gl.png", "Rough.png")):
            raise ValueError(f"Incomplete river shelf material for {key}")
        fallback[key] = (path, key)
    return list(fallback.values())


def finish_ledge(v, native):
    tint = waterworn_stone(v)
    # A matched LOD0 scan already contains bedding, distortions and veins.
    # Preserve the UV islands and give rain-darkened faces a cooler cast.
    if native:
        tint[:, :3] *= [.85, .96, 1.]
    else:
        tint[:, :3] = .12 + .82*tint[:, :3]
        v[:, 6:8] *= 2.35
        vx, vy, vz = v[:, :3].T
        bedding = vy + .14*vx - .095*vz + .019*np.sin(21.*vz)
        seam = np.clip((abs(np.sin(28.*bedding))-.79)*5., 0., 1.)
        tint[:, :3] *= (1. - .31*seam[:, None])
    deepen_ledge(v)
    return tint


def seat_ledge(rim, position, scale, rotation, bed_sample):
    """Preserve the exposed crest unless a portion of the cut rim is in air."""
    from scipy.spatial.transform import Rotation

    if not len(rim):
        return position[1]
    points = Rotation.from_quat(rotation).apply(rim * scale) + position
    gap = points[:, 1]-bed_sample(points[:, ::2])
    # Allow for the worst 14 cm of relief plus a small LOD margin.
    return position[1]-max(0., float(gap.max()) + .22)


def align_bank_scan(vertices, indices, *, slab=False):
    """Orient an incomplete outcrop from its open face, preserving its UV seams.

    A vertical wall and an isolated boulder can share the same source tag.
    Use the signed surface area to find the side facing out of the scan,
    then place its cut side against the bank.
    """
    from island_rock import welded_boundary
    from scipy.spatial.transform import Rotation

    points, faces, edges, _ = welded_boundary(vertices, indices)
    if not len(edges):
        return
    a, b, c = points[faces].astype(float).transpose(1, 0, 2)
    axis = np.cross(b-a, c-a).sum(axis=0)
    if np.linalg.norm(axis) < 1.e-6:
        raise ValueError("Ambiguous opening on a riverbank scan")
    axis /= np.linalg.norm(axis)
    # Already level cuts can be seated directly without changing their profile.
    if axis[1] > .985:
        return
    turn, _ = Rotation.align_vectors([0., 1., 0.], axis)
    p = vertices[:, :3]
    p[:] = turn.apply(p)
    vertices[:, 3:6] = turn.apply(vertices[:, 3:6])
    p -= (p.max(axis=0)+p.min(axis=0))*.5
    p[:, 1] -= p[:, 1].min()
    p /= max(np.ptp(p, axis=0))
    # A thin wall now lies flat. Stretch the underside enough to plant
    # the rim across a slope while retaining the original top surface.
    height = float(p[:, 1].max())
    if slab:
        # The edge return will round this slab into the slope. A second
        # broad vertical stretch would smear veins across the exposed face.
        scale = np.clip(.22/max(.01, height), 1., 1.37)
    elif height < .55:
        depth = min(1.16*height, .19, .95*(.55-height))
        deepen_ledge(vertices, band=.86, depth=depth)
        scale = np.clip(.48/max(.01, height), 1., 3.)
    else:
        return
    if scale > 1.:
        p[:, 1] *= scale
        normals = vertices[:, 3:6]
        normals[:, 1] /= scale
        normals /= np.maximum(1.e-8, np.linalg.norm(normals, axis=1, keepdims=True))


def turn_outcrop_edges(vertices, indices):
    """Round a high cut back into the slope without resampling the scan."""
    from island_rock import welded_boundary

    points, _, edges, _ = welded_boundary(vertices, indices)
    if not len(edges):
        return
    crest = float(points[:, 1].max())
    high = float(points[np.unique(edges), 1].max())
    if crest <= 0.:
        return
    if high < .52*crest:
        if crest < .48:
            deepen_ledge(vertices, band=.62, depth=.17)
        return
    # Roll the outer part of an exposed wall back into the ground. A
    # vertical shear keeps UV seams joined and has unit determinant.
    # Its inverse transpose carries the scan's original smooth normals.
    half = np.maximum(.001, .5*np.ptp(points[:, ::2], axis=0))
    p = vertices[:, :3:2]/half
    t = np.clip((np.sum(p*p, axis=1)-.08)/.82, 0., 1.)
    depth = high + .035
    vertices[:, 1] -= depth*t*t*(3.-2.*t)
    gradient = 12.*depth*(t*(1.-t))[:, None]*p/(.82*half)
    normals = vertices[:, 3:6]
    normals[:, ::2] += gradient*normals[:, 1:2]
    normals /= np.maximum(1.e-8, np.linalg.norm(normals, axis=1, keepdims=True))


def deepen_ledge(vertices, *, band=.53, depth=.48):
    """Continue the lower scan into bedrock without flattening the crown."""
    y = vertices[:, 1]
    h = max(1.e-6, float(np.max(y)))
    # An open scan rim is buried below the pivot even on the lee side
    # of a convex rib. A monotone vertical map keeps UV seams welded.
    t = np.clip(1.-y/(h*band), 0., 1.)
    jacobian = 1. + (depth/(h*band))*6.*t*(1.-t)
    y -= depth*t*t*(3.-2.*t)
    normals = vertices[:, 3:6]
    normals[:, 1] /= jacobian
    normals /= np.maximum(1.e-8, np.linalg.norm(normals, axis=1, keepdims=True))


def shape_strand(vertices, indices, *, rib=False):
    """Plant plates and exposed walls without stretching their tops into needles."""
    # A thin vertical wall can have a metre of relief in its original
    # orientation but only centimetres after laying it along the beach.
    # Preserve that profile. The return belongs below the exposed face.
    axes = np.sort(np.ptp(vertices[:, :3], axis=0))
    slab = axes[1] < .47*axes[2] or axes[0] < .30*axes[1]
    align_bank_scan(vertices, indices, slab=rib or slab)
    turn_outcrop_edges(vertices, indices)
    if not rib:
        if np.max(vertices[:, 1]) < .2:
            deepen_ledge(vertices, band=.62, depth=.27)
        else:
            deepen_ledge(vertices, band=.83, depth=.21)


def waterworn_stone(vertices):
    """Wet, shaded foot grading into a drier, lightly weathered crown."""
    x, y, z = vertices[:, :3].T
    h = np.maximum(0., y)/max(float(y.max()), 1.e-6)
    veins = np.sin(21.*x + 13.*z + 11.*y) + .58*np.sin(29.*z-31.*y)
    crown = np.clip((h-.56)*2.9 + .09*veins, 0., 1.)
    shade = (.32 + .44*crown) * (1. + .075*veins)
    tint = np.ones((len(vertices), 4), dtype="f")
    tint[:, :3] = shade[:, None] * [.73, .86, .98]
    return tint


def cliff_surface(vertices, indices, atlas, *, taper=False):
    """Keep the original cliff's large markings under a finer mineral tile."""
    from island_rime import backing, fit_rock_tile
    v, ids = backing(vertices, indices, rooted=True, taper=taper)
    if atlas is None:
        return v, ids, None
    # Sample the original UVs before conversion. These scans are dense
    # enough to resolve metre-scale changes without a second texture set.
    h, w = atlas.shape[:2]
    px = v[:, 6:8] * np.array([w, h], "f") - .5
    tint = np.ones((len(v), 4), dtype="f")
    # remap uses signed 16-bit pixel coordinates, including the output.
    rgb = np.vstack([cv2.remap(atlas, part.reshape(-1, 1, 2).astype("f"), None,
                               cv2.INTER_LINEAR, borderMode=cv2.BORDER_REPLICATE)[:, 0, ::-1]
                     for part in np.array_split(px, 1+len(px)//32000)])
    tint[:, :3] = np.clip((rgb.astype("f")/148.)**1.65, .14, 1.)
    # Slight non-periodic distortion in the two atlas directions. This
    # keeps the coarser rock features in place across distant LODs.
    v = v.copy()
    u, t = v[:, 6:8].copy().T
    v[:, 6] = 22.*u + .21*np.sin(29.*t+6.*u)
    v[:, 7] = 22.*t + .17*np.sin(32.*u-4.*t)
    # The closed back no longer has the scan's surface metric. Refit its
    # repeating tile while retaining the original front, tint and UV seams.
    if len(v) == 2*len(vertices):
        n = len(vertices)
        faces = ids.reshape(-1, 3)
        count = indices.size//3
        back = faces[count:2*count]
        v[n:, 6:8], split = fit_rock_tile(v[n:, :3], back-n, v[n:, 6:8])
        # Return faces connect identical source UVs. Give them and any
        # isolated foldovers the same small, undistorted local chart.
        separate = np.r_[count+np.flatnonzero(split), np.arange(2*count, len(faces))]
        if len(separate):
            edge = faces[separate]
            sides = v[edge]
            a, b, c = sides[:, :, :3].transpose(1, 0, 2)
            along = b-a
            length = np.maximum(1.e-9, np.linalg.norm(along, axis=1))
            offset = ((c-a)*along).sum(axis=1)/length
            rise = np.linalg.norm(np.cross(along, c-a), axis=1)/length
            sides[:, 1, 6:8] = sides[:, 0, 6:8]
            sides[:, 1, 6] += 18.*length
            sides[:, 2, 6:8] = sides[:, 0, 6:8] + 18.*np.column_stack((offset, rise))
            faces[separate] = np.arange(len(v), len(v)+edge.size).reshape(-1, 3)
            ids = faces.ravel()
            v = np.vstack((v, sides.reshape(-1, v.shape[1])))
            tint = np.vstack((tint, tint[edge.ravel()]))
    return v, ids, tint


def strand_timber(model, original):
    """Sun-bleached timber on the strand, retaining the scan's surface relief."""
    mat = model.doc["materials"][original]
    pbr = mat["pbrMetallicRoughness"]
    tex = model.doc["textures"][pbr["baseColorTexture"]["index"]]
    image = model.doc["images"][tex["source"]]["uri"]
    target = model.path.parent
    color = cv2.imread(str(target / image))
    if color is None:
        raise ValueError(f"Missing driftwood albedo at {target / image}")
    # Reuse the full-resolution bark normals and roughness. The wash
    # affects the pigment alone. Share one colour map per beached scan.
    if max(color.shape[:2]) > 1024:
        scale = 1024./max(color.shape[:2])
        color = cv2.resize(color, None, fx=scale, fy=scale, interpolation=cv2.INTER_AREA)
    b, g, r = cv2.split(color.astype("f")/255.)
    # Neutralize green and yellow vegetation in the inland atlas. Keep
    # a warmer stain in cracks, with a dry silver highlight on the grain.
    value = np.clip(.24*r + .64*g + .12*b, 0., 1.)
    stain = np.clip((r-g)*3., 0., 1.) * (1.-value)
    grey = .83*value + .54*np.sqrt(value)
    # Roll off pale fibres so the highlights keep their texture.
    grey = np.minimum(.71, grey) + .21*np.tanh(np.maximum(0., grey-.71)/.21)
    washed = np.dstack((grey*(.90-.12*stain), grey*(.98-.055*stain), grey*(1.+.055*stain)))
    key = mat["name"] + "_strand"
    png(target / (key+".png"), np.rint(washed*255.).clip(0, 255).astype("u1"))
    index = model.material(key, key+".png", False)
    out = model.doc["materials"][index]
    out["normalTexture"] = mat["normalTexture"].copy()
    out["pbrMetallicRoughness"].update(
        roughnessFactor=pbr["roughnessFactor"],
        metallicRoughnessTexture=pbr["metallicRoughnessTexture"].copy())
    return index


def material(model, source, key):
    """Keep cutouts and tangent-space normals. Pack roughness in glTF G."""
    base, target = source / key, model.path.parent
    plant = key in SCAN_PLANTS or key.startswith(("fern_", "grass_", "shrub_"))
    if period_metres(base / key) is not None:
        if plant or key in ("strata", "scarp", "marine_basalt", "MoorGrass"):
            raise ValueError(f"Rock sheet uses a reserved library key {key}")
        *images, _ = sheet_paths(base / key)
        for image in images:
            shutil.copyfile(image, target / image.name)
        color, normal, arm = (image.name for image in images)
    elif key in ("strata", "scarp"):
        from island_materials import strata_material
        color, normal, arm = strata_material(base, target, name=key, jointed=key == "scarp")
    elif key == "marine_basalt":
        from island_materials import coastal_basalt
        color, normal, arm = coastal_basalt(source, target)
    elif (base / "textures").is_dir():
        def texture(kind):
            name = f"{key}_{kind}_1k.jpg"
            shutil.copyfile(base / "textures" / name, target / name)
            return name
        color, normal, arm = (texture(k) for k in ("diff", "nor_gl", "arm"))
        if plant:
            rgb = cv2.imread(str(base / "Diffuse.png"))
            alpha = cv2.imread(str(base / "Alpha.png"), cv2.IMREAD_GRAYSCALE)
            color = key + ".png"
            png(target / color, np.dstack((rgb, alpha)))
    else:
        ext = ".jpg" if (base / "Diffuse.jpg").exists() else ".png"
        color, normal, arm = key+ext, key+"_normal"+ext, key+"_arm.png"
        if plant:
            rgb = cv2.imread(str(base / ("Diffuse"+ext)))
            alpha = cv2.imread(str(base / "Alpha.png"), cv2.IMREAD_GRAYSCALE)
            png(target / color, np.dstack((rgb, alpha)))
        else:
            shutil.copyfile(base / ("Diffuse"+ext), target / color)
        shutil.copyfile(base / ("nor_gl"+ext), target / normal)
        rough = cv2.imread(str(base / ("Rough"+ext)), cv2.IMREAD_GRAYSCALE)
        png(target / arm, np.dstack((np.zeros_like(rough), rough, np.full_like(rough, 255))))
    index = model.material(key, color, plant)
    mat = model.doc["materials"][index]
    if key in ("MoorGrass", "FloweringHeath"):
        # Both sides of a spray share the crown normal. Flipping the
        # interior of the folded cards turns that normal into the soil.
        mat["extensions"]["SMVK_materials_translucency"]["keepBackfaceNormals"] = True
    mat["normalTexture"] = {"index": model.texture(normal)}
    mat["pbrMetallicRoughness"].update(roughnessFactor=1.,
                                      metallicRoughnessTexture={"index": model.texture(arm)})
    return index


FOLIAGE = frozenset(("dunetuft", "brushwood", "bankheath", "roadtuft", "roadheath", "shrub", "fern", "grass",
                      "woodfern", "oxalis", "bankgrass", "rush", "banktuft", "plantain", "laketuft", "rivergrass"))


def dry_roots(sites, height, ribbons, bumps, sea):
    """Check plant contacts after jitter against the actual bank, including bends."""
    from island_waters import water_at

    roots = [(x, z) for kind, x, _, z, *_ in sites if kind in FOLIAGE]
    if not roots:
        return sites
    bed = near_ground(height, roots, bumps, sea)
    # Leave space for small changes in the terrain mesh. Bank rushes
    # occupy the first damp shelf. Woody debris and cobbles may be wet.
    above = iter(bed - water_at(ribbons, roots, sea))
    return [s for s in sites if s[0] not in FOLIAGE or next(above) >= .12]


def populate(out, library, tools, lines, masks, waterways=True, *, route, roads=None,
             grass_coverage_min=4, landmarks=None):
    from itertools import chain
    from island_dunes import (WINDWARD_HEADLANDS, beach_scans, beach_variants,
                              cliff_debris, cliff_scree, dune_beds, pasture_sites, strand_sites,
                              windward_wrack)
    terrain = out / "terrain"
    folder = out / "content/models/Island"
    folder.mkdir(parents=True, exist_ok=True)
    height = load_height(terrain)
    density, sand = masks
    effects = read(terrain / "world.effects")
    snow_line = effects["assetPalettes"]["powder"]["altitudeLine"]
    levels = build_surfaces(terrain, library / "sources", height, roads=roads,
                            grass_coverage_min=grass_coverage_min)
    from island_skirts import RockSkirts, placed_section
    from island_shingle import Shingle
    skirts = RockSkirts()
    contact_families = ('tor', 'bank', 'talus', 'coast', 'ridge', 'buttress', 'roadwall')
    chips = sorted((library / "prototypes" / "fracture").glob("Aset_rock_granite_*.npz"))
    shingle = Shingle(chips[0] if chips else None)
    lake = library / "prototypes/lake"
    gravel = sorted(lake.glob("Sctr_rock_granite_*_LOD0-*.npz"))
    lakebars = Shingle(gravel=gravel)
    riverbars = Shingle()
    riverbars.fans = lakebars.fans
    roadbars = Shingle()
    roadbars.fans = lakebars.fans
    slopebars = Shingle()
    slopebars.fans = lakebars.fans
    sea_rock = (library / "sources/cliff_side/Displacement.png").is_file()
    strata = library / "sources/strata"
    scarp = library / "sources/scarp"
    cliffs = {"namaqualand_cliff_02", "rock_face_01"}
    coast_meshes = {}
    driftwood = {}
    model = Model(folder / "Island.gltf", canopy=False)
    groups = defaultdict(list)
    cobbles = wash_stones(library) if levels is not None and waterways else []
    for path in sorted((library / "prototypes" / "surf").glob("Aset_rock_*.npz")):
        groups["surf"].append((path, "lichen_rock"))
    for kind, group in (("granite", "frostchip"), ("volcanic", "frostledge")):
        for path in sorted((library / "prototypes/cornice").glob(f"Alpine_Aset_rock_{kind}_*.npz")):
            groups[group].append((path, path.stem))
    for path in sorted((library / "prototypes").glob("*.npz")):
        name = path.stem.rsplit("-", 1)[0]
        if name.startswith("Alpine_Aset_rock_"):
            groups["alpine"].append((path, path.stem))
        elif name.startswith("Aset_rock_sandstone"):
            groups["sandstone"].append((path, "rock_08"))
            groups["moss"].append((path, "lichen_rock"))
        elif name.startswith("Aset_rock_granite"):
            groups["granite"].append((path, "rock_08"))
        elif name.startswith("Aset_rock_aggregate"):
            groups["aggregate"].append((path, "cliff_side"))
        elif name.startswith("Aset_rock_volcanic"):
            groups["basalt"].append((path, "cliff_side"))
        elif name.startswith(("Fern_Var", "Oxalis_Var")):
            key = "ForestFern" if name.startswith("Fern_Var") else "BlackOxalis"
            groups[key].append((path, key))
        elif name.startswith("TallGrass_Var"):
            groups["TallGrass"].append((path, "TallGrass"))
        elif name.startswith("Aset_wood"):
            groups["wood"].append((path, "bark_brown_02"))
            if name.startswith("Aset_wood_log_"):
                groups["fallen"].append((path, "bark_brown_02"))
        else:
            groups[name].append((path, name))
    palette = dict(ridge=["rock_face_01", "namaqualand_cliff_02", "basalt"],
                   talus=["sandstone", "basalt", "moss"], coast=["sandstone", "basalt"],
                   bank=["moss", "sandstone", "boulder_01", "moss", "basalt"],
                   nunatak=["basalt","moss"], shingle=["sandstone","moss"],
                   wood=["wood"], shrub=["shrub_02"], fern=["fern_02"], grass=["grass_medium_01"],
                   moraine=["moss", "basalt"], woodfern=["fern_02"])
    palette["rockfall"] = ["sandstone", "moss"]
    if groups["granite"]:
        palette["rockfall"].extend(["granite", "granite"])
        palette["coast"] += ["granite", "granite"]
        palette["shingle"].append("granite")
        palette["moraine"].extend(["granite", "granite"])
    palette["buttress"] = ["basalt", "sandstone"]
    for path in sorted((library / "prototypes/slide").glob("Aset_rock_*.npz")):
        groups["slide"].append((path, "strata" if strata.is_dir() else "lichen_rock"))
        with np.load(path, allow_pickle=False) as data:
            if np.ptp(data["vertices"][:, 1]) >= .54:
                groups["block"].append(groups["slide"][-1])
    if groups["block"]:
        palette["buttress"] = ["block"]
    if groups["slide"]:
        palette["rockfall"] = ["slide", "slide", "slide", "moss"]
    for kind, key in (("wrack", "bark_brown_02"), ("shelf", "rock_08")):
        for path in sorted((library / "prototypes" / "strand" / kind).glob("*.npz")):
            groups[kind].append((path, key))
        if groups[kind]:
            palette[kind] = [kind]
    for path in sorted((library / "prototypes/strand/pavement").glob("Aset_rock_*.npz")):
        groups["pavement"].append((path, "rock_08"))
    if groups["pavement"] and groups["shelf"]:
        palette["pavement"] = ["pavement"]
    thicket = library / "prototypes" / "thicket"
    for path in sorted(thicket.glob("Aset_rock_granite_*.npz")):
        groups["erratic"].append((path, "lichen_rock"))
    if groups["erratic"]:
        palette["erratic"] = ["erratic"]
    for kind, patterns in (("snag", ("Aset_wood_stump_*", "Aset_qkduW_*")),
                           ("windfall", ("Aset_wood_log_*",)), ("twig", ("Aset_wood_branch_*",))):
        for pattern in patterns:
            for path in sorted(thicket.glob(pattern+".npz")):
                groups[kind].append((path, "bark_brown_02"))
        if groups[kind]:
            palette[kind] = [kind]
    if groups["alpine"]:
        # Use the same grey stone in broken fragments and exposed walls.
        # The warm cliff replacement on the coastal scans reads as rust
        # against a snow bed.
        palette["rime"] = ["alpine"]
        if groups["frostledge"] and groups["frostchip"]:
            palette.update(frostledge=["frostledge"], frostchip=["frostchip"])
        # Frosted scans keep pale caps on broken stone above the snow line.
        fragment = "frostchip" if "frostchip" in palette else "granite"
        palette["spall"] = ["alpine", fragment, "alpine"] if groups[fragment] else ["alpine"]
    if groups["aggregate"]:
        palette["shingle"].append("aggregate")
    if groups["ForestFern"]:
        palette["woodfern"].extend(["ForestFern", "ForestFern"])
    if groups["BlackOxalis"]:
        palette["oxalis"] = ["BlackOxalis"]
    if levels is not None and waterways:
        palette["cobble"] = ["basalt", "sandstone", "moss"]
        if groups["granite"]:
            palette["cobble"].extend(["granite", "granite"])
        for path in sorted((library / "prototypes" / "ford").glob("Aset_rock_granite_*.npz")):
            groups["ford"].append((path, "rock_08"))
        for path in sorted((library / "prototypes" / "rapid").glob("Aset_rock_volcanic_*.npz")):
            groups["rapid"].append((path, "marine_basalt" if sea_rock else "rock_08"))
        if groups["rapid"]:
            palette["rapid"] = ["rapid"]
        groups["ledge"].extend(ledge_prototypes(library, "marine_basalt" if sea_rock else "rock_08"))
        if groups["ledge"]:
            palette["ledge"] = ["ledge"]
        if groups["ford"]:
            palette["shoal"] = ["ford"]
            if groups["twig"]:
                groups["washwood"] = groups["twig"]
                palette["washwood"] = ["washwood"]
            palette["cobble"] = ["ford", "ford", "ford", "moss"]
        if groups["fallen"]:
            palette["driftwood"] = ["fallen"]
        if groups["TallGrass"]:
            palette["bankgrass"] = ["TallGrass"]
        for kind, pattern, texture in (("lakeblock", "Aset_rock_granite_", "lichen_rock"),
                                       ("lakeshard", "Aset_rock_aggregate_", "rock_08"),
                                       ("lakewood", "Aset_wood_branch_", "bark_brown_02"),
                                       ("banktuft", "BankTuft_Var", "BankTuft"),
                                       ("plantain", "Plantain_Var", "Plantain")):
            # One source per scan. Meshoptimizer supplies its own LOD chain.
            scans = sorted(lake.glob(pattern+"*_LOD0-*.npz"))
            for path in scans:
                groups[kind].append((path, texture))
            if groups[kind]:
                palette[kind] = [kind]
        if lake.is_dir() and groups["TallGrass"]:
            palette["rush"] = ["TallGrass"]
    meshes, materials, stats = {}, {}, Counter()
    rules = defaultdict(set)
    sites = scatter(height, density, route, waterways, sand=sand, snow_line=snow_line,
                    oxalis="oxalis" in palette, timber=palette.keys() & set(TIMBER))
    bumps = .01 * effects.get("snowBumpsCm", 0) if snow_line > 0 else 0.
    if levels is not None and waterways:
        sites = chain(sites, lake_scarps(height, levels, route))
        sites = chain(sites, bank_scatter(height, levels, sand, route, snow_line, bumps,
                                          effects.get("waterLevel", 29.), tall_grass="bankgrass" in palette,
                                          shoals="shoal" in palette, flotsam="washwood" in palette))
    sea = effects.get("waterLevel", 29.)
    if "ledge" in palette:
        sites = chain(sites, ledge_scatter(height, levels, route, bumps, sea))
    if "rapid" in palette:
        sites = chain(sites, rapid_scatter(height, levels, route, bumps, sea))
    if groups["alpine"]:
        sites = alpine_groups(sites, height, route, snow_line, bumps, sea)
        if "frostledge" in palette:
            sites = frost_scree(sites, height, route, snow_line, bumps, sea)
    if "wrack" in palette or "shelf" in palette:
        sites = chain(sites, strand_sites(height, sand, density, route, bumps, sea,
                                          wood="wrack" in palette, rocks="shelf" in palette,
                                          pavement="pavement" in palette,
                                          headlands=WINDWARD_HEADLANDS if scarp.is_dir() else ()))
        if scarp.is_dir():
            sites = chain(sites, dune_beds(height, sand, density, route, bumps, sea))
    if "erratic" in palette:
        sites = chain(sites, meadow_stone(height, levels, sand, density, route, snow_line, bumps, sea))
    if roads is not None or (levels is not None and waterways):
        from island_wayside import grass_patch, moor_tint, flowering_heath
        groups["heather"] = flowering_heath(library)
        if groups["heather"] and levels is not None and waterways:
            palette["bankheath"] = ["heather"]
        groups["moor"] = grass_patch(library)
        if groups["moor"] and levels is not None and waterways:
            palette["laketuft"] = ["moor"]
            palette["rivergrass"] = ["moor"]
    lake_features = palette.keys() & {"lakeblock", "lakeshard", "lakewood", "rush", "banktuft", "plantain", "laketuft"}
    if lakebars.fans and levels is not None and waterways:
        lake_features.add("lakebar")
    if lake_features:
        sites = chain(sites, lake_margin(height, levels, sand, route, bumps, sea, features=lake_features))
    if roads is not None:
        from island_wayside import (verge_sites, dress_cut,
                                    grove_sites, brushwood, thicket_sites, bank_sites, camp_sites)
        sites = roads.clear_props(sites)
        wayside = library / "prototypes/wayside"
        for path in sorted(wayside.rglob("Aset_*.npz")):
            key = path.stem.split("_LOD")[0] if path.parent.name == "painted" else "lichen_rock"
            if path.name.startswith("Aset_wood_log_"):
                groups["roadlog"].append((path, key if key != "lichen_rock" else "bark_brown_02"))
            elif path.name.startswith("Aset_rock_"):
                with np.load(path, allow_pickle=False) as data:
                    extent = np.ptp(data["vertices"][:, 1])
                # Spires have a narrow root and a strong overhang on
                # steep cuts. Reserve them for the small foreground rocks.
                if extent > .9:
                    groups["roadspire"].append((path, key))
                else:
                    groups["roadwall" if extent >= .5 else "roadslab"].append((path, key))
        if groups["roadwall"]:
            palette.update(roadwall=["roadwall"], roadrock=["roadwall", "roadwall", "moss"])
            if groups["roadslab"]:
                palette["roadrock"].append("roadslab")
        else:
            palette["roadrock"] = ["moss"]
        if groups["roadspire"]:
            palette["roadrock"].append("roadspire")
        if groups["roadlog"]:
            palette["roadlog"] = ["roadlog"]
        groups["thicket"] = brushwood(library)
        if groups["thicket"]:
            palette["brushwood"] = ["thicket"]
        palette["roadheath"] = ["heather"] if groups["heather"] else ["shrub_02"]
        if groups["moor"]:
            palette["roadtuft"] = ["moor"]
        else:
            palette["roadtuft"] = ["TallGrass"] if groups["TallGrass"] else ["grass_medium_01"]
        args = roads, height, density, sand, bumps, sea, levels, snow_line
        enabled = dict(timber="roadlog" in palette, blocks="roadwall" in palette)
        sites = chain(sites, verge_sites(*args, **enabled),
                      dress_cut(*args, **enabled, median=bool(groups["moor"]), bushes="brushwood" in palette),
                      grove_sites(*args, route, palette),
                      thicket_sites(*args, route, palette) if groups["thicket"] else (),
                      bank_sites(*args, route, palette),
                      camp_sites(*args, route, palette))
        if groups["moor"] and "erratic" in palette:
            palette["turfchip"] = ["erratic"]
            sites = chain(sites, pasture_sites(height, sand, density, route, bumps, sea, levels, roads))
    if levels is not None and waterways:
        groups["spill"] = sorted((p, k) for group in ("roadwall", "roadslab")
                                  for p, k in groups[group] if k.startswith("Aset_rock_"))
        if groups["spill"]:
            palette["spill"] = ["spill"]
        bank = library / "prototypes/bank/painted"
        groups["bankscan"] = [(p, p.stem.partition("_LOD")[0])
                              for p in sorted(bank.glob("Aset_rock_*_LOD0-0.npz"))]
        for kind, size in (("rib", "X"), ("taluschip", "M")):
            groups[kind] = [(p, k) for p, k in groups["bankscan"]
                            if k.startswith(f"Aset_rock_granite_{size}_")]
            if groups[kind]:
                palette[kind] = [kind]
        river_features = lake_features | (palette.keys() & {
            "brushwood", "ledge", "rapid", "spill", "bankheath", "rivergrass", "rib", "taluschip"})
        if riverbars.fans:
            river_features.update(("riverbar", "slopebar"))
        if "ledge" in river_features and scarp.is_dir():
            river_features.add("riverbed")
        ribbons = (terrain/"rivers.bin").read_bytes()
        margins = rapid_margin(height, ribbons, sand, route,
                               bumps, sea, features=river_features, density=density)
        sites = chain(sites, roads.clear_props(margins) if roads is not None else margins)
    if groups["block"]:
        from island_meadows import outcrops, stone_variants
        palette["tor"] = ["block"]
        sites = chain(sites, outcrops(height, sand, density, route, bumps, sea, levels, roads))
    if "frostledge" in palette:
        sites = chain(sites, snow_shoulders(height, density, route, snow_line, bumps, sea, levels))
    if "frostchip" in palette:
        from island_snowstones import snowstones
        sites = chain(sites, snowstones(height, density, route, snow_line, bumps, sea, levels, roads,
                                        ribbons=ribbons if levels is not None and waterways else None))
    variants = landmark_variants(roads, palette, groups, library / "sources")
    if landmarks is not None:
        # Attach authored groups before clearing roots. They go through
        # the same contact, LOD and collection rules as sampled sites.
        extra, chosen = landmarks(height=height, route=route, bumps=bumps, sea=sea,
                                  snow_line=snow_line, roads=roads, groups=groups,
                                  density=density, sand=sand)
        sites = chain(sites, extra)
        variants.update(chosen)
    clear = list(clear_rock_footprints(sites))
    scans = beach_scans(library)
    shore = beach_variants(clear, sand, sea, scans, palette=palette, groups=groups)
    if levels is not None and waterways and scans[0]:
        from island_outlet import outlet_stones
        blocks, choices = outlet_stones(height, ribbons, scans, bumps, sea)
        clear.extend(roads.clear_props(blocks) if roads is not None else blocks)
        shore.update(choices)
    catches = (windward_wrack(clear, scans[1], height, sand, density, route, bumps, sea, roads)
               if scarp.is_dir() and scans[1] else {})
    if levels is not None and waterways:
        clear = dry_roots(clear, height, ribbons, bumps, sea)
        variants.update(rapid_bank_variants(clear, groups, palette=palette))
    if "turfchip" in palette:
        from island_dunes import turf_variants
        variants.update(turf_variants(clear, groups))
    if "tor" in palette:
        variants.update(stone_variants(clear, groups))
    colonies = {}
    if groups.get("moor"):
        from island_wayside import moor_colonies
        tufts = [(s[1], s[3]) for s in clear if s[0] in ("roadtuft", "laketuft", "rivergrass")]
        if tufts:
            colonies = dict(zip(tufts, moor_colonies(tufts, density, sand)))
    tilted = {"rime": .48, "spall": .42, "shelf": .54, "wrack": .21,
              "snag": .258, "windfall": .26, "twig": .31}
    tilted.update(roadrock=.47, roadwall=.52, roadlog=.18, roadtuft=.10, roadheath=.14, bankheath=.14, brushwood=.08)
    tilted.update(lakeblock=.53, lakeshard=.45, lakewood=.33, laketuft=.12, rivergrass=.12)
    tilted.update(talus=.47)
    tilted.update(frostledge=.46, frostchip=.47, erratic=.49, turfchip=.43, tor=.36, pavement=.56)
    if levels is not None and waterways:
        tilted.update(spill=.48, rib=.37, taluschip=.35, shoal=.42, cobble=.44, driftwood=.29, washwood=.34, rapid=.43, ledge=.42)
    def fitted_sites(rows):
        if not rows:
            return
        def needs_grade(s):
            key = s[0], s[1], s[3]
            return s[0] in tilted or key in shore or variants.get(key, (None,))[0] == "spill"

        contacts = [(s[1], s[3]) for s in rows if needs_grade(s)]
        grades = iter(surface_grade(height, np.asarray(contacts), bumps, sea)) if contacts else iter(())
        bed = near_ground(height, [(s[1], s[3]) for s in rows], bumps, sea)
        for site, y in zip(rows, bed):
            yield site, y, next(grades) if needs_grade(site) else None

    shoulders = []

    def dress_banks():
        if not shoulders:
            return
        pockets = list(rock_pockets(shoulders, clear, height, density, sand, ribbons,
                                    route, bumps, sea, river_features))
        if roads is not None:
            pockets = roads.clear_props(pockets)
        tufts = [(s[1], s[3]) for s in pockets if s[0] == "rivergrass"]
        if tufts:
            colonies.update(zip(tufts, moor_colonies(tufts, density, sand)))
        yield from fitted_sites(pockets)

    def bed_sample(xz):
        return near_ground(height, xz, bumps, sea)

    import island_canopy
    from island_crags import headland, HeadlandCover
    canopy = island_canopy.CanopyClearance()
    cover = HeadlandCover()
    beds = {}
    for family, x, y, z, yaw, width, stretch in clear:
        if family == "headland":
            origin = (x, y, z)
            rock = headland(origin, yaw, width, stretch, bed_sample, sea=sea)
            cover.add(origin, yaw, rock[0], rock[3])
            beds[x, z] = rock

    cliff_scree(cover, slopebars, height, route, bumps, sea, roads)
    if cover.beds and scans[0]:
        from island_dune_talus import dune_talus
        debris = list(cliff_debris(cover, height, route, bumps, sea))
        debris.extend(dune_talus(cover, height, sand, density, route, bumps, sea, levels, roads,
                                 occupied=chain(clear, tuple(debris)),
                                 ribbons=ribbons if levels is not None and waterways else None))
        if roads is not None:
            debris = roads.clear_props(debris)
        shore.update(beach_variants(debris, sand, sea, scans))
        clear.extend(debris)

    if cover.beds and groups.get("moor"):
        from island_dune_tufts import dune_tufts
        tufts = list(dune_tufts(cover, height, sand, density, route, bumps, sea, levels, roads,
                                occupied=clear,
                                ribbons=ribbons if levels is not None and waterways else None))
        palette["dunetuft"] = ["moor"]
        tilted["dunetuft"] = .12
        colonies.update({(s[1], s[3]): 2 for s in tufts})
        clear.extend(tufts)

    exposures, supports, outlines = [], [], {}
    ledge_rims = {}
    bank_feet = []
    spray_rocks = []
    wash_rocks = []
    strand_logs = []
    # Collect actual contact sections first, keeping the debris out of
    # the parent pass and preserving all earlier placement identities.
    slides = rockfall(exposures, height, levels, route, bumps, sea, snow_line, supports)
    layers = chain(fitted_sites(clear), ((s, y, None) for s, y in slides), dress_banks())
    for (family, x, y, z, yaw, scale, stretch), local_y, grade in layers:
        if family in ("crag", "riverbed", "headland"):
            from island_crags import JOINT_PERIOD, river_shelf, spur
            # A local crag variant may select a metre-based builder and a
            # tiling material while retaining the same placement pipeline.
            authored = variants.get((family, x, z)) if family == "crag" else None
            if authored is not None:
                _, spur, key = authored
            else:
                key = "scarp" if scarp.is_dir() else "strata" if strata.is_dir() else "lichen_rock"
            if key not in materials:
                materials[key] = material(model, library / "sources", key)
            origin = (x, y, z)
            if family == "riverbed":
                from island_waters import water_at
                pos, normals, uv, indices, tint = river_shelf(
                    origin, yaw, scale, bed_sample, lambda p: water_at(ribbons, p, sea))
            elif family == "headland":
                pos, normals, uv, indices, tint = beds.pop((x, z))
            else:
                pos, normals, uv, indices, tint = spur(origin, yaw, scale, stretch, bed_sample)
            if key == "scarp":
                uv /= JOINT_PERIOD
            # Let the contact solver sample the exact same transform as
            # the importer. The variable height is already in the mesh.
            pos /= scale
            stamp = hashlib.blake2b(struct.pack("<dd", x, z), digest_size=8).digest()
            name = family + "_" + stamp.hex()
            mesh = model.mesh(name, materials[key], pos, normals, uv, indices, instanced=True, colors=tint)
            model.instance(mesh, name, origin, yaw, scale)
            canopy.add(model.doc["nodes"][-1], (pos, indices))
            rules[family].add(mesh)
            stats[family] += 1
            # The spur already buries its whole perimeter. A second
            # gravel strip would trace a pale outline up the bare wall.
            if scale >= 68.:
                cut, _, transform = placed_section(pos, indices, origin, yaw, scale, 1., bed_sample)
                if cut is not None:
                    rim = cut @ transform * scale + [x, z]
                    exposures.append((int(stamp.hex(), 16), rim, scale))
            continue
        if family == "roadbar" and not lakebars.fans:
            continue
        if family in ("lakebar", "roadbar", "riverbar", "slopebar"):
            key = hashlib.blake2b(struct.pack("<dd", x, z), digest_size=8).digest()
            if family == "riverbar":
                bars, tag = riverbars, "RiverGravel_"
            elif family == "slopebar":
                bars, tag = slopebars, "Scree_"
            elif family == "lakebar":
                bars, tag = lakebars, "Bar_"
            else:
                bars, tag = roadbars, "RoadGravel_"
            bars.place(key[0] % len(bars.fans), tag + key.hex(), np.array([x, z]),
                       scale, yaw, height, sand, bumps, sea, route,
                       bed_offset=roads.gravel_offset if family == "roadbar" else None)
            continue
        if family == "driftwood" and family not in palette:
            continue
        # Large outcrops retain their existing height and skirt datum.
        if scale < 12.:
            y = float(local_y)
        variant = variants.get((family, x, z))
        if (family, x, z) in shore:
            variant, scale = shore[family, x, z]
            y = float(local_y)
            if family == "wrack" and (x, z) in catches:
                variant, scale, yaw, stretch = catches[x, z]
        if cobbles and variant is None and (family == "lakeshard" or (family == "shoal" and scale <= 1.8)):
            variant, scale = cobble_variant(cobbles, x, z, scale)
        name, group, path, key = prototype_at(family, x, z, palette, groups,
                                               surf=abs(y - sea) < .35 * scale,
                                               variant=variant,
                                               colony=colonies.get((x, z)))
        if sea_rock and family == "coast" and group == "basalt":
            key = "marine_basalt"
        if group == "basalt" and family == "ridge" and strata.is_dir():
            key = "strata"
        if group in cliffs:
            # The sampled grade points uphill. Present the scanned face
            # to the valley and seat its closed back against the slope.
            yaw += math.pi
            if strata.is_dir():
                key = "strata"
        # Keep distinct vertex tints on bank and woodland versions of
        # the same branch even though their bark textures are shared.
        horizontal = group in ("fallen", "jetsam", "wrack", "twig", "windfall", "washwood", "lakewood")
        # Continuous walls feed the large rockfall aprons below. Blend
        # only the exposed ends of short, standalone ribs into the hill.
        taper = group in cliffs and family == "ridge" and scale < 68.
        mesh_key = (path, key, (taper, family == "talus", horizontal, group in ("washwood", "lakewood"), group == "block",
                                group == "spill", group in ("strandrib", "tidestone"), family == "rivergrass",
                                group == "jetsam"))
        if mesh_key not in meshes:
            if key not in materials:
                materials[key] = material(model, library / "sources", key)
            with np.load(path, allow_pickle=False) as data:
                v, indices = data["vertices"], data["indices"]
                if group in ("twig", "windfall", "washwood", "lakewood"):
                    v, indices = rest_branch(v, indices)
                elif horizontal:
                    v = fallen_log(v)
                elif group in ("alpine", "frostchip", "frostledge"):
                    from island_rime import backing
                    v, indices = backing(v, indices)
                label = key if key.startswith("Alpine_") else path.stem+"_"+key+("_fallen" if group == "fallen" else "")
                tint = mossy_base(v, tilted[group]) if group in TIMBER else None
                if group in cliffs:
                    atlas = None
                    if key == "strata":
                        path_rgb = library / "sources" / group / "textures" / f"{group}_diff_1k.jpg"
                        atlas = cv2.imread(str(path_rgb))
                        if atlas is None:
                            raise ValueError(f"Missing original cliff atlas at {path_rgb}")
                    v, indices, tint = cliff_surface(v, indices, atlas, taper=taper)
                    if taper:
                        label += "_rib"
                if group == "basalt" and key == "strata":
                    # Match the grey parent rock, including the sheltered foot.
                    h = v[:, 1] / max(float(v[:, 1].max()), 1.e-6)
                    tint = np.ones((len(v), 4), dtype="f")
                    tint[:, :3] = (.11 + .195*h[:, None]) * [.88, .91, .98]
                    v[:, 6:8] *= 2.45
                if group in ("erratic", "lakeblock"):
                    # Moss on the sheltered sides, weathered stone above.
                    tint = mossy_base(v, tilted[group], lichen=True)
                    v[:, 6:8] *= 1.34
                if group in ("roadwall", "roadslab", "roadspire", "roadlog"):
                    # Original UVs include baked edge padding. Repeating
                    # the source atlas would expose its seams.
                    tint = mossy_base(v, .34 if group != "roadlog" else .23, lichen=group != "roadlog")
                    if group != "roadlog":
                        # Exposed, chalky scan faces need the same soil
                        # deposits as the sheltered granite fragments.
                        tint[:, :3] *= [.76, .74, .69]
                    if not key.startswith("Aset_"):
                        v[:, 6:8] *= 1.53
                if group == "thicket":
                    tint = np.ones((len(v), 4), dtype="f")
                    light = np.clip(v[:, 1]/.87, 0., 1.)
                    tint[:, :3] = (.47+.53*light[:, None])*[1., .98, .93]
                if group == "moor":
                    if family == "rivergrass":
                        label += "_upland"
                    tint = moor_tint(v, data["pigment"], upland=family == "rivergrass")
                if family == "talus":
                    # The pale rock tile is shared with the beach. Keep
                    # the sheltered foot darker on fragmented inland scree.
                    label += "_talus"
                    h = v[:, 1]/max(float(v[:, 1].max()), 1.e-6)
                    tint = np.ones((len(v), 4), dtype="f")
                    tint[:, :3] = (.16+.34*h[:, None])*[.91, .94, 1.]
                    if key == "rock_08":
                        v[:, 6:8] *= 2.45
                if group == "pavement":
                    # Pale sand gathers around the base of wind-polished
                    # fragments. Use the same stone set for the PBR fines.
                    h = v[:, 1]/max(float(v[:, 1].max()), 1.e-6)
                    tint = np.ones((len(v), 4), dtype="f")
                    tint[:, :3] = (.57+.29*h[:, None])*[.98, .93, .86]
                if group in ("ford", "lakeshard", "wash"):
                    tint = waterworn_stone(v)
                if group in ("slide", "block"):
                    # Preserve the mineral colour of the parent wall.
                    # Darken just the buried underside of detached slabs.
                    h = v[:, 1]/max(float(v[:, 1].max()), 1.e-6)
                    tint = np.ones((len(v), 4), dtype="f")
                    tint[:, :3] = (.23+.48*h[:, None])*[1., .88, .75]
                    if group == "block":
                        label += "_block"
                        v[:, 6:8] *= 3.2
                if group == "spill":
                    # Preserve the lichen and fractures on their original
                    # UV islands. Only the sheltered foot stays saturated.
                    label += "_spill"
                    align_bank_scan(v, indices)
                    tint = bank_contact_tint(v)
                if group in ("rib", "taluschip"):
                    label += "_"+group
                    align_bank_scan(v, indices, slab=True)
                    turn_outcrop_edges(v, indices)
                    tint = mossy_base(v, .38, lichen=True)
                    tint[:, :3] *= [.35, .37, .42]
                if group in ("strandrib", "tidestone"):
                    label += "_strand"
                    shape_strand(v, indices, rib=group == "strandrib")
                    tint = waterworn_stone(v)
                    tint[:, :3] = .34 + .83*tint[:, :3]
                if group == "jetsam":
                    # Preserve the bleached crown above a deeply buried cut.
                    deepen_ledge(v, band=.69, depth=.20)
                    tint = waterworn_stone(v)
                    tint[:, :3] = np.minimum(1., .11 + tint[:, 1:2]*[1.03, 1.14, 1.29])
                if group == "rapid":
                    tint = waterworn_stone(v)
                    tint[:, :3] = .12 + .82*tint[:, :3]
                if group == "ledge":
                    tint = finish_ledge(v, native=key.startswith("Aset_"))
                if group in ("washwood", "lakewood"):
                    # Use a distinct material tint for sun-bleached timber.
                    # Shared bark map, independent mesh from shaded twigs.
                    label += "_washwood"
                    tint = mossy_base(v, tilted[group])
                    tint[:, :3] = np.minimum(1., tint[:, 1:2] * [.89, 1., 1.08])
                surface = materials[key]
                if group == "jetsam":
                    if key not in driftwood:
                        driftwood[key] = strand_timber(model, surface)
                    surface = driftwood[key]
                    label += "_driftwood"
                mesh = model.mesh(label, surface, v[:, :3], v[:, 3:6],
                                  v[:, 6:8], indices, instanced=True, colors=tint)
                plant_height = float(data["rootHeight"]) if "rootHeight" in data else float(np.max(v[:, 1]))
                meshes[mesh_key] = mesh, plant_height, (v[:, :3], indices)
                if shingle.fans and group in ("surf", "sandstone", "granite", "basalt"):
                    coast_meshes[mesh] = v, indices
        mesh, height_ratio, shape = meshes[mesh_key]
        if family == "talus":
            # Broad thin plates lie closer to parallel with the bed
            # than tall blocks. Interpolate by the scan's aspect ratio.
            grade = talus_grade(grade, height_ratio)
            y = float(local_y)
        if group == "ledge":
            # A shelf has a minimum thickness proportional to its width,
            # even if the source is a thin, nearly horizontal scan.
            stretch *= 1.36 + .10/max(height_ratio, .01)
            y = float(local_y)
        if family == "rivergrass":
            stretch *= 1.22
        if group in ("strandrib", "tidestone"):
            grade = np.asarray(grade)*(.46 if group == "strandrib" else .85)
            if group == "strandrib":
                stretch *= 1.32
        if group == "spill":
            # A large glacial block settles against the incline without
            # following every ripple as closely as loose shingle.
            grade = .61*np.asarray(grade)
            stretch *= .85
        # Small fragments cannot span the near displacement range. The
        # GPU scree layer plants them on the exact refined triangle instead.
        if ("frostchip" in palette and family in ("frostchip", "spall") and
                scale * height_ratio * stretch < .39):
            continue
        if group == "wash" and scale * height_ratio * stretch < .30:
            continue
        if group != "wash" and family in ("lakeblock", "lakeshard", "spill") and scale * height_ratio * stretch < .355:
            continue
        if family in ("roadrock", "turfchip") and scale * height_ratio * stretch < .225:
            continue
        if family == "pavement" and scale * height_ratio * stretch < .40:
            continue
        if family == "erratic" and scale * height_ratio * stretch < .51:
            continue
        depth = .06 if family in FOLIAGE else .23 if family in ("wood", "driftwood") else .39
        # Do not lay bare talus over a powder cap or across the surf.
        contact = family in contact_families and 31 < y < snow_line - 590
        if grade is not None:
            if group in ("tidestone", "strandrib"):
                depth = .34 if group == "strandrib" else .41
            else:
                depth = .48 if group == "spill" else tilted[family]
            depth += .075*min(1.5, math.hypot(*grade))
        if family in ("roadheath", "roadtuft", "laketuft", "rivergrass", "bankheath"):
            depth = .10 if group == "moor" else .18
        y -= depth * height_ratio * scale * stretch
        rotation = bed_rotation(yaw, grade) if grade is not None else None
        if family == "grass":
            # The root of an off-centre tuft can hang beyond a convex bank.
            # Preserve the existing sink where it works. Two centimetres of
            # contact keeps short blades visible, unlike the rock allowance.
            y = seat_grass(shape, (x, y, z), (scale, scale*stretch, scale),
                           rotation or bed_rotation(yaw, (0., 0.)), bed_sample)
        elif group in ("wash", "tidestone", "strandrib", "jetsam") or family in ("talus", "snag", "windfall", "pavement", "spill", "lakeblock",
                                         "lakeshard", "lakewood", "roadlog", "roadrock", "roadwall", "turfchip"):
            y = settle_prop(shape[0], (x, y, z), (scale, scale*stretch, scale), rotation, bed_sample)
        if (family in ("coast", "shingle", "beachblock") or
                group in ("spill", "ledge", "rib", "taluschip", "jetsam")):
            # Broad thin lips can bridge a small dip under their centre.
            if mesh not in ledge_rims:
                from island_rock import rim_samples
                ledge_rims[mesh] = rim_samples(*shape)
            y = seat_ledge(ledge_rims[mesh], (x, y-.09 if group == "ledge" else y, z), (scale, scale*stretch, scale),
                           rotation or bed_rotation(yaw, (0., 0.)), bed_sample)
        if cover.beds and family in ("rockfall", "shelf", "coast", "shingle", "beachblock", "pavement", "wrack"):
            if cover.buried(shape[0], (x, y, z), (scale, scale*stretch, scale),
                            rotation or bed_rotation(yaw, (0., 0.)),
                            bed_sample=bed_sample if family == "beachblock" else None):
                continue
        bank_rim = None
        if (group == "rib" and scale >= 3.25) or (group == "spill" and scale >= 5.):
            section, _, _ = placed_section(*shape, (x, y, z), yaw, scale, stretch,
                                            bed_sample, rotation=rotation)
            if section is not None:
                seed = int(name.rsplit("_", 1)[1], 16)
                rim = section*scale + [x, z]
                shoulders.append(((seed ^ (seed >> 32)) & 0xffffffff, rim))
                if family == "bank" and group == "spill":
                    bank_rim = rim
        if bank_rim is None:
            rules[family].add(mesh)
        if contact:
            rim = skirts.add(height, shape, (x, y, z), yaw, scale, stretch, bed_sample, rotation=rotation)
            if group in cliffs and scale >= 68. and rim is not None:
                exposures.append((int(name.rsplit("_", 1)[1], 16), rim, scale))
                if scale >= 96.:
                    if mesh not in outlines:
                        outlines[mesh] = cv2.convexHull(shape[0][:, ::2].copy())[:, 0, :]
                    c, s = math.cos(yaw), math.sin(yaw)
                    edge = outlines[mesh] @ np.array([[c, -s], [s, c]]) * scale + [x, z]
                    supports.extend(cliff_supports(rim, edge, scale))
        if family == "coast" and mesh in coast_meshes and scale >= 5 and sea-1 < local_y < sea+19:
            shingle.add(int(name.rsplit("_", 1)[1], 16), *coast_meshes[mesh], (x, y, z),
                        yaw, scale, height, sand, bumps, sea, route)
        model.instance(mesh, name, (x, y, z), yaw, scale)
        if family == "wrack":
            strand_logs.append((int(name.rsplit("_", 1)[1], 16), x, z, scale))
        # Only the tall woody layer can envelop a walking camera. The
        # plant owns its fade anchor, independent of the scene root.
        if family in ("brushwood", "shrub"):
            model.doc["nodes"][-1].setdefault("extras", {})["smvk.ditherCloseup"] = True
        if rotation is not None:
            model.doc["nodes"][-1]["rotation"] = rotation
        model.doc["nodes"][-1]["scale"][1] *= stretch
        canopy.add(model.doc["nodes"][-1], shape)
        if bank_rim is not None:
            bank_feet.append((model.doc["nodes"][-1], bank_rim, shape[0]))
        if group in ("ledge", "rapid", "wash"):
            spray_rocks.append((family, model.doc["nodes"][-1]))
            if group == "wash":
                wash_rocks.append(model.doc["nodes"][-1])
        stats[family] += 1
    if bank_feet:
        damp_bank_feet(model, bank_feet, rules, ribbons, bed_sample, sea)
    if spray_rocks:
        spray_materials(model.doc, spray_rocks, rules, ribbons, sea)
    if wash_rocks:
        riverbars.deposit(wash_rocks, [path for path, _, _ in cobbles], ribbons,
                          height, sand, bumps, sea, route)
    if skirts.tiles or shingle.instances:
        if "lichen_rock" not in materials:
            materials["lichen_rock"] = material(model, library / "sources", "lichen_rock")
    if skirts.tiles:
        rules["contact"].update(skirts.emit(model, materials["lichen_rock"]))
        print("Rock contacts", sum(map(len, skirts.tiles.values())), "tiles", len(skirts.tiles))
    if shingle.instances:
        rules["shingle"].update(shingle.emit(model, materials["lichen_rock"]))
        print("Granite splinters", shingle.count, "patches", len(shingle.instances), flush=True)
    if riverbars.instances:
        if "rock_08" not in materials:
            materials["rock_08"] = material(model, library / "sources", "rock_08")
        rules["riverbar"].update(riverbars.emit(model, materials["rock_08"], "RiverBar"))
        print("River pebbles", riverbars.count, "patches", len(riverbars.instances), flush=True)
    if lakebars.instances:
        if "rock_08" not in materials:
            materials["rock_08"] = material(model, library / "sources", "rock_08")
        rules["lakebar"].update(lakebars.emit(model, materials["rock_08"], "LakeBar"))
        print("Lake pebbles", lakebars.count, "patches", len(lakebars.instances), flush=True)
    if slopebars.instances:
        if "rock_08" not in materials:
            materials["rock_08"] = material(model, library / "sources", "rock_08")
        rules["slopebar"].update(slopebars.emit(model, materials["rock_08"], "Scree"))
        print("Scree", slopebars.count, "patches", len(slopebars.instances), flush=True)
    if roadbars.instances:
        if "rock_08" not in materials:
            materials["rock_08"] = material(model, library / "sources", "rock_08")
        rules["roadbar"].update(roadbars.emit(model, materials["rock_08"], "RoadBar"))
        print("Road pebbles", roadbars.count, "patches", len(roadbars.instances), flush=True)
    if strand_logs and "rock_08" in materials:
        import island_wrack
        kelp = list(island_wrack.deposits(strand_logs, bed_sample, sand, density, route, sea,
                                         levels=levels, roads=roads))
        rules["wrack"].update(island_wrack.emit(model, materials["rock_08"], kelp))
        print("Stranded kelp", len(kelp), "clumps", flush=True)
    if scarp.is_dir() and "rock_08" in materials and cover.beds:
        from island_swash_stones import swash_stones
        rules["shingle"].update(swash_stones(model, materials["rock_08"], height, sand, density,
                                              route, bumps, sea, WINDWARD_HEADLANDS,
                                              levels=levels, roads=roads))
    model.save()
    blocked = canopy.blocked(tools, density, bed_sample)
    changed = island_canopy.apply(terrain, density, blocked)
    print("Canopy exclusions", len(blocked), "candidates across", changed, "tiles", flush=True)
    from vegetation_textures import cook_cutouts
    grids = {name: "1x1" for name in materials
             if name in SCAN_PLANTS or name.startswith(("fern_", "grass_", "shrub_"))}
    grids.update(MoorGrass="2x2", Brushwood="2x2")
    grass_minima = {name: grass_coverage_min for name in grids
                    if name.startswith("grass_") or name in ("MoorGrass", "TallGrass", "BankTuft")}
    cook_cutouts(model.path, tools, grids, min_cells=grass_minima)
    path = terrain / "ecotopes.placement"
    text = path.read_text(encoding="utf-8").rstrip() + "\n"
    for family, ids in rules.items():
        rows = "3 4 5 6" if family in ("wood", "moraine", "woodfern", "oxalis", *TIMBER) else "0 1 2 3 4 5 6"
        if family in ("erratic", "tor", "turfchip"):
            rows = "0 3"
        if family in ("pavement", "dunetuft"):
            rows = "1"
        if family in ("rush", "lakewood", "lakeblock", "lakeshard", "lakebar", "riverbar", "slopebar", "spill", "rib", "taluschip", "banktuft", "bankheath", "plantain", "laketuft", "rivergrass"):
            rows = "0 2 3"
        text += f'rule "Island {family}" {rows}\n'
        text += "".join(f'placed "models/Island/Island.geometry#mesh.{i}/prim.0"\n' for i in sorted(ids))
    write(path, text)
    credits = "Replacement materials and supplementary meshes (Poly Haven, CC0)\n"
    sources = {key for key in materials.keys()-SCAN_PLANTS if not key.startswith(("Alpine_", "Aset_"))}
    sources.discard("scarp")
    if "strata" in sources:
        sources.remove("strata")
        sources.update(cliffs)
    if "marine_basalt" in sources:
        sources.remove("marine_basalt")
        sources.update(("cliff_side", "lichen_rock"))
    if groups["alpine"]:
        sources.update(("cliff_side", "snow_02"))
    credits += "".join(f"https://polyhaven.com/a/{key}\n" for key in sorted(sources))
    matched = [m for m in materials if m.startswith("Aset_")]
    if matched:
        credits += "\nLocal Quixel Megascans source atlases (separate asset terms)\n"
        credits += "".join(m+"\n" for m in sorted(matched))
    for surface in (strata, scarp):
        if surface.name in materials:
            credits += "\nLocal Quixel Megascans rock surface (separate asset terms)\n"
            credits += next(surface.glob("*_Albedo.jpg")).stem.removesuffix("_Albedo")+"\n"
    if SCAN_PLANTS.intersection(materials):
        credits += "\nLocal Quixel Megascans plant meshes and PBR atlases (separate asset terms)\n"
        credits += "".join(f"{p.stem} · {key}\n" for p, key, _ in meshes if key in SCAN_PLANTS)
    if "Brushwood" in materials:
        from island_wayside import SHRUBS
        credits += "".join(f"{code} · Brushwood\n" for code, _, _ in SHRUBS)
    credits += "\nLocal Quixel Megascans geometry (separate asset terms)\n"
    names = {p.stem.removeprefix("Alpine_") for p, _, _ in meshes}
    if shingle.instances:
        names.add(chips[0].stem)
    credits += "".join(f"{name}\n" for name in sorted(names) if name.startswith("Aset_"))
    if lakebars.instances or roadbars.instances or riverbars.instances or slopebars.instances:
        credits += "".join(p.stem + "\n" for p in gravel)
    write(out / "credits/island.txt", credits)
    print("Island placements", dict(stats), "meshes", len(meshes), flush=True)
    lines.append('source -n 0 -p "models/Island/Island.geometry" -name "Island" -resident -t 0 0 0 0 0 0;')
    # Keep the original close-up mesh. Give distant cliff instances two
    # more targets. The renderer still chooses by projected geometric error.
    subprocess.run([tools / "Import", model.path, "--lods", "on", "--meshlets", "on",
                    "--lod-ratios", "0.75,0.5,0.3,0.15,0.065,0.025", "--lod-error", "0.045",
                    "--impostor", "off", "--force"],
                   cwd=tools, check=True)
