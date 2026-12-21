# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Project NVIDIA SpeedTreeRaw geometry into textured, layered plant LODs.

The XML uses Z up. Keep X and Y in the original horizontal plane until
scene assembly. Each view retains three depth slices for nearby foliage.
This is an offline converter, independent of the NV ray tracing sample.
"""

import math
import xml.etree.ElementTree as ET

import cv2
import numpy as np
from numba import njit


@njit(cache=True)
def raster(xyz, uv, indices, transforms, tex, axis, low, high, color, depth):
    h, w = color.shape[1:3]
    scale = (w - 4) / (high[axis] - low[axis])
    rise = (h - 4) / (high[2] - low[2])
    cross = 1 - axis
    extent = max(0.001, high[cross] - low[cross])
    projected = np.empty_like(xyz)
    for m in transforms:
        for i in range(len(xyz)):
            for j in range(3):
                projected[i, j] = (
                    m[j, 3]
                    + m[j, 0] * xyz[i, 0]
                    + m[j, 1] * xyz[i, 1]
                    + m[j, 2] * xyz[i, 2]
                )
            projected[i, axis] = 2 + (projected[i, axis] - low[axis]) * scale
            projected[i, 2] = 2 + (high[2] - projected[i, 2]) * rise
        for tri in indices:
            a, b, c = tri
            x, y = projected[a, axis], projected[a, 2]
            bx, by = projected[b, axis], projected[b, 2]
            cx, cy = projected[c, axis], projected[c, 2]
            det = (bx - x) * (cy - y) - (by - y) * (cx - x)
            if abs(det) < 1.0e-7:
                continue
            for iy in range(
                max(0, math.ceil(min(y, by, cy))), min(h, 1 + int(max(y, by, cy)))
            ):
                for ix in range(
                    max(0, math.ceil(min(x, bx, cx))), min(w, 1 + int(max(x, bx, cx)))
                ):
                    beta = ((ix - x) * (cy - y) - (iy - y) * (cx - x)) / det
                    gamma = ((iy - y) * (bx - x) - (ix - x) * (by - y)) / det
                    alpha = 1.0 - beta - gamma
                    if min(alpha, beta, gamma) < 0:
                        continue
                    d = (
                        alpha * projected[a, cross]
                        + beta * projected[b, cross]
                        + gamma * projected[c, cross]
                    )
                    layer = min(
                        len(color) - 1,
                        max(0, int((d - low[cross]) * len(color) / extent)),
                    )
                    if d < depth[layer, iy, ix]:
                        continue
                    u = alpha * uv[a, 0] + beta * uv[b, 0] + gamma * uv[c, 0]
                    v = alpha * uv[a, 1] + beta * uv[b, 1] + gamma * uv[c, 1]
                    col = tex[
                        int(((1 - v) % 1) * tex.shape[0]) % tex.shape[0],
                        int((u % 1) * tex.shape[1]) % tex.shape[1],
                    ]
                    if col[3] < 128:
                        continue
                    depth[layer, iy, ix] = d
                    # Darken recessed foliage to preserve canopy depth on flat cards.
                    ao = 0.66 + 0.34 * (d - low[cross]) / extent
                    for k in range(3):
                        color[layer, iy, ix, k] = int(col[k] * ao)
                    color[layer, iy, ix, 3] = 255


def values(node, tags):
    columns = [
        np.fromstring(node.findtext(tag), dtype=np.float32, sep=" ") for tag in tags
    ]
    return np.column_stack(columns)


def texture(folder, mat):
    maps = {m.get("Name"): folder / m.get("File") for m in mat}
    img = cv2.imread(str(maps["Color"]), cv2.IMREAD_UNCHANGED)
    if img is None:
        raise ValueError(maps["Color"])
    if max(img.shape) > 2048:
        img = cv2.resize(img, (2048, 2048), interpolation=cv2.INTER_AREA)
    rgba = img if img.shape[2] == 4 else cv2.cvtColor(img, cv2.COLOR_BGR2BGRA)
    if "Opacity" in maps and maps["Opacity"].is_file():
        mask = cv2.imread(str(maps["Opacity"]), cv2.IMREAD_GRAYSCALE)
        rgba[:, :, 3] = cv2.resize(mask, img.shape[1::-1])
    return rgba


def meshes(tree):
    """Expand branch object corner UVs but instance repeated twig templates."""
    from scipy.spatial.transform import Rotation

    refs = {}
    for batch in tree.iter("LeafReferences"):
        p = values(batch, "XYZ")
        xyz = values(batch, ["RotAxisX", "RotAxisY", "RotAxisZ"])
        theta = np.deg2rad(values(batch, ["RotAngle"]))
        rot = Rotation.from_rotvec(
            theta * xyz / np.maximum(np.linalg.norm(xyz, axis=1, keepdims=True), 1.0e-8)
        ).as_matrix()
        rot *= values(batch, ["Scale"])[:, :, None]
        for i, key in enumerate(values(batch, ["MeshID"]).ravel()):
            refs.setdefault(int(key), []).append(np.column_stack((rot[i], p[i])))
    identity = np.eye(4, dtype="f")[:3][None].copy()
    for obj in tree.iter("Object"):
        if obj.find("Points") is None:
            continue
        p = values(obj.find("Points"), "XYZ")
        uv = values(obj.find("Vertices"), ["TexcoordU", "TexcoordV"])
        for tri in obj.findall("Triangles"):
            pi = np.fromstring(tri.findtext("PointIndices"), dtype="i", sep=" ")
            vi = np.fromstring(tri.findtext("VertexIndices"), dtype="i", sep=" ")
            if len(vi) == 0:
                continue
            yield (
                int(tri.get("Material")),
                p[pi],
                uv[vi],
                np.arange(len(vi), dtype="i").reshape(-1, 3),
                identity,
            )
    for mesh in tree.iter("Mesh"):
        key = int(mesh.get("ID"))
        if key not in refs:
            continue
        lod = mesh.find("LOD")
        v = lod.find("Vertices")
        uv = values(v, ["TexcoordU", "TexcoordV"])
        idx = np.fromstring(
            lod.findtext("TriangleIndices"), dtype="i", sep=" "
        ).reshape(-1, 3)
        yield (
            int(mesh.get("Material")),
            values(v, "XYZ"),
            uv,
            idx,
            np.asarray(refs[key], dtype="f"),
        )


def bake(path, output, size=640):
    tree = ET.parse(path)
    materials = {
        int(m.get("ID")): texture(path.parent, m) for m in tree.iter("Material")
    }
    draws = list(meshes(tree))
    lo, hi = np.full(3, np.inf), np.full(3, -np.inf)
    for _, pos, _, idx, matrices in draws:
        corners = np.array(np.meshgrid(*zip(pos.min(0), pos.max(0)))).reshape(3, 8)
        hull = matrices[:, :, :3] @ corners + matrices[:, :, 3:4]
        lo = np.minimum(lo, hull.min((0, 2)))
        hi = np.maximum(hi, hull.max((0, 2)))
    if not np.all(np.isfinite(hi)) or np.any(hi <= lo):
        raise ValueError(f"No plant volume in {path}")
    images = []
    for axis in (0, 1):
        color = np.zeros((3, size, size, 4), dtype="u1")
        depth = np.full(color.shape[:-1], -np.inf, dtype="f")
        for mat, xyz, uv, idx, transforms in draws:
            raster(xyz, uv, idx, transforms, materials[mat], axis, lo, hi, color, depth)
        images.append(color)
    np.savez_compressed(output, bounds=np.stack((lo, hi)), images=images)
    print(
        path.stem,
        np.round(hi - lo, 2),
        "triangles",
        sum(len(t) * len(m) for _, _, _, t, m in draws),
        flush=True,
    )


def bake_all(root, target):
    target.mkdir(exist_ok=True, parents=True)
    for path in sorted((root / "biome").glob("**/*.xml")):
        output = target / (path.stem + ".npz")
        if not output.exists():
            bake(path, output)
