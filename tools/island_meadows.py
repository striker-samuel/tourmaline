"""Low glacial ridges and exposed rock crowns in open island grassland."""

import cv2
import numpy as np

from forest_descent import _groves
from island_population import cell_noise, near_ground, route_clearance
from island_skirts import terrain_y


def _smooth(x):
    t = np.clip(x, 0., 1.)
    return t*t*(3.-2.*t)


def _open_ground(height, sand, canopy, sea):
    size = len(height)
    dry = cv2.resize(sand, (size, size), interpolation=cv2.INTER_AREA)
    trees = cv2.resize(canopy, (size, size), interpolation=cv2.INTER_AREA)
    return (height > sea+4.) & (height < sea+910.) & (trees < 52) & (dry < 108)


def sculpt(height, sand, canopy, protected, route, sea, *, span=40000.):
    """Raise broken, elongated knolls in the flats before the height tiles are split."""
    pitch = span/len(height)
    mask = _open_ground(height, sand, canopy, sea)
    if protected is not None:
        mask &= protected < .01
    # Leave existing cliffs, beaches and steep foothills alone. Ease the
    # entire landform out towards the edge of a strip, including road cuts.
    kernel = np.ones((3, 3), "u1")
    relief = cv2.dilate(height, kernel) - cv2.erode(height, kernel)
    mask &= relief < .42*pitch
    j, i = np.nonzero(mask)
    x, z = (np.array([i, j], dtype="f") + .5)*pitch - .5*span
    mask[j, i] &= route_clearance(x, z, route) > 112.
    inside = cv2.distanceTransform(mask.astype("u1"), cv2.DIST_L2, 5)[j, i]*pitch
    weight = _smooth((inside-2.*pitch)/67.)
    # Streamlined rock spurs split and fade into turf. Bend the strike
    # over several hundred metres instead of repeating parallel waves.
    x += 53.*_groves(x/204., z/233. + 13.)
    z += 68.*_groves(x/301. - 19., z/227.)
    u, v = .8*x-.6*z, .6*x+.8*z
    fold = _groves(u/152. + 7., v/58. - 27.)
    outcrop = _smooth((fold+.27)/1.07)
    shoulder = _groves(u/71. - 39., v/39. + 51.)
    broad = _groves(x/260. + 3., z/224. + 44.)
    # Smooth the new relief alone. A two-sample apron keeps the filtered
    # height inside the meadow without blurring existing roads or banks.
    shift = np.zeros_like(height)
    shift[j, i] = weight*((6.5 + 2.7*broad)*outcrop + 1.05*shoulder + 1.26*broad)
    height[mask] += cv2.GaussianBlur(shift, (5, 5), 1.1)[mask]


def outcrops(height, sand, canopy, route, bumps, sea, levels, roads):
    """Find prominent meadow crests and split each crown into related slabs."""
    pitch = 40000./len(height)
    mask = _open_ground(height, sand, canopy, sea)
    radius = max(1, round(49./pitch))
    size = 2*radius+1
    # Only use sustained grass cover. A tiny hole in a forest, a road
    # shoulder or a lone dry texel cannot support a whole group of rocks.
    interior = cv2.boxFilter(mask.astype("f"), -1, (size, size)) > .85
    heights = cv2.blur(height, (3, 3))
    rim = cv2.blur(height, (2*size+1, 2*size+1))
    prominence = heights - rim
    relief = cv2.dilate(height, np.ones((3, 3), "u1")) - cv2.erode(height, np.ones((3, 3), "u1"))
    summit = cv2.dilate(heights, np.ones((size, size), "u1"))
    j, i = np.nonzero(mask & interior & (heights == summit) & (prominence > 1.45) & (relief < .27*pitch))
    if not len(i):
        return
    q = (np.column_stack((i, j))+.5)*pitch - 20000.
    keys = (j*len(height)+i).astype("u4")
    # Keep neighbouring landmarks apart. Use height prominence and a
    # stable, cell-keyed tiebreaker, never the traversal order of the tiles.
    rank = np.minimum(6., prominence[j, i]) + 1.6*cell_noise(keys, 182)
    ok = route_clearance(*q.T, route) > 150.
    if roads is not None:
        ok &= roads.query(q, 67.)[0] > 65.
    if levels is not None:
        water = cv2.dilate(levels, np.ones((5, 5), "u1"))
        ok &= height[j, i] > terrain_y(water, q)*(5120./65535.) - 512. + 12.
    chosen = []
    for k in np.argsort(-rank, kind="stable"):
        if ok[k] and all((q[k, 0]-x)**2+(q[k, 1]-z)**2 > 178.**2 for x, z in chosen):
            chosen.append(q[k])
            rng = np.random.default_rng([2195, int(keys[k])])
            yaw = rng.uniform(.26, .97)
            strike = np.array([np.cos(yaw), -np.sin(yaw)])
            cross = strike[::-1]*[-1., 1.]
            # A cleft in paired tors, a stepped ridge or a low whaleback.
            # Vary silhouettes, but keep the strike coherent within a site.
            style = rng.integers(3)
            mass = rng.uniform(12., 22.)
            if style == 0:
                profile = [(-.56, 1., 1.48), (.56, .86, 1.33), (1.11, .56, .73), (-1.1, .49, .85)]
            elif style == 1:
                profile = [(-.84, .64, .81), (-.34, 1., 1.21), (.32, .91, .86), (.92, .63, .63), (1.3, .46, .54)]
            else:
                profile = [(-.48, .85, .67), (.13, 1., .83), (.78, .82, .58)]
            for offset, fraction, stretch in profile:
                p = q[k] + mass*(strike*offset + cross*rng.uniform(-.19, .19))
                width = mass*fraction
                y = near_ground(height, [p], bumps, sea)[0]
                if (y < sea+4. or terrain_y(sand, p[None])[0] > 105 or
                        terrain_y(canopy, p[None])[0] > 47):
                    continue
                yield "tor", p[0], y, p[1], yaw+rng.uniform(-.31, .31), width, stretch


def stone_variants(sites, groups):
    """Reuse the painted scans, keeping neighbouring faces distinct."""
    import hashlib
    import struct

    # A crown spans at most 55 m and the anchors are at least 178 m apart.
    # Assign the widest pieces first. Unrelated edits do not change the
    # order or selection within any other group.
    result = {}
    walls = [("roadwall", *item) for item in groups.get("roadwall", ())]
    spires = [("roadspire", *item) for item in groups.get("roadspire", ())]
    tors = [s for s in sites if s[0] == "tor"]
    for family, x, _, z, _, width, stretch in sorted(tors, key=lambda s: (-s[5], s[1], s[3])):
        nearby = {v[1] for (_, u, w), v in result.items() if (u-x)**2+(w-z)**2 < 75.**2}
        choices = spires + walls if stretch > 1.15 else walls
        available = [v for v in choices if v[1] not in nearby]
        if available:
            key = hashlib.blake2b(struct.pack("<dd", x, z), digest_size=4).digest()
            j = int.from_bytes(key, "little")
            result[family, x, z] = available[j % len(available)]
    return result
