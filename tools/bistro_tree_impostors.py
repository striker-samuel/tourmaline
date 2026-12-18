#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build a separate Bistro glTF with static, alpha-tested tree impostors.

Each leaf triangle contributes to just one of twelve depth slices. Orthogonal
stacks retain parallax and top views without camera-facing geometry or special
shadow and motion shaders. Keep the original asset for close inspection.
Requires NumPy, Pillow and KTX-Software (ktx and toktx).
"""
import argparse
import copy
import json
from pathlib import Path
import shutil
import subprocess
import tempfile

import numpy as np
from PIL import Image, ImageFilter

LEAVES = {"italian_cypress_leaves_diff.ktx2", "leaves_a_diff.ktx2", "leaves_b_diff.ktx2"}
LAYERS = 4
GUTTER = 4


def local_file(root, uri):
    if Path(uri).anchor or ".." in Path(uri).parts:
        raise ValueError(f"Expected a relative model URI, got {uri}")
    path = (root / uri).resolve()
    if not path.is_relative_to(root) or not path.is_file():
        raise ValueError(f"Expected a local Bistro asset under {root}, got {uri}")
    return path


def read_array(doc, buffers, index):
    a = doc["accessors"][index]
    view = doc["bufferViews"][a["bufferView"]]
    dtype = np.dtype({5121: "u1", 5123: "<u2", 5125: "<u4", 5126: "<f4"}[a["componentType"]])
    width = {"SCALAR": 1, "VEC2": 2, "VEC3": 3}[a["type"]]
    offset = view.get("byteOffset", 0) + a.get("byteOffset", 0)
    stride = view.get("byteStride", width * dtype.itemsize)
    if "sparse" in a or a.get("normalized") or stride < width * dtype.itemsize:
        raise ValueError("Unsupported Bistro accessor")
    return np.ndarray((a["count"], width), dtype, buffers[view["buffer"]], offset,
                      strides=(stride, dtype.itemsize))


def project(tri, uv, texture, size):
    """Rasterize texel centers in bounded batches. Preserve holes in leaf masks."""
    cells = np.zeros((LAYERS, size, size, 4), dtype=np.uint8)
    interior = size - 2 * GUTTER
    xy = tri[:, :, :2] * interior + GUTTER - 0.5
    layers = np.clip((tri[:, :, 2].mean(axis=1) * LAYERS).astype(int), 0, LAYERS - 1)
    lo, hi = np.ceil(xy.min(axis=1)).astype(int), np.floor(xy.max(axis=1)).astype(int)
    width, height = (hi - lo + 1).T
    ends = np.cumsum(width * height)
    starts = ends - width * height
    for start in range(0, int(ends[-1]) if len(ends) else 0, 262144):
        offsets = np.arange(start, min(start + 262144, ends[-1]))
        ids = np.searchsorted(ends, offsets, side="right")
        row, col = np.divmod(offsets - starts[ids], width[ids])
        x, y = lo[ids, 0] + col, lo[ids, 1] + row
        a, b, c = xy[ids].transpose(1, 0, 2)
        dx, dy = x - a[:, 0], y - a[:, 1]
        bx, by = (b - a).T
        cx, cy = (c - a).T
        area = bx * cy - by * cx
        with np.errstate(divide="ignore", invalid="ignore"):
            u = (dx * cy - dy * cx) / area
            v = (dy * bx - dx * by) / area
            keep = (u >= 0) & (v >= 0) & (u + v <= 1)
        ids, u, v = ids[keep], u[keep, None], v[keep, None]
        coords = uv[ids, 0] * (1 - u - v) + uv[ids, 1] * u + uv[ids, 2] * v
        dims = texture.shape[1::-1]
        tx, ty = (np.floor(coords * dims).astype(int) % dims).T
        rgba = texture[ty, tx]
        hit = rgba[:, 3] >= 128
        # Repeated destinations use the last visible sample in source
        # triangle order. Select it explicitly for deterministic writes.
        slots = (layers[ids[hit]] * size + y[keep][hit]) * size + x[keep][hit]
        dest, last = np.unique(slots[::-1], return_index=True)
        cells.reshape(-1, 4)[dest] = rgba[hit][::-1][last]
    return cells


def bake(positions, texcoords, indices, texture, size):
    """Return a masked card mesh in the original local coordinate frame."""
    low, high = positions.min(axis=0), positions.max(axis=0)
    extent = high - low
    if np.any(extent <= 0) or not np.isfinite(positions).all() or not np.isfinite(texcoords).all():
        raise ValueError("Tree bounds must have three nonzero finite dimensions")
    triangles = indices.reshape(-1, 3)
    p = (positions[triangles] - low) / extent
    uv = texcoords[triangles]
    # Classify in model space. Normalizing the tall cypress into a cube
    # first assigns too many leaves to conspicuous horizontal shelves.
    edges = positions[triangles[:, 1:]] - positions[triangles[:, :1]]
    normal = np.cross(edges[:, 0], edges[:, 1])
    axis = np.abs(normal).argmax(axis=1)
    atlas = np.zeros((4 * size, 4 * size, 4), dtype=np.uint8)
    points, normals, coords, faces = [], [], [], []
    for depth in range(3):
        x, y = (depth + 1) % 3, (depth + 2) % 3
        mask = axis == depth
        projected = p[mask][:, :, [x, y, depth]]
        layers = project(projected, uv[mask], texture, size)
        centers = projected.mean(axis=1)
        slices = np.clip((centers[:, 2] * LAYERS).astype(int), 0, LAYERS - 1)
        for layer, tile in enumerate(layers):
            rows, cols = np.nonzero(tile[:, :, 3])
            if not len(rows):
                continue
            origin = np.array([layer, depth]) * size
            atlas[origin[1]:origin[1] + size, origin[0]:origin[0] + size] = tile
            # Fit a shallow relief mesh within the slice. Local averages
            # follow the branches at the crown, where a flat plane stands
            # out in silhouette. Projection along the slice axis stays exact.
            samples = centers[slices == layer]
            z = samples[:, 2]
            start = np.array([cols.min(), rows.min()])
            end = np.array([cols.max(), rows.max()]) + 1
            base = len(points)
            for j in range(5):
                for i in range(5):
                    pixel = start + (end - start) * np.array([i, j]) / 4
                    pos = np.zeros(3)
                    pos[[x, y]] = (pixel - GUTTER) / (size - 2 * GUTTER)
                    distance2 = np.square(samples[:, :2] - pos[[x, y]]).sum(axis=1)
                    weights = np.square(1.0 / (0.004 + distance2))
                    pos[depth] = np.dot(weights, z) / weights.sum()
                    points.append(low + extent * pos)
                    n = pos - 0.5
                    normals.append(n / max(np.linalg.norm(n), 1e-8))
                    coords.append((origin + pixel) / (size * 4))
                    if i < 4 and j < 4:
                        # Skip empty patches before alpha test. Keep a
                        # gutter around the visible texels for filtered mips.
                        x0, y0 = np.floor(pixel).astype(int) - GUTTER
                        x1, y1 = np.ceil(pixel + (end - start) / 4).astype(int) + GUTTER
                        if not np.any(tile[y0:y1, x0:x1, 3]):
                            continue
                        q = base + j * 5 + i
                        faces.extend([q, q + 1, q + 6, q, q + 6, q + 5])
    if not faces:
        raise ValueError("No foliage survived the alpha test")
    # Dilate RGB only so filtered cutout boundaries keep their leaf color.
    image = Image.fromarray(atlas)
    expanded = image.filter(ImageFilter.MaxFilter(5))
    expanded.paste(image, mask=image.getchannel("A"))
    expanded.putalpha(image.getchannel("A"))
    return points, normals, coords, faces, expanded


def append_array(doc, data, array, kind):
    indices = kind == "SCALAR"
    values = np.asarray(array, dtype="<u2" if indices else "<f4")
    data.extend(bytes(-len(data) % 4))
    view = dict(buffer=len(doc["buffers"]), byteOffset=len(data), byteLength=values.nbytes,
                target=34963 if indices else 34962)
    accessor = dict(bufferView=len(doc["bufferViews"]), componentType=5123 if indices else 5126,
                    type=kind, count=len(values))
    if kind == "VEC3":
        accessor.update(min=values.min(axis=0).tolist(), max=values.max(axis=0).tolist())
    doc["bufferViews"].append(view)
    doc["accessors"].append(accessor)
    data.extend(values.tobytes())
    return len(doc["accessors"]) - 1


def build(source, dest, size):
    root = source.resolve().parent
    if size not in (128, 256, 512):
        raise ValueError("Choose 128, 256 or 512 pixels per tile")
    if dest.exists() or dest.resolve().is_relative_to(root):
        raise ValueError("Choose a fresh output directory outside the source model")
    dest.parent.mkdir(exist_ok=True, parents=True)
    doc = json.loads(source.read_bytes())
    buffers = [local_file(root, b["uri"]).read_bytes() for b in doc["buffers"]]
    data = bytearray()
    outputs = {}
    seen = set()
    with tempfile.TemporaryDirectory(dir=dest.parent) as temp:
        stage = Path(temp) / "model"
        stage.mkdir()
        for mesh in doc["meshes"]:
            for prim in mesh["primitives"]:
                mat = doc["materials"][prim["material"]]
                if mat.get("alphaMode") != "MASK":
                    continue
                spec = mat.get("extensions", {}).get("KHR_materials_pbrSpecularGlossiness", {})
                if "diffuseTexture" not in spec:
                    continue
                tex = doc["textures"][spec["diffuseTexture"]["index"]]
                uri = doc["images"][tex["source"]]["uri"]
                name = Path(uri).name.lower()
                if name not in LEAVES:
                    continue
                if name in seen or prim.get("mode", 4) != 4 or mat.get("alphaCutoff", 0.5) != 0.5:
                    raise ValueError(f"Unexpected Bistro foliage layout for {name}")
                seen.add(name)
                png = stage / (name + ".png")
                subprocess.run(["ktx", "extract", "--transcode", "rgba8",
                                local_file(root, uri), png], check=True)
                with Image.open(png) as raw:
                    rgba = np.asarray(raw.convert("RGBA"))
                tags = prim["attributes"]
                points, normals, coords, faces, atlas = bake(
                    read_array(doc, buffers, tags["POSITION"]),
                    read_array(doc, buffers, tags["TEXCOORD_0"]),
                    read_array(doc, buffers, prim["indices"]), rgba, size)
                atlas.save(png)
                out = stage / "trees" / name
                out.parent.mkdir(exist_ok=True)
                subprocess.run(["toktx", "--t2", "--genmipmap", "--encode", "uastc",
                                "--assign_oetf", "srgb", out, png], check=True)
                png.unlink()
                proxy = copy.deepcopy(mat)
                proxy.pop("normalTexture", None)
                # A slightly wider cutout keeps small isolated leaves in
                # filtered mips after the original layers have been merged.
                proxy.update(doubleSided=True, alphaCutoff=0.42, name=mat["name"] + "_cards")
                proxy["extensions"]["KHR_materials_pbrSpecularGlossiness"]["diffuseTexture"] = {
                    "index": len(doc["textures"])}
                doc["textures"].append({"source": len(doc["images"])})
                doc["images"].append(dict(uri="trees/" + name, mimeType="image/ktx2"))
                prim["material"] = len(doc["materials"])
                doc["materials"].append(proxy)
                prim["attributes"] = {
                    "POSITION": append_array(doc, data, points, "VEC3"),
                    "NORMAL": append_array(doc, data, normals, "VEC3"),
                    "TEXCOORD_0": append_array(doc, data, coords, "VEC2")}
                prim["indices"] = append_array(doc, data, faces, "SCALAR")
                outputs[name] = len(faces) // 3
        if seen != LEAVES:
            raise ValueError(f"Missing Bistro foliage {sorted(LEAVES - seen)}")
        for b in doc["buffers"]:
            shutil.copyfile(local_file(root, b["uri"]), stage / b["uri"])
        for folder in ("objects", "textures"):
            if (root / folder).is_dir():
                shutil.copytree(root / folder, stage / folder)
        (stage / "cards.bin").write_bytes(data)
        doc["buffers"].append(dict(byteLength=len(data), uri="cards.bin"))
        (stage / source.name).write_text(json.dumps(doc, separators=(",", ":")), encoding="utf-8")
        stage.rename(dest)
    return outputs


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="Bistro static glTF with KTX2 textures")
    parser.add_argument("dest", type=Path, help="new directory for the alternate model")
    parser.add_argument("--size", type=int, choices=[128, 256, 512], default=512)
    args = parser.parse_args()
    print(json.dumps(build(args.source, args.dest, args.size), indent=2))
