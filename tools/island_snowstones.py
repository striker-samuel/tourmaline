# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Partly exposed granite on small, forested shelves below the high scree."""
import math

import cv2
import numpy as np

from island_population import cell_noise, near_ground, route_clearance, spaced_sites, surface_grade
from island_skirts import terrain_y


MAX_GROUPS = 384


def _seeds(route, seed):
    # Jittered cells keep the placement local. A painted clearing must
    # never shift the random sequence of the next grove.
    cells = 250
    pitch = 40000./cells
    grid = np.indices((cells, cells), dtype="i").reshape(2, -1).T
    keys = np.arange(len(grid), dtype="u4") ^ np.uint32(seed)
    jitter = np.column_stack((cell_noise(keys, 1), cell_noise(keys, 2)))
    points = (grid+.12+.76*jitter)*pitch - 20000.
    if route["length"] <= 0:
        return keys, points

    # Closer spacing on the two outer shoulders of the open descent.
    # Stay outside the same 42 m reserve as every other rock family.
    i = np.arange(math.ceil(route["length"]/32.), dtype="u4")
    lane = np.concatenate((i, i + np.uint32(1 << 29))) ^ np.uint32(seed ^ (1 << 30))
    s = (np.tile(i, 2)+.18+.64*cell_noise(lane, 1))*32.
    axis = np.interp(s/route["spacing"], np.arange(len(route["lateral"])), route["lateral"])
    x = axis + np.repeat([-1., 1.], len(i))*(46. + 37.*cell_noise(lane, 2))
    q = np.column_stack((x, route["origin"][2]-s))
    return np.concatenate((keys, lane)), np.vstack((points, q))


def snowstones(height, density, route, snow_line, bumps, sea, levels=None, roads=None, *,
               ribbons=None, seed=6893):
    """Reuse the snow-painted frostchip mesh in small transverse groups."""
    if snow_line <= sea:
        return
    keys, p = _seeds(route, seed)
    # Heath paint is also the exposed rock channel above the forest.
    # Use altitude and canopy density to identify the sheltered openings.
    lo, hi = max(sea+16., snow_line-255.), snow_line+780.
    y = terrain_y(height, p)
    use = (y > lo) & (y < hi)
    p, keys = p[use], keys[use]
    if not len(p):
        return
    cover = terrain_y(density, p)
    slope = surface_grade(height, p, bumps, sea)
    grade = np.linalg.norm(slope, axis=1)
    # A shoulder or shallow hollow can trap fallen blocks. Avoid the
    # scoured gullies and sharp summits by checking a wider footprint.
    ring = np.array([[14., 0.], [0., 14.], [-14., 0.], [0., -14.]])
    rise = y[use]-terrain_y(height, p[:, None]+ring).mean(axis=1)
    use = (cover >= 9) & (cover < 153) & (grade > .06) & (grade < .90)
    use &= (rise > -1.35) & (rise < 1.8)
    use = spaced_sites(p, use, cell_noise(keys, 3), keys, 9.)
    if not len(use):
        return
    p, keys = p[use], keys[use]
    strike = np.arctan2(*slope[use].T) + .58*(cell_noise(keys, 4)-.5)
    along = np.column_stack((np.cos(strike), -np.sin(strike)))
    side = along[:, ::-1]*[-1., 1.]

    # A larger cap anchors each group. Its chips cross the slope with a
    # slight stagger and different yaw, sharing the same buried granite.
    pieces = []
    for i, flank in enumerate((0., 1., -1., 1.97)):
        w, h, gap, shift, turn, flip, chance = (cell_noise(keys, 10 + i*8 + j) for j in range(7))
        size = (1.36+.44*w) if not i else (.78+.27*w)
        stretch = (.95+.20*h) if not i else (.99+.15*h)
        step = flank*(1.06+.47*gap)
        stagger = (.94*shift-.38) if i else np.zeros(len(keys))
        q = p+along*step[:, None]+side*stagger[:, None]
        yaw = strike+1.5*(turn-.5)+np.pi*(flip>.5)
        pieces.append((q, yaw, size, stretch, chance < (1., .94, .80, .35)[i]))

    # Test the final offsets as well as the anchor. A dry DEM texel can
    # miss a narrow river so also test the actual triangles when available.
    q, yaw, size, stretch, keep = map(np.concatenate, zip(*pieces))
    bed = near_ground(height, q, bumps, sea)
    grade = np.linalg.norm(surface_grade(height, q, bumps, sea), axis=1)
    # A steeper downhill face exposes more stone. Reduce its size to
    # keep the highest crowns around 75 cm above the snow.
    size = np.minimum(size, (2.1-.70*grade)/stretch)
    cover = terrain_y(density, q)
    keep &= (bed > lo) & (bed < hi) & (grade < .94) & (cover >= 9) & (cover < 166)
    keep &= np.max(np.abs(q), axis=1) < 19990.
    keep &= route_clearance(*q.T, route) > 42. + size
    if levels is not None:
        flood = cv2.dilate(levels, np.ones((3, 3), "u1"))
        x, z = np.clip((q+20000.)*(len(flood)/40000.), 0, len(flood)-1).astype(int).T
        keep &= bed > flood[z, x]*(5120./65535.) - 512. + 5. + size
    if ribbons is not None:
        from island_waters import water_at
        keep &= bed > water_at(ribbons, q, sea) + 5. + size
    if roads is not None:
        keep &= roads.query(q, 96.)[0] > 4.+size
    groups = keep.reshape(len(pieces), -1)
    # Cap complete groups, using hash order to avoid a geographic bias.
    live = np.flatnonzero(groups[0])
    if len(live) > MAX_GROUPS:
        order = np.argsort(cell_noise(keys[live], 5), kind="stable")
        groups[0, live[order[MAX_GROUPS:]]] = False
    groups[1:] &= groups[0]
    for k in np.flatnonzero(keep):
        yield "frostchip", q[k, 0], bed[k], q[k, 1], yaw[k], size[k], stretch[k]
