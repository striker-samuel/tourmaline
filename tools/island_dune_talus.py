# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Discontinuous fans of volcanic blocks at the foot of the coastal dunes."""

import numpy as np
from scipy.spatial import cKDTree

from island_population import cell_noise, near_ground, route_clearance, spaced_sites, surface_grade
from island_skirts import terrain_y


MAX_FANS = 60
PIECES = 10


def _openings(cover, height, sand, density, route, bumps, sea, seed):
    # Gather exposed faces of the actual combined headlands. A patch
    # buried below the terrain cannot have supplied any fallen blocks.
    pitch = 3.25
    cells = cover.cells(pitch, 48.)
    grid = cells*pitch
    ground = near_ground(height, grid, bumps, sea)
    exposed = (cover.height_at(grid) > ground+4.) & (ground > sea+2.)
    if not exposed.any():
        return None
    wall = cKDTree(grid[exposed])
    cells = cells[(ground > sea+2.) & (ground < sea+32.) & ~exposed]
    if not len(cells):
        return None
    ix, iz = cells.astype("u4").T
    keys = ix*np.uint32(0x9e3779b9) ^ iz*np.uint32(0x85ebca6b) ^ np.uint32(seed)
    jitter = np.column_stack((cell_noise(keys, 1), cell_noise(keys, 2)))
    p = pitch*(cells+.76*(jitter-.5))
    bed = near_ground(height, p, bumps, sea)
    gap, face = wall.query(p)
    take = ((gap > 4.) & (gap < 48.) & (bed > sea+4.5) & (bed < sea+29.) &
            (cover.height_at(p) < bed) & (terrain_y(sand, p) > 140) &
            (terrain_y(density, p) < 24) & (route_clearance(*p.T, route) > 140.))
    if not take.any():
        return None
    p, keys, bed, gap = p[take], keys[take], bed[take], gap[take]
    toward = (wall.data[face[take]]-p)/gap[:, None]
    slope = surface_grade(height, p, bumps, sea)
    grade = np.linalg.norm(slope, axis=1)
    up = slope/np.maximum(grade[:, None], .01)
    # Prefer changes in grade where debris comes to rest. On the lee
    # side blown sand buries it. Use the same wind axis as the dunes.
    feed = np.sum(toward*up, axis=1)
    breakover = near_ground(height, p+7.*up, bumps, sea) - bed - 7.*grade
    use = (grade > .16) & (grade < .74) & (feed > -.45) & (toward @ [.94, -.34] > .12)
    weight = (cell_noise(keys, 3) + .21*feed - .008*gap +
              .21*np.clip(breakover, -.7, 1.))
    ids = spaced_sites(p, use, weight, keys, 8.)
    if not len(ids):
        return None
    order = ids[np.argsort(-weight[ids], kind="stable")[:MAX_FANS]]
    return p[order], keys[order], up[order], gap[order]


def _fan(origin, keys, up, gap):
    # Length and handedness vary per fall. Large blocks catch next to
    # one another, smaller chunks travel further and spread downhill.
    across = up[:, ::-1]*[1., -1.]
    hand = np.where(cell_noise(keys, 5) > .5, 1., -1.)
    span = 2.62 + 2.13*cell_noise(keys, 6)**1.37 + .25*(1.-gap/48.)
    bearing = np.arctan2(*up.T)
    for i in range(PIECES):
        lane = 30 + 6*i
        roll, run, drift, twist, lift, chance = (cell_noise(keys, lane+j) for j in range(6))
        if i == 0:
            length, q = span, origin
        elif i == 1:
            length = span*(.48+.25*roll)
            q = origin + across*((.56+.31*drift)*span*hand)[:, None] - up*((.52*run-.14)*span)[:, None]
        else:
            f = (i-2+run)/(PIECES-2)
            length = .60+(span-.60)*(.49-.36*f)*(.29+.71*roll)
            distance = span*(.39+1.12*f)
            sideways = span*(.31*hand + (drift-.5)*(1.32+1.42*f))
            q = origin - up*distance[:, None] + across*sideways[:, None]
        yaw = bearing + (twist-.5)*(.96+.52*i)
        stretch = 1.14+.43*lift if i < 2 else .96+.26*lift
        yield q, length, yaw, stretch, chance >= .026*i


def _clearance(p, size, occupied):
    """Preserve existing boulders and driftwood, including adjoining deposits."""
    obstacles = {"coast", "shelf", "shingle", "wrack", "pavement", "beachblock", "rockfall", "roadrock"}
    blocks = np.array([(x, z, w) for kind, x, _, z, _, w, _ in occupied if kind in obstacles])
    valid = np.ones(len(p), bool)
    if len(blocks):
        neighbors = cKDTree(blocks[:, :2]).query_ball_point(p, .50*(size+blocks[:, 2].max()))
        for i, ids in enumerate(neighbors):
            if ids:
                distance = np.linalg.norm(blocks[ids, :2]-p[i], axis=1)
                valid[i] = np.all(distance > .50*(size[i]+blocks[ids, 2]))
    return valid


def dune_talus(cover, height, sand, density, route, bumps, sea, levels=None, roads=None, *,
               occupied=(), ribbons=None, seed=6721):
    """Emit beachblock rows for the existing scale-matched volcanic scan palette."""
    from island_dunes import separated_sites
    if not cover.beds:
        return
    anchors = _openings(cover, height, sand, density, route, bumps, sea, seed)
    if anchors is None:
        return
    p, size, yaw, stretch, keep = map(np.concatenate, zip(*_fan(*anchors)))
    bed = near_ground(height, p, bumps, sea)
    grade = np.linalg.norm(surface_grade(height, p, bumps, sea), axis=1)
    keep &= (bed > sea+3.0+.36*size) & (bed < sea+30.) & (grade > .10) & (grade < .79)
    keep &= (terrain_y(sand, p) >= 122) & (terrain_y(density, p) < 24)
    keep &= route_clearance(*p.T, route) > 135.+size
    keep &= np.abs(p).max(axis=1) < 19990.
    keep &= cover.height_at(p) < bed
    keep &= _clearance(p, size, occupied)
    if levels is not None:
        # Take the highest of the surrounding water texels. Linear
        # filtering against the dry sentinel underestimates a river bank.
        ij = np.floor((p+20000.)*(len(levels)/40000.)).astype(int)
        x, z = np.clip(ij[:, :, None]+[-1, 0, 1], 0, len(levels)-1).transpose(1, 0, 2)
        level = levels[z[:, :, None], x[:, None, :]].max(axis=(1, 2))
        keep &= bed > level*(5120./65535.) - 512. + 2. + size
    if ribbons is not None:
        from island_waters import water_at
        keep &= bed > water_at(ribbons, p, sea) + 2. + .36*size
    if roads is not None:
        keep &= roads.query(p, 32.)[0] > 3.+size
    groups = keep.reshape(PIECES, -1)
    groups[1:] &= groups[0]
    ids = np.flatnonzero(keep)
    for k in ids[separated_sites(p[ids], size[ids], .73)]:
        yield "beachblock", p[k, 0], bed[k], p[k, 1], yaw[k], size[k], stretch[k]
