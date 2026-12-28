# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Bake Y-up point clouds or triangle soups into reusable asset-local density grids."""
from dataclasses import dataclass
from pathlib import Path
import struct
import tempfile

import numpy as np
from scipy import ndimage
from scipy.spatial import cKDTree

MAX_CELLS = 8_000_000
MAX_SAMPLES = 32_000_000


def _points(p):
    p = np.asarray(p, dtype=float)
    if p.ndim != 2 or p.shape[1] != 3 or not len(p) or not np.isfinite(p).all():
        raise ValueError("Expected finite nonempty XYZ positions")
    return p


def _unit(a):
    length = np.linalg.norm(a, axis=1, keepdims=True)
    if np.any(length < 1.e-10):
        raise ValueError("Zero normal")
    return a / length


@dataclass
class Surface:
    vertices: np.ndarray
    faces: np.ndarray
    normals: np.ndarray

    def transfer(self, positions, original=None, blend=1.):
        """Interpolate four nearby hull normals even deep inside a flat density plateau."""
        p = _points(positions)
        if not 0 <= blend <= 1:
            raise ValueError("Normal blend must be in [0,1]")
        d, i = cKDTree(self.vertices).query(p, k=4)
        weight = (np.maximum(d[:, :1], 1.e-12) / np.maximum(d, 1.e-12))**2
        n = np.einsum("ij,ijk->ik", weight, self.normals[i])
        weak = np.linalg.norm(n, axis=1) < 1.e-6
        n[weak] = self.normals[i[weak, 0]]
        n = _unit(n)
        if original is None:
            return n
        old = _unit(_points(original))
        if old.shape != p.shape:
            raise ValueError("One normal per position required")
        # A thin card can be equally near both sides. Preserve authored
        # orientation on the wrong side instead of flipping the terminator.
        n = np.where((n*old).sum(axis=1, keepdims=True) < 0, old, n)
        return _unit(old + blend*(n-old))

    def write_obj(self, path):
        with Path(path).open("w", encoding="utf-8") as out:
            np.savetxt(out, self.vertices, fmt="v %.10g %.10g %.10g")
            np.savetxt(out, self.normals, fmt="vn %.9g %.9g %.9g")
            np.savetxt(out, np.repeat(self.faces+1, 2, axis=1), fmt="f %d//%d %d//%d %d//%d")


@dataclass
class Field:
    origin: np.ndarray
    pitch: float
    density: np.ndarray
    level: float = .5

    def __post_init__(self):
        self.origin = np.asarray(self.origin, dtype=float)
        self.density = np.asarray(self.density, dtype=np.float32)
        a = self.density
        if (self.origin.shape != (3,) or not np.isfinite(self.origin).all()
                or not np.isfinite(self.pitch) or self.pitch <= 0
                or a.ndim != 3 or min(a.shape) < 3 or a.size > MAX_CELLS
                or not 0 < self.level < 1 or not 0 <= a.min() <= a.max() <= 1):
            raise ValueError("Invalid density grid")

    def save(self, path):
        np.savez_compressed(path, version=1, origin=self.origin, pitch=self.pitch,
                            density=self.density, level=self.level)

    @classmethod
    def load(cls, path):
        with np.load(path, allow_pickle=False) as data:
            if data["version"].item() != 1:
                raise ValueError("Unsupported isosurface version")
            return cls(data["origin"], data["pitch"].item(), data["density"], data["level"].item())

    def sample(self, positions):
        ijk = (_points(positions)-self.origin)/self.pitch
        return ndimage.map_coordinates(self.density, ijk.T, order=1, mode="constant", cval=0.)

    def stamp(self, source, offset=(0, 0, 0), yaw=0., scale=1., subtract=False):
        """Compose into this fixed grid, clipping at its bounds. Yaw is in radians."""
        t = np.asarray(offset, dtype=float)
        if (t.shape != (3,) or not np.isfinite(t).all() or not np.isfinite(yaw)
                or not np.isfinite(scale) or scale <= 0 or self.level != source.level
                or np.shares_memory(self.density, source.density)):
            raise ValueError("Need distinct fields, matching levels and a finite positive transform")
        c, s = np.cos(yaw), np.sin(yaw)
        rot = np.array([[c, 0, s], [0, 1, 0], [-s, 0, c]])
        matrix = rot.T / (scale*source.pitch)
        bias = matrix @ (self.origin-t) - source.origin/source.pitch
        a = ndimage.affine_transform(source.density, matrix*self.pitch, offset=bias,
                                     output_shape=self.density.shape, order=1)
        if subtract:
            # Reflect around the actual iso level. Empty exterior must be a no-op.
            cut = np.interp(a, [0., self.level, 1.], [1., self.level, 0.])
            np.minimum(self.density, cut, out=self.density)
        else:
            np.maximum(self.density, a, out=self.density)

    def surface(self):
        from skimage.measure import marching_cubes
        a = self.density
        if a.max() <= self.level:
            raise ValueError("Empty isosurface, reduce pitch or level")
        if any(np.any(np.take(a, [0, -1], axis=k) >= self.level) for k in range(3)):
            raise ValueError("Clipped isosurface, enlarge the destination grid")
        # XYZ storage, high density inside. Lewiner emits outward vertex
        # normals but needs ascent for right-handed OBJ triangle winding.
        v, f, n, _ = marching_cubes(a, self.level, gradient_direction="ascent",
                                    allow_degenerate=False)
        return Surface(self.origin + v.astype(float)*self.pitch, f, _unit(n))

    def columns(self):
        """One local X,Z,bottom,top,radius stamp per occupied column."""
        mask = self.density >= self.level
        x, z = np.where(mask.any(axis=1))
        lines = mask[x, :, z]
        bottom = lines.argmax(axis=1) - .5
        top = mask.shape[1] - .5 - lines[:, ::-1].argmax(axis=1)
        ox, oy, oz = self.origin
        return np.column_stack((ox+x*self.pitch, oz+z*self.pitch,
                                oy+bottom*self.pitch, oy+top*self.pitch,
                                np.full(len(x), self.pitch/np.sqrt(2))))

    def write_stamps(self, path):
        with Path(path).open("w", encoding="utf-8") as out:
            np.savetxt(out, self.columns(), fmt="{%.9ef, %.9ef, %.9ef, %.9ef, %.9ef},")


def write_crowns(path, fields):
    """Publish one bounded, URI-keyed library for the offline editor hull bake."""
    if not 1 <= len(fields) <= 4096:
        raise ValueError("Expected 1..4096 canopy meshes")
    body = bytearray(struct.pack("<I", len(fields)))
    for uri, field in sorted(fields.items()):
        name = uri.encode("utf-8")
        columns = np.asarray(field.columns(), dtype="<f4")
        if (not 1 <= len(name) <= 4096 or b"\0" in name or not 1 <= len(columns) <= 65536
                or columns.shape != (len(columns), 5) or not np.isfinite(columns).all()
                or np.any(columns[:, 4] <= 0) or np.any(columns[:, 2] >= columns[:, 3])
                or np.abs(columns[:, 2:4]).max() > 1024
                or np.max(np.hypot(*columns[:, :2].T) + columns[:, 4]) > 256):
            raise ValueError(f"Invalid crown samples for {uri}")
        body.extend(struct.pack("<II", len(name), len(columns)))
        body.extend(name)
        body.extend(columns.tobytes())
        if len(body) + 12 > 16 << 20:
            raise ValueError("Crown library exceeds 16 MiB")
    checksum = 2166136261
    for byte in body:
        checksum = ((checksum ^ byte) * 16777619) & 0xffffffff
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=path.parent) as tmp:
        staged = Path(tmp) / "crowns.tmp"
        staged.write_bytes(struct.pack("<4sII", b"TCRN", 1, checksum) + body)
        staged.replace(path)


def _rasterize(grid, points, faces, uv, alpha):
    # Half-cell barycentric lattice on each triangle. Group similar sizes
    # and bound each batch so a single long face can't inflate every card.
    tris = points[faces]
    edges = np.roll(tris, -1, axis=1)-tris
    steps = np.ceil(2*np.linalg.norm(edges, axis=2).max(axis=1)).astype(int)
    steps[np.linalg.norm(np.cross(edges[:, 0], edges[:, 1]), axis=1) < 1.e-10] = 0
    if np.sum((steps+1)*(steps+2)//2) > MAX_SAMPLES:
        raise ValueError("Triangle sample budget exceeded, use a coarser pitch")
    for count in np.unique(steps[steps > 0]):
        ids = np.flatnonzero(steps == count)
        i, j = np.triu_indices(count+1)
        weights = np.column_stack((i, j-i, count-j))/count
        batch = max(1, 131072//len(weights))
        for start in range(0, len(ids), batch):
            group = ids[start:start+batch]
            p = (weights @ tris[group]).reshape(-1, 3)
            if alpha is not None:
                st = (weights @ uv[faces[group]]).reshape(-1, 2)
                size = np.array(alpha.shape[::-1])
                u, v = (st.clip(0, 1)*size).astype(int).clip(0, size-1).T
                p = p[alpha[v, u] >= 32]
            grid[tuple(np.rint(p).astype(int).T)] = True


def bake(positions, faces=None, *, pitch=None, resolution=48, radius=2., smooth=1.,
         level=.5, fill=True, uv=None, alpha=None):
    """Union occupied samples, expand in voxel units, optionally fill, then low-pass."""
    points = _points(positions)
    if not (4 <= resolution <= 512 and 0 <= radius <= 32 and 0 <= smooth <= 16
            and 0 < level < 1):
        raise ValueError("Invalid resolution, radius, smoothing or level")
    extent = np.ptp(points, axis=0)
    if pitch is None:
        pitch = extent.max()/resolution
    if not np.isfinite(pitch) or pitch <= 0 or extent.max()/pitch > 1024:
        raise ValueError("Choose a finite positive pitch (at most 1024 cells per axis)")
    pad = int(np.ceil(radius+4*smooth))+2
    shape = np.ceil(extent/pitch).astype(int)+2*pad+1
    if np.prod(shape) > MAX_CELLS:
        raise ValueError("Grid budget exceeded, use a coarser pitch")
    origin = points.min(axis=0)-pad*pitch
    local = (points-origin)/pitch
    grid = np.zeros(shape, dtype=bool)
    if alpha is not None:
        uv = np.asarray(uv, dtype=float)
        if (faces is None or uv.shape != (len(points), 2) or not np.isfinite(uv).all()
                or alpha.ndim != 2 or not alpha.size or alpha.dtype != np.uint8):
            raise ValueError("Need indexed UVs and an 8-bit alpha plane")
    if faces is None:
        grid[tuple(np.rint(local).astype(int).T)] = True
    else:
        f = np.asarray(faces)
        if (f.ndim != 2 or f.shape[1] != 3 or not f.size or f.dtype.kind not in "iu"
                or f.min() < 0 or f.max() >= len(points)):
            raise ValueError("Invalid triangle indices")
        _rasterize(grid, local, f, uv, alpha)
    if not grid.any():
        raise ValueError("No covered samples")
    if radius:
        grid = ndimage.distance_transform_edt(~grid) <= radius
    if fill:
        grid = ndimage.binary_fill_holes(grid)
    density = ndimage.gaussian_filter(grid.astype(np.float32), smooth)
    return Field(origin, pitch, density, level)
