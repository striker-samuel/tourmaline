"""Offline terrain contacts for larger scanned outcrops in the island demo."""
from collections import defaultdict

import cv2
import numpy as np
from scipy.ndimage import map_coordinates


def terrain_y(height, xz):
    pixels = (xz[..., ::-1] + 20000) * (len(height)/40000) - .5
    return map_coordinates(height, np.moveaxis(pixels, -1, 0), order=1, mode="nearest")


def footprint(vertices, indices, *, grade=(0., 0.), level=None):
    """Sample the buried section of a prototype, ignoring summit overhangs."""
    pos = vertices[:, :3].astype(float)
    if level is None:
        level = .39 * pos[:, 1].max()
    # Intersect against a sloping bed in the prototype's local frame.
    # Shearing just Y leaves the XZ contour unchanged.
    pos[:, 1] -= pos[:, ::2] @ grade
    return intersection(pos, indices, pos[:, 1] - level)


def intersection(pos, indices, distance):
    """Cut only triangles crossing the signed terrain surface."""
    faces = indices.reshape(-1, 3)
    above = distance[faces] > 0.
    crossing = faces[above.any(axis=1) & ~above.all(axis=1)]
    other = np.roll(crossing, 1, axis=1)
    cuts = (distance[crossing] > 0.) != (distance[other] > 0.)
    a, b = crossing[cuts], other[cuts]
    if len(a) < 3:
        return None
    t = distance[a] / (distance[a] - distance[b])
    section = (pos[a] + (pos[b]-pos[a])*t[:, None])[:, ::2]
    hull = cv2.convexHull(section.astype("f"))[:, 0, :]
    if len(hull) < 3 or cv2.contourArea(hull) < .008:
        return None
    # Resample by arc length. Even very long cliff bases get intermediate
    # height samples. Keep the final point implicit so the seam is welded.
    path = np.vstack([hull, hull[0]])
    distances = np.r_[0., np.linalg.norm(np.diff(path, axis=0), axis=1).cumsum()]
    steps = np.arange(16) * distances[-1] / 16
    return np.column_stack([np.interp(steps, distances, v) for v in path.T])


MIN_FOOTPRINT_METRES = 12.


def make_skirt(height, section, origin, angle, scale, *, sample=None):
    """Join a partially buried footprint to an irregular, sunken outer lip."""
    # Measure the actual contact section, not the height or the longest
    # axis of the source model. Pebbles and narrow spires need no apron.
    if section is None or np.ptp(section, axis=0).max()*scale < MIN_FOOTPRINT_METRES:
        return None
    c, s = np.cos(angle), np.sin(angle)
    xz = origin + (section @ np.array([[c, -s], [s, c]])) * scale
    center = xz.mean(axis=0)
    # Long cliff edges can span multiple terrain samples. Split only
    # these segments so the contact follows local dips without bridging.
    edge = np.roll(xz, -1, axis=0) - xz
    divisions = np.maximum(1, np.ceil(np.linalg.norm(edge, axis=1)/6.).astype(int))
    if divisions.max() > 1:
        ids = np.repeat(np.arange(len(xz)), divisions)
        start = divisions.cumsum() - divisions
        fraction = (np.arange(len(ids)) - start[ids]) / divisions[ids]
        xz = xz[ids] + edge[ids] * fraction[:, None]
    radial = xz - center
    # A radial offset can run almost parallel to a thin outcrop. The
    # outer ring then becomes a vertical wall with stretched planar UVs.
    # Bisect the two outward normals instead, including at the seam.
    edge = np.roll(xz, -1, axis=0) - xz
    edge /= np.maximum(1.e-6, np.linalg.norm(edge, axis=1, keepdims=True))
    direction = (edge + np.roll(edge, 1, axis=0))[:, ::-1] * [1., -1.]
    direction /= np.maximum(1.e-6, np.linalg.norm(direction, axis=1, keepdims=True))
    if (radial*direction).sum() < 0:
        direction *= -1.
    width = np.clip(scale*.085, .4, 2.2)
    width = width * (1 + .26*np.sin(xz[:, 0]*.91 + xz[:, 1]*1.47))
    rim = xz + width[:, None]*direction
    # Inset uniformly to keep the contour convex, but never span a dip
    # wider than a terrain cell under a long, narrow overhang.
    inset = min(.39, 5.2 / np.linalg.norm(radial, axis=1).max())
    rings = np.stack((xz - inset*radial, xz, rim))
    y = terrain_y(height, rings) if sample is None else sample(rings).reshape(3,-1)
    # The inner edge stays inside the rock, lifting the apron on the
    # downhill side. The outer edge must penetrate the actual terrain.
    # The buried edge should follow the local slope. The cliff centre
    # can be tens of metres higher, especially under an overhang.
    fall = np.clip(y[1] - y[0], 0, .6*width)
    y[0] += np.minimum(1.05, .31*width + .66*fall)
    # Keep the exposed lip low even where the centre of a 100 m cliff
    # sits many metres above this part of the footprint.
    y[1] += np.minimum(.64, .11*width + .13*fall)
    y[2] -= .21 + .21*width
    pos = np.stack((rings[:, :, 0], y, rings[:, :, 1]), axis=-1).reshape(-1, 3)
    n = len(xz)
    a = np.arange(2*n)
    b = a - a % n + (a+1) % n
    faces = np.column_stack((a,b,a+n,b,b+n,a+n)).reshape(-1, 3)
    tri = pos[faces]
    normals = np.cross(tri[:, 1]-tri[:, 0], tri[:, 2]-tri[:, 0])
    normals[normals[:, 1] < 0] *= -1
    norm = np.zeros_like(pos)
    for k in range(3):
        np.add.at(norm, faces[:, k], normals)
    norm /= np.maximum(1.e-8, np.linalg.norm(norm, axis=1, keepdims=True))
    return unwrap_rings(pos, norm, faces)


def unwrap_rings(pos, normals, faces):
    """Wrap one continuous texture strip around the contact, in metres."""
    ring = pos.reshape(3, -1, 3)
    n = ring.shape[1]
    # Sample arc length on the centre ring. An integer repeat count closes
    # the seam without a short, stretched segment at the end.
    steps = np.linalg.norm(np.roll(ring[1], -1, axis=0) - ring[1], axis=1)
    arc = np.r_[0., steps.cumsum()]
    repeats = max(1, round(arc[-1]/3.7))
    u = arc[:-1] * (repeats/arc[-1])
    v = np.linalg.norm(ring - ring[1], axis=-1) / 3.7
    v[0] *= -1.
    uv = np.stack((np.broadcast_to(u, v.shape), v), axis=-1).reshape(-1, 2)
    seam = np.arange(3)*n
    close = faces.copy()
    ends = np.any(faces % n == n-1, axis=1)
    cut = ends[:, None] & (faces % n == 0)
    close[cut] = len(pos) + faces[cut]//n
    return (np.vstack((pos, pos[seam])), np.vstack((normals, normals[seam])),
            np.vstack((uv, uv[seam]+[repeats,0.])), close)


def placed_section(pos, indices, origin, angle, size, stretch, sample, *, rotation=None):
    """Expose the intersection separately for meshes with a built-in buried edge."""
    x, y, z = origin
    if rotation is not None:
        # Slope-aligned instances carry the entire orientation in
        # their quaternion, including yaw. Apply scale before tilting.
        from scipy.spatial.transform import Rotation
        pos = Rotation.from_quat(rotation).apply(pos * [1., stretch, 1.])
        angle, stretch = 0., 1.
    c, s = np.cos(angle), np.sin(angle)
    transform = np.array([[c, -s], [s, c]])
    xz = (pos[:, ::2] @ transform) * size + [x, z]
    # Cut at the actual placed elevation. The same prototype may be
    # stretched vertically, rotated or perched on a different grade.
    distance = y + pos[:, 1] * (size * stretch) - sample(xz)
    section = intersection(pos, indices, distance)
    return section, angle, transform


class RockSkirts:
    """Combine contacts in local coordinates by world tile for culling."""
    def __init__(self):
        self.tiles = defaultdict(list)

    def add(self, height, shape, origin, angle, size, stretch, sample, *, rotation=None):
        if shape is None or size < MIN_FOOTPRINT_METRES:
            return
        pos, indices = shape
        x, _, z = origin
        section, angle, transform = placed_section(pos, indices, origin, angle, size, stretch,
                                                   sample, rotation=rotation)
        skirt = make_skirt(height, section, (x, z), angle, size, sample=sample)
        if skirt is not None:
            tile = tuple(np.floor((np.array([x, z])+20000)/1000).astype(int))
            self.tiles[tile].append(skirt)
            # The dense ring has extra samples at long edges. Return
            # the original equal-arc cut for stable rockfall positions.
            return section @ transform * size + [x, z]

    def emit(self, model, material):
        for (i, j), group in sorted(self.tiles.items()):
            positions, normals, uvs, faces = zip(*group)
            pos = np.vstack(positions)
            anchor = pos.mean(axis=0)
            offsets = np.cumsum([0]+[len(v) for v in positions[:-1]])
            ids = np.vstack([f+k for f, k in zip(faces, offsets)])
            name = f"Contact_{i:02}_{j:02}"
            mesh = model.mesh(name, material, pos-anchor, np.vstack(normals),
                              np.vstack(uvs), ids, instanced=True)
            model.instance(mesh, name, anchor)
            yield mesh
