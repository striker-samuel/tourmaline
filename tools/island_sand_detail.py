#!/usr/bin/env python3
# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Add measured grain to the finished 3.2 m island sand tile.

Use the TSF6 pack made before installing the sand override. Keep the
result beside the other overrides passed to island_materials.build_surfaces.
"""
import argparse
from pathlib import Path

import cv2
import numpy as np

from island_materials import turf_layer


TILE, OVERVIEW = 1024, 2048


def _image_bytes(edge):
    # terrain_surfaces::ImageBytes, including the last 1x1 RGBA8 level.
    return 4 * ((4 * edge * edge - 1) // 3)


def read_sand(stream):
    """Seek straight to layer 1. The preceding pasture pair can be 1K, 2K or 4K."""
    header = stream.read(8)
    if len(header) != 8 or header[:4] not in (b"TSF6", b"TSF7"):
        raise ValueError("Expected TSF6 or TSF7 surfaces.bin")
    sizes = int.from_bytes(header[4:], "little")
    if sizes >> 10 or any((sizes >> shift) & 3 == 3 for shift in range(0, 10, 2)):
        raise ValueError("Invalid detail layer sizes")
    if sizes & 12:
        raise ValueError("Use the original 1K sand layer before applying the detail override")
    first = len(header) + _image_bytes(OVERVIEW) + 2 * _image_bytes(TILE << (sizes & 3))
    stride = _image_bytes(TILE)
    if stream.seek(0, 2) < first + 2 * stride:
        raise ValueError("Truncated sand pair")

    def top(offset):
        stream.seek(offset)
        return np.frombuffer(stream.read(TILE*TILE*4), "u1").reshape(TILE, TILE, 4)

    return top(first), top(first + stride)


def _expand(field):
    # Preserve texel centres and give the cubic kernel two wrapped neighbours.
    pad = cv2.copyMakeBorder(field, 2, 2, 2, 2, cv2.BORDER_WRAP)
    return cv2.resize(pad, None, fx=2, fy=2, interpolation=cv2.INTER_CUBIC)[4:-4, 4:-4]


def _grain(field, sigma=1.6):
    # The 2K pitch is 1.5625 mm. Remove the scan's broad pigment and relief
    # while retaining the several-mm fragments visible at oblique angles.
    r = int(np.ceil(3 * sigma))
    pad = cv2.copyMakeBorder(field, r, r, r, r, cv2.BORDER_WRAP)
    return field - cv2.GaussianBlur(pad, (2*r+1, 2*r+1), sigma)[r:-r, r:-r]


def _byte(field):
    return np.rint(field).clip(0, 255).astype("u1")


def sand_detail(color, relief, sand):
    """Return the TSF6 sRGB/roughness and linear XY/height/AO pair."""
    size = 2 * len(color)
    # Keep the original ripples, buried pebbles and their 75 mm parallax
    # datum. Coarse fragments settle in the hollows between crests.
    height = _expand(relief[:, :, 2].astype("f"))
    trough = np.clip(.50 + (128. - height) / 118., .05, 1.)
    light, rough, nx, ny, ao = np.zeros((5, size, size), dtype="f")
    # Same .88 m, 1 m and .25 m scans as sand_minerals, fitted to whole
    # repeats. turf_layer filters before tiling and converts +V to row down.
    for key, repeat in (("crest", 4), ("fines", 13), ("lag", 3)):
        rgb, xy, grit, cavity, bed = turf_layer(sand / key, size, repeat)
        value = _grain(cv2.cvtColor(rgb, cv2.COLOR_RGB2GRAY))
        if key == "lag":
            # Use exposed faces in the actual scan for shell chips. Their
            # pale interiors sit among iron-rich, darker mineral flakes.
            lag = trough * np.clip(.73 + .11*_grain(bed, 3.2), .20, 1.)
            shell = lag * np.clip((value - 13.) / 16., 0., 1.)
            iron = lag * np.clip((-value - 10.) / 13., 0., 1.)
            weight = .20 + .88*lag
        elif key == "crest":
            weight = .85 - .57*trough
        else:
            weight = .70
        light += weight * value
        rough += weight * _grain(grit)
        nx += weight * _grain(xy[:, :, 0])
        ny += weight * _grain(xy[:, :, 1])
        ao += weight * _grain(cavity)
        del rgb, xy, grit, cavity, bed

    out = np.empty((size, size, 4), "u1")
    packed = np.empty_like(out)
    # Preserve the local linear-light mean, including in the low mips. The
    # tidal film and wet-sand absorption belong to terrain_surface.hlsli.
    codes = np.arange(256, dtype="f") / 255.
    linear = np.where(codes <= .04045, codes / 12.92, ((codes + .055) / 1.055)**2.4)
    for i, (pale, dark) in enumerate(((.18, .09), (.23, .14), (.30, .18))):
        base = _expand(linear[color[:, :, i]]).clip(0., 1.)
        gain = np.clip(.010*light + pale*shell - dark*iron, -.32, .52)
        v = (base + _grain(base*gain, 3.2)).clip(0., 1.)
        out[:, :, i] = _byte(255 * np.where(v <= .0031308, 12.92*v, 1.055*v**(1/2.4) - .055))
    polish = np.clip(.68*rough - 7.*shell + 3.*iron, -19., 19.)
    out[:, :, 3] = _byte(_expand(color[:, :, 3].astype("f")) + _grain(polish, 3.2))
    nx = _expand(relief[:, :, 0].astype("f")) - 127.5 + .62*nx
    ny = _expand(relief[:, :, 1].astype("f")) - 127.5 + .62*ny
    limit = np.maximum(1., np.hypot(nx, ny) / (127.5*.94))
    packed[:, :, 0] = _byte(127.5 + nx/limit)
    packed[:, :, 1] = _byte(127.5 + ny/limit)
    packed[:, :, 2] = _byte(height)
    packed[:, :, 3] = _byte(_expand(relief[:, :, 3].astype("f")) + np.clip(ao, -14., 14.))
    return out, packed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--surfaces", required=True, type=Path, help="TSF6 terrain/surfaces.bin with 1K sand")
    parser.add_argument("--sand", required=True, type=Path, help="ground/sand containing crest, lag and fines")
    parser.add_argument("--output", required=True, type=Path, help="Output detail/sand_03.npz")
    args = parser.parse_args()
    if args.output.suffix != ".npz" or args.output.resolve() == args.surfaces.resolve():
        parser.error("Choose a separate .npz output file")
    with args.surfaces.open("rb") as stream:
        pair = read_sand(stream)
    color, relief = sand_detail(*pair, args.sand)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    np.savez(args.output, color=color, relief=relief)


if __name__ == "__main__":
    main()
