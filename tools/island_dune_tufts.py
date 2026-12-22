# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Bleached grass in wind-combed pockets above the volcanic strand."""

import numpy as np
from scipy.spatial import cKDTree

from island_population import cell_noise, near_ground, route_clearance, spaced_sites, surface_grade
from island_skirts import terrain_y


MAX_PATCHES = 36
TUFTS = 20
WIND = np.array([.94, -.34])


def _pockets(cover, height, sand, density, route, bumps, sea, seed):
    # Wind follows the dune field. Sand against a headland traps seed,
    # leaving exposed wall, bare lower foreshore and inland sand alone.
    pitch = 3.
    cells = cover.cells(pitch, 23.)
    grid = cells*pitch
    ground = near_ground(height, grid, bumps, sea)
    rock = cover.height_at(grid)-ground
    edge = grid[rock > .38]
    cells = cells[(rock < 0.) & (ground > sea+10.) & (ground < sea+45.)]
    if not len(edge) or not len(cells):
        return None
    x, z = cells.astype("u4").T
    keys = x*np.uint32(0xa6e29125) ^ z*np.uint32(0x9e3779b9) ^ np.uint32(seed)
    jitter = np.column_stack((cell_noise(keys, 1), cell_noise(keys, 2)))
    p = pitch*(cells+.73*(jitter-.5))
    bed = near_ground(height, p, bumps, sea)
    gap, face = cKDTree(edge).query(p)
    grade = np.linalg.norm(surface_grade(height, p, bumps, sea), axis=1)
    dry = terrain_y(sand, p)
    use = ((gap > 2.8) & (gap < 21.) & (grade > .30) & (grade < .69) &
           (dry > 164) & (terrain_y(density, p) < 20) &
           (bed > sea+13.) & (bed < sea+42.) & (route_clearance(*p.T, route) > 140.))
    exposure = ((edge[face]-p)@WIND)/np.maximum(gap, 1.)
    use &= exposure > .22
    # Prefer the windward shoulder and avoid unstable leeward slip faces.
    # Use local maxima to leave larger gaps between colonies.
    score = (cell_noise(keys, 3) + .16*exposure + .19*(dry/255.) -
             .032*np.abs(gap-7.) - .034*np.abs(bed-sea-23.))
    ids = spaced_sites(p, use, score, keys, 7.)
    if not len(ids):
        return None
    ids = ids[np.argsort(-score[ids], kind="stable")[:MAX_PATCHES]]
    return p[ids], keys[ids]


def _clumps(center, keys):
    # Stagger the shoots in curved wind rows. The low ends of each
    # clump grade into taller seed heads around its sheltered centre.
    phase = np.arctan2(-WIND[1], WIND[0])+.55*(cell_noise(keys, 5)-.5)
    along = np.column_stack((np.cos(phase), -np.sin(phase)))
    across = along[:, ::-1]*[-1., 1.]
    for i in range(TUFTS):
        along_jitter, spread, width, turn, height = (cell_noise(keys, 8+i*5+j) for j in range(5))
        t = (i+along_jitter)/TUFTS-.5
        bend = (spread-.5)*3.8+.72*np.sin(7.*t)
        p = center + along*(12.*t)[:, None] + across*bend[:, None]
        size = (1.01+.41*width)*(1.-1.13*t*t)
        yaw = phase+(turn-.5)*.8
        yield p, size, yaw, 1.05+.31*height


def dune_tufts(cover, height, sand, density, route, bumps, sea, levels=None, roads=None, *,
               occupied=(), ribbons=None, seed=68197):
    """Place only the upper sand colony, using the existing dry MoorGrass pair."""
    from island_dunes import separated_sites
    if not cover.beds:
        return
    anchors = _pockets(cover, height, sand, density, route, bumps, sea, seed)
    if anchors is None:
        return
    p, size, yaw, stretch = map(np.concatenate, zip(*_clumps(*anchors)))
    bed = near_ground(height, p, bumps, sea)
    grade = np.linalg.norm(surface_grade(height, p, bumps, sea), axis=1)
    # The dry MoorGrass pair fits a 1.4 m radius even after vertical
    # stretch. Sample the footprint on the slope, including its rim.
    radius = 1.4*size
    valid = (bed > sea+11.+radius) & (bed < sea+43.) & (grade > .22) & (grade < .69)
    valid &= (terrain_y(sand, p) > 150) & (terrain_y(density, p) < 24)
    valid &= route_clearance(*p.T, route) > 135.+radius
    angles = np.arange(8)*np.pi/4.
    rim = p[:, None]+radius[:, None, None]*np.column_stack((np.cos(angles), np.sin(angles)))
    rim = rim.reshape(-1, 2)
    valid &= cover.height_at(p) < bed-.08
    ground = near_ground(height, rim, bumps, sea)
    clear = (cover.height_at(rim) < ground-.08) & (ground > sea+10.)
    clear &= (terrain_y(sand, rim) > 140) & (terrain_y(density, rim) < 30)
    valid &= clear.reshape(len(p), -1).all(axis=1)
    obstacles = {"coast", "shelf", "shingle", "pavement", "beachblock", "rockfall", "roadrock",
                 "moraine", "tor", "crag", "buttress", "ridge", "erratic", "turfchip"}
    stones = np.array([(x, z, .68*w) for kind, x, _, z, _, w, _ in occupied if kind in obstacles])
    if len(stones):
        neighbors = cKDTree(stones[:, :2]).query_ball_point(p, radius+stones[:, 2].max())
        for i, ids in enumerate(neighbors):
            if ids:
                distance = np.linalg.norm(stones[ids, :2]-p[i], axis=1)
                valid[i] &= np.all(distance > radius[i]+stones[ids, 2])
    if levels is not None:
        ij = np.floor((p+20000.)*(len(levels)/40000.)).astype(int)
        x, z = np.clip(ij[:, :, None]+[-1, 0, 1], 0, len(levels)-1).transpose(1, 0, 2)
        level = levels[z[:, :, None], x[:, None, :]].max(axis=(1, 2))
        valid &= bed > level*(5120./65535.) - 512. + 2. + radius
    if ribbons is not None:
        from island_waters import water_at
        valid &= bed > water_at(ribbons, p, sea) + 2. + radius
    if roads is not None:
        valid &= roads.query(p, 32.)[0] > 4.+radius
    ids = np.flatnonzero(valid)
    ids = ids[separated_sites(p[ids], size[ids], .66)]
    # A rejected group should not leave one isolated plant behind.
    patch = ids % len(anchors[0])
    counts = np.bincount(patch)
    for k in ids[counts[patch] >= 3]:
        yield ("dunetuft", float(p[k, 0]), float(bed[k]), float(p[k, 1]),
               float(yaw[k]), float(size[k]), float(stretch[k]))
