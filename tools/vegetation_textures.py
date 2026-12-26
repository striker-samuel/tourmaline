# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Build a cutout texture set from independent images or a projected leaf atlas.

All arrays use OpenCV's BGR(A) byte order. The base is sRGB with linear
coverage. Normals and packed surface channels are linear. Process one
tile at a time so edge padding never borrows a different plant's colour.
"""

import argparse
from pathlib import Path

import cv2
import numpy as np


def reduce_cutout_color(bgr, opacity, size):
    """Reduce one sRGB scan with a separate opacity map before atlas packing.

    The source often has bright dilation colours in empty texels. Filter
    with linear opacity weights and preserve straight colour for the GPU.
    The caller owns the coverage map and the material cutoff.
    """
    if (bgr is None or opacity is None or bgr.ndim != 3 or bgr.shape[2] != 3 or
            opacity.shape != bgr.shape[:2] or bgr.dtype != np.uint8 or opacity.dtype != np.uint8):
        raise ValueError("Expected matching 8-bit colour and opacity scans")
    if not (0 < size[0] <= bgr.shape[1] and 0 < size[1] <= bgr.shape[0]):
        raise ValueError("Invalid reduced size")
    lut = np.arange(256, dtype="f") / 255.
    lut = np.where(lut <= .04045, lut / 12.92, ((lut + .055) / 1.055) ** 2.4)
    weights = opacity.astype("f") / 255.
    def area(x):
        return cv2.resize(x, size, interpolation=cv2.INTER_AREA)
    a = area(weights)
    # Pad the one-texel bilinear footprint inside this cell only.
    def pad(x):
        return np.where(a > 0, x, cv2.blur(x, (3, 3)))
    divisor = np.maximum(1.e-10, pad(a))
    out = np.empty((size[1], size[0], 3), "u1")
    for channel in range(3):
        energy = cv2.LUT(bgr[:, :, channel], lut) * weights
        x = pad(area(energy)) / divisor
        encoded = np.where(x <= .0031308, x * 12.92, 1.055 * x ** (1 / 2.4) - .055)
        out[:, :, channel] = np.rint(255 * encoded).clip(0, 255).astype("u1")
    return out


def cook_cutouts(model_path, tools, grids, *, min_cells=None):
    """Cook generated MASK base maps with one independent histogram per sprite.

    Generated forest glTF has one image per map, with a PNG alongside each
    cooked cutout. Leave artist textures, packed data and normals alone.
    """
    import json
    import subprocess

    doc = json.loads(model_path.read_text(encoding="utf-8"))
    done = {}
    for material in doc["materials"]:
        if material.get("alphaMode") != "MASK":
            continue
        name = material["name"]
        if name not in grids:
            continue
        tex = material["pbrMetallicRoughness"]["baseColorTexture"]["index"]
        image = doc["images"][doc["textures"][tex]["source"]]
        src = model_path.parent / f"{name}.png"
        dst = src.with_suffix(".coverage.ktx2")
        if src.parent != model_path.parent or image["uri"] not in (src.name, dst.name):
            raise ValueError(f"Unexpected cutout source for {name}")
        cutoff = material.get("alphaCutoff", .5)
        if name in done and done[name] != cutoff:
            raise ValueError(f"Conflicting cutoffs for {name}")
        if name not in done:
            minimum = (min_cells or {}).get(name, 4)
            subprocess.run([tools / "CutoutMips", src, dst, "--grid", grids[name],
                            "--cutoff", str(cutoff), "--min-cell", str(minimum), "--force"],
                           stdout=subprocess.DEVNULL, check=True)
            done[name] = cutoff
        image["uri"] = dst.name
    if done:
        model_path.write_text(json.dumps(doc), encoding="utf-8")


def pack_tile(base, *, normal=None, roughness=None, ao=None, transmission=None, tint=None):
    if base.ndim != 3 or base.shape[2] != 4 or base.dtype != np.uint8:
        raise ValueError("Expected 8-bit BGRA base colour and coverage")
    h, w = base.shape[:2]
    for layer in (roughness, ao, transmission, tint):
        if layer is not None and (layer.shape != (h, w) or layer.dtype != np.uint8):
            raise ValueError("Scalar maps must match the base resolution and be 8-bit")
    if normal is not None and (normal.shape != (h, w, 3) or normal.dtype != np.uint8):
        raise ValueError("Expected an 8-bit RGB tangent normal at base resolution")
    out = base.copy()
    alpha = out[:, :, 3].astype("f") / 255
    valid = alpha > 0
    # Expand only colour across transparent borders, never coverage.
    rgb = out[:, :, :3]
    rgb[~valid] = 0
    rgb[:] = np.where(valid[:, :, None], rgb, cv2.dilate(rgb, np.ones((9, 9), "u1")))
    b, g, r = (x.astype("f") / 255 for x in cv2.split(rgb))
    # Bark and bare twigs should not receive leaf pigmentation or transmission.
    green = np.clip((g - 0.55 * r - 0.45 * b) * 7.5 + 0.04, 0, 1)
    density = cv2.GaussianBlur(alpha, (0, 0), 3.2)
    if normal is None:
        relief = cv2.GaussianBlur(alpha + g * 0.55, (0, 0), 1.15)
        dx = cv2.Sobel(relief, cv2.CV_32F, 1, 0) * -0.54
        dy = cv2.Sobel(relief, cv2.CV_32F, 0, 1) * 0.54
        n = np.dstack((np.ones_like(dx), dy, dx))
        n /= np.linalg.norm(n, axis=2, keepdims=True)
        normal = np.rint((n + 1) * 127.5).astype("u1")
    # Keep glTF's AO and roughness lanes. The material has zero metallic
    # factor, leaving blue available for thin-surface transmission.
    masks = np.dstack((
        transmission if transmission is not None else green * (248 - 74 * density),
        roughness if roughness is not None else 224 - 61 * green,
        ao if ao is not None else 255 - 52 * density,
        tint if tint is not None else 255 * green,
    ))
    return out, normal, np.clip(masks, 0, 255).astype("u1")


def write_set(prefix, base, *, tile_size=None, **layers):
    """Write glTF-ready textures and return paths in base, normal, surface order."""
    h, w = base.shape[:2]
    size = max(h, w) if tile_size is None else tile_size
    if size <= 0 or (tile_size and (h % size or w % size)):
        raise ValueError("Tile size must divide both image dimensions")
    for layer in layers.values():
        if layer is not None and layer.shape[:2] != (h, w):
            raise ValueError("All input maps must share dimensions")
    maps = (np.empty_like(base), np.empty((h, w, 3), "u1"), np.empty_like(base))
    for y in range(0, h, size):
        for x in range(0, w, size):
            roi = np.s_[y:y+size, x:x+size]
            local = {k: v[roi] for k, v in layers.items() if v is not None}
            for dst, src in zip(maps, pack_tile(base[roi], **local)):
                dst[roi] = src
    prefix.parent.mkdir(parents=True, exist_ok=True)
    paths = []
    for suffix, img in zip(("", "Normal", "Surface"), maps):
        path = prefix.with_name(prefix.name + suffix + ".png")
        if not cv2.imwrite(str(path), img):
            raise OSError(path)
        paths.append(path)
    return paths


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", type=Path)
    parser.add_argument("output_prefix", type=Path)
    keys = ("normal", "opacity", "roughness", "ao", "transmission", "tint")
    for key in keys:
        parser.add_argument("--" + key, type=Path)
    parser.add_argument("--tile-size", type=int)
    args = parser.parse_args()

    def load(path, mode):
        image = cv2.imread(str(path), mode)
        if image is None:
            parser.error(f"Cannot read {path}")
        return image

    base = load(args.base, cv2.IMREAD_UNCHANGED)
    if base.ndim != 3 or base.dtype != np.uint8:
        parser.error("Provide an 8-bit RGB or RGBA base colour")
    if base.shape[2] == 3:
        base = cv2.cvtColor(base, cv2.COLOR_BGR2BGRA)
    maps = {}
    for key in keys:
        if path := getattr(args, key):
            mode = cv2.IMREAD_COLOR if key == "normal" else cv2.IMREAD_GRAYSCALE
            maps[key] = load(path, mode)
    if "opacity" in maps:
        if maps["opacity"].shape != base.shape[:2]:
            parser.error("Opacity must match base resolution")
        base[:, :, 3] = maps.pop("opacity")
    if args.tile_size is not None and args.tile_size <= 0:
        parser.error("Tile size must be positive")
    sources = {args.base.resolve()}
    sources.update(getattr(args, k).resolve() for k in keys if getattr(args, k))
    for suffix in ("", "Normal", "Surface"):
        output = args.output_prefix.with_name(args.output_prefix.name + suffix + ".png")
        if output.resolve() in sources:
            parser.error(f"Output would overwrite input {output}")
    for path in write_set(args.output_prefix, base, tile_size=args.tile_size, **maps):
        print(path)


if __name__ == "__main__":
    main()
