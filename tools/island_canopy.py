"""Mask the island canopy against the final, transformed rock surfaces.

Trees still spawn on the GPU. Only lower the existing placement channel at
blocked candidates. Keep the ecotope palette, ground response and asset
collections intact, including in the shade of large overhangs.
"""
import subprocess

import cv2
import numpy as np
from scipy.spatial import cKDTree
from scipy.spatial.transform import Rotation

from nvforest_scene import png

# These match forest_descent.paint and its kilometre-wide placement tiles.
TILE = 1000
MIN_RISE = .25  # Ignore low stones and ledges at the base of a trunk.
SIDE = 256
FACES_PER_GROUP = 32
DENSITY_EPSILON = .08  # Measured in 8-bit density steps.
ROCKS = frozenset("""headland crag coast shingle shelf talus ridge pavement beachblock
    rockfall buttress tor erratic rime moraine rapid bank spill ledge cobble roadrock
    roadwall lakeblock frostledge shoal rib spall""".split())


def taps(points, resolution):
    """Four donors of the full-resolution, texel-centred placement mask."""
    uv = (points.astype(float) + 20000) * (resolution / 40000) - .5
    cells = np.floor(uv).astype(np.int32)[:, None] + np.array(
        [[0, 0], [1, 0], [0, 1], [1, 1]], dtype=np.int32)
    weights = np.prod(1. - np.abs(cells - uv[:, None]), axis=2)
    return cells.clip(0, resolution-1), weights


def lower_density(density, points, rolls):
    """Reduce the strongest donor first to limit thinning outside the rock."""
    cells, weights = taps(points, len(density))
    for ix, w, roll in zip(cells, weights, rolls):
        x, z = ix.T
        # CanopyAccept compares floor(255*density) against the random
        # draw. Leave a small margin for floating-point interpolation.
        limit = np.floor(255.*float(roll)) + (1.-DENSITY_EPSILON)
        for k in np.argsort(-w, kind='stable'):
            excess = density[z, x] @ w - limit
            if excess <= 0:
                break
            if w[k] > 0:
                old = int(density[z[k], x[k]])
                density[z[k], x[k]] = max(0, old - int(np.ceil(excess / w[k])))


class RockGroups:
    """Share local bounds over many instances of the same high-poly scan."""
    def __init__(self, vertices, indices):
        faces = indices.reshape(-1, 3)
        v = vertices[faces]
        order = cKDTree(v.mean(axis=1), leafsize=FACES_PER_GROUP).indices
        # The last group repeats only a triangle already in the mesh.
        order = np.pad(order, (0, -len(order) % FACES_PER_GROUP), mode="edge")
        self.faces = faces[order].reshape(-1, FACES_PER_GROUP, 3)
        points = vertices[self.faces].reshape(-1, FACES_PER_GROUP*3, 3)
        lo, hi = points.min(axis=1), points.max(axis=1)
        self.mid, self.ext = .5*(lo+hi), .5*(hi-lo)
        self.vertices = vertices

    def covers(self, p, y, tr, matrix):
        # Project each group into XZ. Only transform the few triangles
        # whose group contains a candidate. Retain the exact face test.
        centres = self.mid @ matrix[::2].T + tr[::2]
        ext = self.ext @ np.abs(matrix[::2]).T + .0001
        x0, z0 = (centres-ext).T
        x1, z1 = (centres+ext).T
        hits = [np.flatnonzero((x0 <= x) & (x1 >= x) & (z0 <= z) & (z1 >= z)) for x, z in p]
        ip = np.repeat(np.arange(len(p)), [len(h)*FACES_PER_GROUP for h in hits])
        if not len(ip):
            return np.zeros(len(p), bool)
        index = self.faces[np.concatenate(hits)].reshape(-1, 3)
        v = self.vertices[index] @ matrix.T + tr
        return intersects(p, y, ip, v)


def intersects(points, ground, ip, v):
    # Use actual triangles so a gap between pillars stays open.
    blocked = np.zeros(len(points), bool)
    a, b, c = (v[:, :, ::2] - points[ip, None]).transpose(1, 0, 2)

    def det(u, v):
        return u[:, 0]*v[:, 1] - u[:, 1]*v[:, 0]

    w = np.column_stack((det(b, c), det(c, a), det(a, b)))
    area = w.sum(axis=1)
    inside = ((w.min(axis=1) >= -1e-10) | (w.max(axis=1) <= 1e-10)) & (abs(area) > 1e-10)
    y = (w[inside]*v[inside, :, 1]).sum(axis=1)/area[inside]
    i = ip[inside]
    blocked[i[y > ground[i] + MIN_RISE]] = True
    return blocked


class CanopyClearance:
    def __init__(self):
        self.shapes = {}
        self.nodes = []

    def add(self, node, shape):
        if shape is None or node["name"].partition("_")[0] not in ROCKS:
            return
        self.shapes[node["mesh"]] = shape
        # spray_materials may later point the exported node at a wet
        # material variant. Its geometry still belongs to this shape key.
        self.nodes.append(node.copy())

    def blocked(self, tools, density, sample):
        if not self.nodes:
            return np.empty((0, 3))
        # The importer applies the same local scale then quaternion. Use
        # transformed bounds for candidate discovery and triangles for the cut.
        bounds = {k: (v.min(axis=0), v.max(axis=0)) for k, (v, _) in self.shapes.items()}
        lo, hi = np.array([bounds[n["mesh"]] for n in self.nodes]).transpose(1, 0, 2)
        scale = np.array([n["scale"] for n in self.nodes])
        pos = np.array([n["translation"] for n in self.nodes])
        r = Rotation.from_quat([n["rotation"] for n in self.nodes])
        centre = pos + r.apply(.5*(lo+hi)*scale)
        ext = np.einsum("ijk,ik->ij", abs(r.as_matrix()), .5*(hi-lo)*abs(scale))
        # Small padding includes jitter landing exactly at cell boundaries.
        box = np.column_stack([(centre-ext)[:, ::2]-.01, (centre+ext)[:, ::2]+.01])
        req = "".join("%.4f %.4f %.4f %.4f\n" % tuple(b) for b in box)
        binary = subprocess.run([tools / "CanopyCandidates", "--tile-size", str(TILE)],
                                input=req.encode("ascii"), stdout=subprocess.PIPE, check=True).stdout
        rows = np.frombuffer(binary, "<f4").reshape(-1, 3)
        active = []
        for i in range(0, len(rows), 100000):
            batch = rows[i:i+100000]
            cells, w = taps(batch[:, :2], len(density))
            d = (density[cells[:, :, 1], cells[:, :, 0]]*w).sum(axis=1)
            active.append(batch[(d > 0) & (np.floor(d+DENSITY_EPSILON) > batch[:, 2]*255.)])
        if not any(len(a) for a in active):
            return np.empty((0, 3))
        candidates = np.concatenate(active)
        points = candidates[:, :2].astype(float)
        ground = sample(points)
        tree = cKDTree(points)
        remove = np.zeros(len(points), bool)
        groups = {}
        for k, node in enumerate(self.nodes):
            idx = np.array(tree.query_ball_point(centre[k, ::2], np.linalg.norm(ext[k, ::2])), int)
            if not len(idx):
                continue
            inside = np.all(abs(points[idx]-centre[k, ::2]) <= ext[k, ::2], axis=1)
            idx = idx[inside & ~remove[idx] & (ground[idx]+MIN_RISE < centre[k, 1]+ext[k, 1])]
            if not len(idx):
                continue
            key = node['mesh']
            if key not in groups:
                v, tri = self.shapes[key]
                groups[key] = RockGroups(v.astype(float), tri)
            matrix = r[k].as_matrix()*scale[k]
            remove[idx] = groups[key].covers(points[idx], ground[idx], pos[k], matrix)
        return candidates[remove]


def apply(terrain, density, blocked):
    """Write only touched tiles and only their placement channel."""
    if not len(blocked):
        return 0
    adjusted = density.copy()
    lower_density(adjusted, blocked[:, :2], blocked[:, 2])
    count = 0
    for j in range(len(density)//SIDE):
        for i in range(len(density)//SIDE):
            s = np.s_[j*SIDE:(j+1)*SIDE, i*SIDE:(i+1)*SIDE]
            if np.array_equal(adjusted[s], density[s]):
                continue
            path = terrain / f"m_{i:02}_{j:02}.png"
            image = cv2.imread(str(path), cv2.IMREAD_UNCHANGED)
            if image is not None and np.array_equal(image[:, :, 1], adjusted[s]):
                continue
            if image is None or not np.array_equal(image[:, :, 1], density[s]):
                raise ValueError(f"Placement mask differs from the original paint at {path}")
            image[:, :, 1] = adjusted[s]
            png(path, image)
            count += 1
    return count
