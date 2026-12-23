#!/usr/bin/env python3
# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Fuse a measured atlas crop and a repeating rock scan into a tileable PBR sheet."""

import argparse
import json
from pathlib import Path

import cv2
import numpy as np


def _macro(image, uv, size, overlap):
    """Wrap the spare scan area across its opposite edges, then retain one period."""
    h, w = image.shape[:2]
    u0, v0, u1, v1 = uv
    if not (0. <= u0 < u1 <= 1. and 0. <= v0 < v1 <= 1.):
        raise ValueError("Expected top-left and bottom-right UV corners inside the atlas")
    crop = image[round(v0*h):round(v1*h), round(u0*w):round(u1*w)]
    if min(crop.shape[:2]) < 2:
        raise ValueError("Empty or sub-texel atlas crop")
    edge = size + overlap
    method = cv2.INTER_AREA if edge < min(crop.shape[:2]) else cv2.INTER_CUBIC
    sheet = cv2.resize(crop.astype("f")/255., (edge, edge), interpolation=method)
    t = (np.arange(overlap, dtype="f")+.5)/overlap
    w = t*t*(3.-2.*t)
    sheet[:overlap] = sheet[:overlap]*w[:, None, None] + sheet[size:]*(1.-w[:, None, None])
    sheet[:, :overlap] = sheet[:, :overlap]*w[None, :, None] + sheet[:, size:]*(1.-w[None, :, None])
    return sheet[:size, :size]


def bake_sheet(macro, albedo, normal, ao, roughness, *, detail_metres, macro_metres,
               size=2048, repeats=2, macro_uv=(0., 0., 1., 1.), normal_y="up", macro_weight=.34):
    """Build BGR color, OpenGL normal and ARM arrays in OpenCV byte order.

    All inputs are uint8. The macro is a color atlas. Its selected square
    covers macro_metres per side before wrapping. The four registered detail
    maps each cover detail_metres per side. One output period in metres is
    repeats * detail_metres. Color is balanced for use with vertex tints.
    """
    if not isinstance(size, int) or not isinstance(repeats, int) or repeats < 1 or size < 2*repeats or size % repeats:
        raise ValueError("Expected an integral tile count and at least two texels per tile")
    period = detail_metres*repeats
    if not (np.isfinite(period) and 0. < period < macro_metres <= 2.*period and np.isfinite(macro_metres)):
        raise ValueError("The square crop must cover one sheet plus up to one sheet of overlap")
    overlap = round(size*(macro_metres/period-1.))
    if overlap < 2:
        raise ValueError("Crop needs at least two overlap texels")
    if not 0. <= macro_weight <= 1.:
        raise ValueError("Macro weight must be between 0 and 1")
    if normal_y not in ("up", "down"):
        raise ValueError("Expected up or down for normal Y")
    if any(a.dtype != np.uint8 for a in (macro, albedo, normal, ao, roughness)):
        raise ValueError("Use 8-bit source maps")
    if (macro.ndim != 3 or macro.shape[2] != 3 or albedo.ndim != 3 or albedo.shape[2] != 3 or
            albedo.shape[0] != albedo.shape[1] or albedo.shape != normal.shape or
            ao.shape != roughness.shape or ao.shape != albedo.shape[:2] or min(ao.shape) < 2):
        raise ValueError("Expected a color atlas, square color and normal tiles and matching scalar AO and roughness")

    macro = _macro(macro, macro_uv, size, overlap)
    macro /= np.maximum(macro.mean((0, 1)), 1.e-6)
    # Displace a second copy of the detail tile. Vary its influence using
    # the continuous granite veins. Keep the four maps registered.
    weight = np.clip((macro[:, :, 1]-.90)*5., 0., 1.)
    weight = weight*weight*(3.-2.*weight)
    cell = size//repeats

    def repeat(image, signed=False):
        method = cv2.INTER_AREA if cell <= len(image) else cv2.INTER_LINEAR
        a = cv2.resize(image, (cell, cell), interpolation=method).astype("f")/255.
        if signed:
            a = a*2.-1.
            if normal_y == "down":
                a[:, :, 1] *= -1.
        w = weight if a.ndim == 2 else weight[:, :, None]
        b = np.roll(a, (cell*3//8, cell*5//8), axis=(0, 1))
        copies = (repeats, repeats) + (1,)*(a.ndim-2)
        return np.tile(a, copies)*w + np.tile(b, copies)*(1.-w)

    # Blend signed vectors before normalising. A cancelling pair has
    # no preferred slope, so resolve it to the geometric face normal.
    n = repeat(normal, signed=True)
    length = np.linalg.norm(n, axis=2, keepdims=True)
    n /= np.maximum(1.e-6, length)
    n[length[:, :, 0] < 1.e-6] = [1., 0., 0.]
    cavity = repeat(ao)
    stone = repeat(albedo)
    stone /= np.maximum(stone.mean((0, 1)), 1.e-6)
    # Local mineral colour is independent of the backing scan's
    # roughness, AO and tangent detail. Both colours are mean-normalized.
    color = ((1.-macro_weight)*stone + macro_weight*macro) * (.66+.34*cavity[:, :, None])*.66
    arm = np.dstack((np.zeros_like(cavity), repeat(roughness), cavity))

    def encode(pixels):
        return np.rint(pixels.clip(0., 1.)*255.).astype("u1")

    return encode(color), encode(n*.5+.5), encode(arm)


def sheet_paths(stem):
    return tuple(stem.with_name(stem.name+suffix)
                 for suffix in (".png", "_normal.png", "_arm.png", ".rocksheet"))


def period_metres(stem):
    """Return registered metres per UV repeat, or None for a standard material."""
    *images, record = sheet_paths(stem)
    if not record.is_file():
        return None
    data = json.loads(record.read_text(encoding="utf-8"))
    value = data.get("periodMetres") if isinstance(data, dict) else None
    if type(value) not in (int, float) or not 0. < value < float("inf"):
        raise ValueError(f"{record} needs a positive finite periodMetres")
    for image in images:
        if not image.is_file():
            raise ValueError(f"Missing registered rock sheet image {image}")
    return float(value)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("macro", "albedo", "normal", "ao", "roughness"):
        parser.add_argument("--"+key, type=Path, required=True)
    parser.add_argument("--macro-weight", type=float, default=.34,
                        help="Macro contribution to albedo from 0 to 1 (default 0.34)")
    parser.add_argument("--macro-uv", type=float, nargs=4, default=(0., 0., 1., 1.),
                        metavar=("U0", "V0", "U1", "V1"), help="Crop corners with the origin at top left")
    parser.add_argument("--macro-metres", type=float, required=True, help="Side of the selected square before overlap")
    parser.add_argument("--detail-metres", type=float, required=True, help="Side of one tile of the detail scan")
    parser.add_argument("--normal-y", choices=("up", "down"), default="up", help="Input tangent-space Y convention")
    parser.add_argument("--size", type=int, default=2048, help="Output edge in pixels")
    parser.add_argument("--repeats", type=int, default=2, help="Detail repeats along each edge")
    parser.add_argument("--output", type=Path, required=True, help="Output path stem without extension")
    args = parser.parse_args(argv)

    def read(path, mode):
        pixels = cv2.imread(str(path), mode | cv2.IMREAD_ANYDEPTH)
        if pixels is None:
            raise ValueError(f"Cannot read {path}")
        return pixels

    if not args.output.name or args.output.suffix:
        parser.error("Choose an output path stem without extension")
    *paths, record = sheet_paths(args.output)
    for path in (*paths, record):
        if path.exists():
            parser.error(f"Choose an unused output stem, {path} already exists")
    try:
        sheets = bake_sheet(read(args.macro, cv2.IMREAD_COLOR), read(args.albedo, cv2.IMREAD_COLOR),
                            read(args.normal, cv2.IMREAD_COLOR), read(args.ao, cv2.IMREAD_GRAYSCALE),
                            read(args.roughness, cv2.IMREAD_GRAYSCALE), detail_metres=args.detail_metres,
                            macro_metres=args.macro_metres, size=args.size, repeats=args.repeats,
                            macro_uv=args.macro_uv, normal_y=args.normal_y, macro_weight=args.macro_weight)
        args.output.parent.mkdir(exist_ok=True, parents=True)
        for path, data in zip(paths, sheets):
            ok, png = cv2.imencode(".png", data)
            if not ok:
                raise OSError(f"Cannot encode {path}")
            with path.open("xb") as file:
                file.write(png.tobytes())
        # Publish only after all three maps are available.
        period = args.detail_metres * args.repeats
        with record.open("x", encoding="utf-8") as file:
            json.dump({"periodMetres": period}, file)
            file.write("\n")
    except (ValueError, OSError, cv2.error) as error:
        parser.error(str(error))
    print(f"{period:g} m per repeat, {args.size/period:g} texels/m")


if __name__ == "__main__":
    main()
