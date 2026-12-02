#!/usr/bin/env python3
# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Generate a minimal masked (alpha-tested) meshlet fixture.

A grid of leaf quads (so the meshlet pass has enough triangles to cook),
each textured by a leaf alpha mask (alpha-tested, raster class 2).
"""
import json
import os
import struct
import sys

from PIL import Image, ImageDraw

OUT_DIR = sys.argv[1] if len(sys.argv) > 1 else "content/models/masked_test"
GRID = 6  # GRID x GRID quads -> 6*6*2 = 72 triangles (several meshlets)


def make_leaf_png(path, size=128):
    img = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    d.ellipse([size * 0.10, size * 0.30, size * 0.50, size * 0.70],
              fill=(40, 160, 40, 255))
    d.ellipse([size * 0.50, size * 0.30, size * 0.90, size * 0.70],
              fill=(60, 180, 60, 255))
    d.ellipse([size * 0.05, size * 0.55, size * 0.45, size * 0.95],
              fill=(0, 0, 0, 0))
    img.save(path)


def build_geometry(grid):
    positions = []
    normals = []
    uvs = []
    indices = []
    for y in range(grid + 1):
        for x in range(grid + 1):
            px = (x / grid) * 2.0 - 1.0
            py = (y / grid) * 2.0 - 1.0
            positions.append((px, py, 0.0))
            normals.append((0.0, 0.0, 1.0))
            uvs.append((x / grid, y / grid))
    for y in range(grid):
        for x in range(grid):
            i0 = y * (grid + 1) + x
            i1 = y * (grid + 1) + x + 1
            i2 = (y + 1) * (grid + 1) + x + 1
            i3 = (y + 1) * (grid + 1) + x
            indices += [i0, i1, i2, i0, i2, i3]
    return positions, normals, uvs, indices


def make_gltf(out_dir, bin_name="masked_test.bin", img_uri="leaf.png"):
    positions, normals, uvs, indices = build_geometry(GRID)
    pos_bytes = b"".join(struct.pack("<3f", *p) for p in positions)
    nrm_bytes = b"".join(struct.pack("<3f", *n) for n in normals)
    uv_bytes = b"".join(struct.pack("<2f", *uv) for uv in uvs)
    idx_bytes = b"".join(struct.pack("<H", i) for i in indices)

    with open(os.path.join(out_dir, bin_name), "wb") as f:
        f.write(idx_bytes)
        f.write(pos_bytes)
        f.write(nrm_bytes)
        f.write(uv_bytes)

    gltf = {
        "asset": {"version": "2.0", "generator": "fixture"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [{"mesh": 0, "name": "masked_quads"}],
        "meshes": [{
            "primitives": [{
                "attributes": {"POSITION": 1, "NORMAL": 2, "TEXCOORD_0": 3},
                "indices": 0,
                "material": 0,
                "mode": 4,
            }],
            "name": "masked_quads",
        }],
        "materials": [{
            "name": "masked_leaf",
            "pbrMetallicRoughness": {
                "baseColorTexture": {"index": 0},
                "metallicFactor": 0.0,
                "roughnessFactor": 0.6,
            },
            "alphaMode": "MASK",
            "alphaCutoff": 0.5,
            "doubleSided": True,
        }],
        "textures": [{"source": 0}],
        "images": [{"uri": img_uri}],
        "accessors": [
            {"bufferView": 0, "componentType": 5123, "count": len(indices),
             "type": "SCALAR", "min": [0], "max": [len(positions) - 1]},
            {"bufferView": 1, "componentType": 5126, "count": len(positions),
             "type": "VEC3", "min": [-1, -1, 0], "max": [1, 1, 0]},
            {"bufferView": 2, "componentType": 5126, "count": len(normals),
             "type": "VEC3"},
            {"bufferView": 3, "componentType": 5126, "count": len(uvs),
             "type": "VEC2"},
        ],
        "bufferViews": [
            {"buffer": 0, "byteOffset": 0, "byteLength": len(idx_bytes),
             "target": 34963},
            {"buffer": 0, "byteOffset": len(idx_bytes), "byteLength": len(pos_bytes),
             "target": 34962},
            {"buffer": 0, "byteOffset": len(idx_bytes) + len(pos_bytes),
             "byteLength": len(nrm_bytes), "target": 34962},
            {"buffer": 0, "byteOffset": len(idx_bytes) + len(pos_bytes) + len(nrm_bytes),
             "byteLength": len(uv_bytes), "target": 34962},
        ],
        "buffers": [{
            "uri": bin_name,
            "byteLength": len(idx_bytes) + len(pos_bytes) + len(nrm_bytes) + len(uv_bytes),
        }],
    }
    with open(os.path.join(out_dir, "masked_test.gltf"), "w") as f:
        json.dump(gltf, f, indent=2)


if __name__ == "__main__":
    os.makedirs(OUT_DIR, exist_ok=True)
    make_leaf_png(os.path.join(OUT_DIR, "leaf.png"))
    make_gltf(OUT_DIR)
    print(f"wrote fixture to {OUT_DIR} (GRID={GRID}, tris={GRID * GRID * 2})")
