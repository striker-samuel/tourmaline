# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Project trunk fissures and lichen onto the scanned root flare at cook time."""

import cv2
import numpy as np


def _fade(lo, hi, values):
    t = np.clip((values-lo)/(hi-lo), 0., 1.)
    return t*t*(3.-2.*t)


def _bytes(values):
    return np.rint(np.clip(values, 0., 255.)).astype("u1")


def finish_flare(tiles, xyz):
    """Finish the root tile in place after projecting the first trunk wrap.

    xyz is the existing UV-space position map, in breast-height radii.
    Use the same positions across island seams and carry them into gutters.
    Colour, normal and surface are the three BGRA canopy atlas images.
    """
    n = xyz.shape[0]
    if xyz.shape != (n, n, 3) or n < 4 or len(tiles) != 3 or any(
        t.ndim != 3 or t.shape[0] != 2*n or t.shape[1] < n or t.shape[2] != 4
        or t.dtype != np.uint8 for t in tiles
    ):
        raise ValueError("Expected a square position map and three BGRA canopy atlases")
    x, y, z = np.asarray(xyz, dtype="f").transpose(2, 0, 1)
    # Leave the buried skirt and existing trunk join alone.
    w = _fade(-1.6, -.35, y)*(1.-_fade(1.05, 2.85, y))
    use = (w > 0) & ((x != 0) | (z != 0))
    if not np.any(use):
        return

    # Extend the grooves radially as the flare spreads into the soil.
    # Wrap only the dark half of the strip. Its other half is birch.
    trunk = tiles[0][:n, :n//2, :3]
    u = np.arctan2(-x, -z) * ((n//2) / (2.*np.pi))
    v = (.70 + .14*(np.hypot(x, z)-1.) - .19*y)*n
    wood = cv2.cvtColor(trunk, cv2.COLOR_BGR2GRAY).astype("f")
    # Blur through the periodic join. The birch strip must never bleed in.
    wrap = cv2.copyMakeBorder(wood, 12, 12, 12, 12, cv2.BORDER_WRAP)
    raised = wood-cv2.GaussianBlur(wrap, (25, 25), 4.)[12:-12, 12:-12]
    detail = cv2.remap(raised, u, v, cv2.INTER_LINEAR, borderMode=cv2.BORDER_WRAP)
    tone = cv2.remap(wood, u, v, cv2.INTER_LINEAR, borderMode=cv2.BORDER_WRAP)
    furrow = _fade(4., 39., -detail)

    # Use the measured knots and moss as the low-frequency field. Leave
    # a muted olive at the very base and catch pale crust on raised bark.
    color, normal, surface = (m[n:, :n] for m in tiles)
    b, g, r = color[:, :, :3].astype("f").transpose(2, 0, 1)
    moss = _fade(12., 42., g-b)*(1.-_fade(15., 43., r-g))
    patch = .5+.17*np.sin(9.*x+7.*y)+.21*np.cos(16.*z-4.*y)+.12*np.sin(29.*x+30.*z)
    crust = _fade(.68, .94, patch + .003*(tone-90.) + .004*detail)*(1.-furrow)
    strength = (.56+.33*moss)*w
    value = np.clip(.53*g+.47*tone + .63*detail, 15., 180.)
    olive = .26*moss*(1.-_fade(.1, 1.02, y))
    tint = np.stack((.73-.23*olive, .84+.13*olive, 1.04-.16*olive), axis=2)
    bark = value[:, :, None]*tint
    bark += crust[:, :, None]*(np.array([146., 158., 146.], "f")-bark)*.84
    dst = color[:, :, :3]
    dst[use] = _bytes(dst[use] + strength[use, None]*(bark[use]-dst[use]))

    # The trunk's tangent frame differs from each root UV chart. Derive
    # a relief slope after reprojection. In the OpenGL map +Y points up.
    relief = (detail*.75 - 26.*furrow + 17.*crust)*w
    relief[~use] = 0.
    dx = cv2.Sobel(relief, cv2.CV_32F, 1, 0, scale=1./8.)
    dy = cv2.Sobel(relief, cv2.CV_32F, 0, 1, scale=1./8.)
    slope = np.clip(np.column_stack((dy[use], -dx[use]))*.018, -.58, .58)
    vec = normal[use, :3].astype("f")/127.5-1.
    vec[:, 1:] += w[use, None]*slope
    vec /= np.maximum(1.e-6, np.linalg.norm(vec, axis=1, keepdims=True))
    normal[use, :3] = _bytes((vec+1.)*127.5)
    # Keep bark opaque and non-transmissive. Only AO and roughness change.
    surface[use, 2] = _bytes(surface[use, 2]*(1.-.39*(w*furrow)[use]))
    surface[use, 1] = _bytes(surface[use, 1] + w[use]*(15.*crust[use]-9.*furrow[use]))
