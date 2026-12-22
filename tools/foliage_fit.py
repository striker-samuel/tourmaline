# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Fit folded plant cards to scanned alpha while retaining large triangles.

Each axis-aligned UV grid has one reusable cut pattern per aspect ratio.
Supporting lines enclose the complete mask, including disconnected leaves.
Clip each planar patch separately so no triangle bridges a crease.
"""
import math
from functools import lru_cache

import cv2
import numpy as np


def _area(p):
    return abs(sum(a[0]*b[1]-a[1]*b[0] for a, b in zip(p, p[1:]+p[:1]))) * .5


def _clip(poly, plane):
    nx, ny, limit = plane
    result = []
    a = poly[-1]
    da = a[0]*nx+a[1]*ny-limit
    for b in poly:
        db = b[0]*nx+b[1]*ny-limit
        if (da > 0) != (db > 0):
            t = da/(da-db)
            result.append((a[0]+t*(b[0]-a[0]), a[1]+t*(b[1]-a[1])))
        if db <= 0:
            result.append(b)
        a, da = b, db
    # A supporting line through an original corner emits it twice.
    return list(dict.fromkeys((round(x, 10), round(y, 10)) for x, y in result))


def _triangulate(poly, aspect, panel_area):
    """Maximise the worst triangle, balancing surface area and shape.
    A first-vertex fan tends to leave needles along clipped edges.
    """
    pts = [(u*aspect, v) for u, v in poly]

    @lru_cache(None)
    def split(i, j):
        if i+1 == j:
            return 1., ()
        best = (0., ())
        ax, ay = pts[i]
        bx, by = pts[j]
        for k in range(i+1, j):
            cx, cy = pts[k]
            twice = abs((bx-ax)*(cy-ay)-(by-ay)*(cx-ax))
            edges = ((bx-ax)**2+(by-ay)**2 + (cx-bx)**2+(cy-by)**2 +
                     (ax-cx)**2+(ay-cy)**2)
            # 1 for an equilateral triangle. Penalise fragments that
            # cover very little of their parent patch even if compact.
            quality = min(3.464101615*twice/max(edges, 1.e-16),
                          math.sqrt(2.*twice/(panel_area*aspect)))
            if quality <= best[0]:
                continue
            left, a = split(i, k)
            right, b = split(k, j)
            score = min(left, right, quality)
            if score > best[0]:
                best = (score, a+b+((i, k, j),))
        return best

    return split(0, len(poly)-1)


def _supports(alpha, lo, hi, padding):
    """Normalised half-planes of the pixel footprint in this card's UVs."""
    size = np.array(alpha.shape[::-1])
    origin, span = lo*size, (hi-lo)*size
    x0, y0 = np.maximum(0, np.floor(origin).astype(int)-1)
    x1, y1 = np.ceil(hi*size).astype(int)+1
    mask = alpha[y0:y1, x0:x1] >= 32
    rows = np.flatnonzero(mask.any(axis=1))
    if not len(rows):
        raise ValueError("Empty foliage card")
    # Only the two extreme texels per row can contribute to a support.
    left = mask.argmax(axis=1)[rows]
    right = mask.shape[1]-1-mask[:, ::-1].argmax(axis=1)[rows]
    xy = np.column_stack((np.r_[left, right], np.tile(rows, 2))) + (x0+.5, y0+.5)
    points = (xy-origin)/span
    directions = np.arange(32)*math.tau/32
    axes = np.stack((np.cos(directions), np.sin(directions)))
    # Include bilinear support and a gutter for filtered mips and UV packing.
    limits = (points @ axes).max(axis=0) + (padding+1.)*(abs(axes)/span[:, None]).sum(axis=0)
    planes = list(zip(axes[0].tolist(), axes[1].tolist(), limits.tolist()))
    # If a tight bound is too close to a fold, leave a little space
    # instead of keeping the full transparent side or making a sliver.
    return planes + [(x, y, d+extra) for x, y, d in planes[::8]
                     for extra in (.025, .05, .075, .10)]


def _pattern(uv, columns, aspect, planes, max_cuts, triangle_cost):
    lo, hi = uv.min(axis=0), uv.max(axis=0)
    local = (uv-lo)/(hi-lo)
    patches = []
    for i in range(len(uv)-columns):
        if i % columns == columns-1:
            continue
        ids = [i, i+1, i+1+columns, i+columns]
        poly = [tuple(row) for row in local[ids].tolist()]
        patches.append((ids, poly, _area(poly)))
    # Greedy support selection keeps each additional edge only when
    # it pays for itself and every affected patch remains well shaped.
    for _ in range(max_cuts):
        candidates = []
        for plane in planes:
            clipped = [(ids, _clip(p, plane), area) for ids, p, area in patches]
            saved = sum(_area(p) for _, p, _ in patches)-sum(_area(p) for _, p, _ in clipped)
            extra = sum(len(p) for _, p, _ in clipped)-sum(len(p) for _, p, _ in patches)
            # Tiny bevels are poor trades, especially on repeated leaf meshes.
            benefit = saved-triangle_cost*max(0, extra)
            if benefit > .006:
                candidates.append((benefit, clipped))
        for _, proposal in sorted(candidates, key=lambda x: -x[0]):
            if all(len(p) >= 3 and _triangulate(p, aspect, area)[0] >= .55
                   for _, p, area in proposal):
                patches = proposal
                break
        else:
            break

    weights, triangles, indices = [], [], {}
    for ids, p, area in patches:
        a, b, _, c = local[ids]
        face = []
        for point in p:
            if point not in indices:
                u, v = (point-a)/(b+c-2*a)
                w = np.zeros(len(uv))
                w[ids] = [(1-u)*(1-v), u*(1-v), u*v, (1-u)*v]
                indices[point] = len(weights)
                weights.append(w)
            face.append(indices[point])
        for tri in _triangulate(p, aspect, area)[1]:
            triangles.extend(face[i] for i in tri)
    return np.array(weights), np.array(triangles, dtype="u4").reshape(-1, 3)


def triangle_quality(p, f):
    """3D area and normalised shape quality for each output triangle."""
    a, b, c = np.asarray(p)[np.asarray(f).reshape(-1, 3)].transpose(1, 0, 2)
    twice = np.linalg.norm(np.cross(b-a, c-a), axis=1)
    edges = np.sum((b-a)**2+(c-b)**2+(a-c)**2, axis=1)
    return .5*twice, 2.*np.sqrt(3.)*twice/np.maximum(edges, 1.e-20)


class CardFitter:
    def __init__(self, alpha, padding=5):
        if alpha is None or alpha.ndim != 2 or alpha.dtype != np.uint8 or padding < 0:
            raise ValueError("Expected an 8-bit alpha plane and nonnegative padding")
        self.alpha = alpha
        self.padding = padding
        self.patterns = {}
        self.supports = {}
        self.stats = np.zeros(6)
        self.worst = 1.

    @classmethod
    def load(cls, folder):
        return cls(cv2.imread(str(folder / "Alpha.png"), cv2.IMREAD_GRAYSCALE))

    def fit(self, vertices, columns, *, flip=False, max_cuts=7, triangle_cost=.026):
        """Row-major position, normal, UV. Keep the original root and folds."""
        v = np.asarray(vertices, dtype=float)
        if (v.ndim != 2 or v.shape[1] < 8 or columns < 2 or len(v) < 2*columns or
                len(v) % columns or not np.isfinite(v).all()):
            raise ValueError("Expected finite rows of position, normal and UV")
        uv = v[:, 6:8]
        rect = uv.reshape(-1, columns, 2)
        lo, hi = uv.min(axis=0), uv.max(axis=0)
        def monotone(values):
            step = np.diff(values)
            return np.all(step < 0) or np.all(step > 0)

        if (np.any(lo < 0) or np.any(hi > 1) or np.any(hi <= lo) or
                not monotone(rect[0, :, 0]) or not monotone(rect[:, 0, 1]) or
                np.any(rect[:, :, 0] != rect[:1, :, 0]) or np.any(rect[:, :, 1] != rect[:, :1, 1])):
            raise ValueError("Expected a rectangular foliage UV grid")
        x = np.linalg.norm(v[columns-1, :3]-v[0, :3])
        y = np.linalg.norm(v[-columns, :3]-v[0, :3])
        aspect = max(.125, round(8*x/max(y, 1.e-6))/8)
        key = (columns, uv.tobytes(), aspect, max_cuts, triangle_cost)
        if key not in self.patterns:
            bounds = (*lo, *hi)
            if bounds not in self.supports:
                self.supports[bounds] = _supports(self.alpha, lo, hi, self.padding)
            self.patterns[key] = _pattern(uv, columns, aspect, self.supports[bounds], max_cuts, triangle_cost)
        w, f = self.patterns[key]
        fitted = w @ v
        areas, quality = triangle_quality(fitted[:, :3], f)
        start = np.arange(len(uv)).reshape(-1, columns)[:-1, :-1].ravel()
        original = start[:, None]+[0, 1, columns, 1, columns+1, columns]
        before, base_quality = triangle_quality(v[:, :3], original)
        # Severe foreshortening of a bent patch can defeat the UV test.
        # Keep the original grid if the fit would produce 3D slivers.
        fallback = quality.min() < min(.52, base_quality.min()) or areas.min() < .12*before.min()
        if fallback:
            fitted, f, areas, quality = v.copy(), original.reshape(-1, 3), before, base_quality
        fitted[:, 3:6] /= np.maximum(1.e-10, np.linalg.norm(fitted[:, 3:6], axis=1, keepdims=True))
        self.worst = min(self.worst, float(quality.min()))
        self.stats += (before.sum(), areas.sum(), before.size, areas.size, 1, int(fallback))
        return fitted, (f[:, ::-1] if flip else f).ravel()

    def report(self, label):
        before, after, a, b, count, fallback = self.stats
        if count:
            print(f"{label}: {count:.0f} cards, surface {before:.2f} -> {after:.2f} m2 "
                  f"({100*(1-after/before):.1f}% saved), {a:.0f} -> {b:.0f} triangles, "
                  f"min shape {self.worst:.3f}, {fallback:.0f} quality fallbacks")
