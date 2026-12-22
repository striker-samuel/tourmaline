# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Small windfalls for the near conifer prototypes, in local metres."""
import math

import numpy as np


_UP = np.array([0., 1., 0.])


def _radial(angle):
    return np.array([math.cos(angle), 0., math.sin(angle)])


def _body(tree, pivot, spine, rings):
    """Close the sections with a single vertex at each tip.

    Sections are a pair of offsets (up, across) around the spine. The
    cross sections stay parallel even where a little branch kinks.
    """
    count, sides = rings.shape[:2]
    axis = spine[-1] - spine[0]
    axis /= np.linalg.norm(axis)
    across = np.cross(axis, _UP)
    across /= np.linalg.norm(across)
    up = np.cross(across, axis)
    skin = spine[1:-1, None, :] + rings @ np.stack((up, across))
    vertices = np.vstack((spine[0], skin.reshape(-1, 3), spine[-1]))
    row = np.arange(1, count*sides + 1).reshape(count, sides)
    nxt = np.roll(row, -1, axis=1)
    a, b = row[:-1].ravel(), nxt[:-1].ravel()
    faces = np.vstack((np.column_stack((np.zeros(sides, int), nxt[0], row[0])),
                       np.column_stack((a, b, a+sides)),
                       np.column_stack((b, b+sides, a+sides)),
                       np.column_stack((row[-1], nxt[-1], np.full(sides, len(vertices)-1)))))

    # Keep the little scale faces crisp. Project each face into the brown
    # half of the opaque bark tile at the same pitch as a broken branch.
    p = vertices[faces]
    edge = p[:, 1] - p[:, 0]
    normal = np.cross(edge, p[:, 2] - p[:, 0])
    normal /= np.linalg.norm(normal, axis=1, keepdims=True)
    edge /= np.linalg.norm(edge, axis=1, keepdims=True)
    basis = np.stack((edge, np.cross(normal, edge)), axis=2)
    uv = (p - p[:, :1]) @ basis * [.49 / 2.1, 1. / 2.1]
    offset = np.mod(p[:, :1, ::2] * [4.1, 5.3], 1.)
    uv += [.05, .08] + offset * [.39, .84]
    tree.emit(p.reshape(-1, 3), np.repeat(normal, 3, axis=0), uv.reshape(-1, 2),
              np.arange(p.size//3), 0, 0.)
    # placement_instanced.vert.hlsl uses RG for the common contact point
    # of this rigid piece and BA to distinguish it from a swaying shoot.
    color = tree.parts[-1][3]
    color[:, :2] = np.rint((pivot[::2]+4.)*(255./8.))/255.
    color[:, 2:] = np.array([29., 128.])/255.


def _cone(tree, pivot, angle, length):
    # A staggered scallop on each section breaks both the silhouette and
    # the lighting. Recess alternate scales into the closed seed core.
    t = np.array([0., .13, .31, .49, .67, .84, 1.])
    spine = pivot + length*((t[:, None]-.5)*_radial(angle) + (.16-.08*t[:, None])*_UP)
    i = np.arange(10)
    a = (i + .5*np.arange(5)[:, None]) * (math.tau/10)
    profile = np.array([.81, 1., .96, .79, .55])[:, None]
    r = length*.244*profile*np.where(i % 2, .70, 1.)
    _body(tree, pivot, spine, np.stack((r*np.cos(a), r*np.sin(a)), axis=2))


def _round(tree, pivot, spine, radii, sides):
    t = np.arange(sides) * (math.tau/sides)
    rings = np.asarray(radii)[:, None, None] * np.column_stack((np.cos(t), np.sin(t)))
    _body(tree, pivot, spine, rings)


def _twig(tree, pivot, angle, length, rand):
    # Part-bury the broken end. Both forks use the parent's contact point
    # so a change of ground slope cannot pull a fork off its stem.
    direction = _radial(angle)
    side = _radial(angle + math.pi/2)
    t = np.array([-.50, -.48, -.25, -.04, .20, .43, .50])
    spine = pivot + length*t[:, None]*direction
    spine += np.array([0., 0., .013, .002, -.012, -.01, -.006])[:, None]*side
    spine += np.array([-.011, -.009, .008, .015, .009, .004, .003])[:, None]*_UP
    _round(tree, pivot, spine, [.010, .009, .008, .006, .004], 4)
    for j, sign in ((2, 1), (4, -1)):
        arm = _radial(angle + sign*rand(.55, 1.25)) * length*rand(.21, .46)
        t = np.array([0., .06, .48, .85, 1.])
        fork = spine[j] + t[:, None]*arm + (t*(.074-.061*t))[:, None]*_UP
        _round(tree, pivot, fork, [.005, .004, .002], 3)


def add_litter(tree, phase):
    """Put broken sprays and loose cones in pockets outside the root flare."""
    if tree.reduced or tree.kind not in ("pine", "fir"):
        return
    # Never advance the seed used to reproduce the crown in the next LOD.
    rand = np.random.default_rng(round(1.e6*phase) & 0xffffffff).uniform
    mature = tree.radius > .2
    for i in range(3 if mature else 1):
        # Favor the flank of the root drift. Cones roll a little farther
        # than the sprays that snag at the base.
        wind = phase - .4 + 2.4*i + rand(-.23, .23)
        outward = _radial(wind)
        side = _radial(wind + math.pi/2)
        pocket = outward * (1.6*tree.radius + rand(1.05, 1.46))
        angle = wind + rand(-1.3, 1.3)
        _twig(tree, pocket-.26*side, angle, rand(.28, .43), rand)
        # A pair beside the biggest fall, a lone cone in a second pocket.
        if mature and i < 2:
            for j in range(2-i):
                p = pocket + (.12+.29*j)*side + (.59+.12*j)*outward
                _cone(tree, p, angle + rand(-1.9, 1.9), rand(.084, .132))
        for _ in range(6):
            p = pocket + rand(-.40, .46)*side + rand(-.22, .23)*outward
            tip = rand(.018, .041)*_radial(angle+rand(-1.7, 1.7))
            _round(tree, p, np.stack((p-tip, p+.002*_UP, p+tip)), [.0021], 3)
