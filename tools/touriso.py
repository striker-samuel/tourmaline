#!/usr/bin/env python3
# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Bake a triangulated OBJ, XYZ cloud or saved field into an asset bundle."""
import argparse
import json
import tempfile
from pathlib import Path

import numpy as np

from isosurface import Field, bake


def read_obj(path):
    vertices, faces, lines = [], [], []
    for line in path.read_text(encoding="utf-8-sig").splitlines():
        words = line.partition("#")[0].split()
        if words and words[0] == "v":
            if len(words) < 4:
                raise ValueError("Incomplete position")
            vertices.append([float(x) for x in words[1:4]])
        elif words and words[0] == "f":
            if len(words) != 4:
                raise ValueError("Triangulate the OBJ before baking")
            face, corners = [], []
            for token in words[1:]:
                v, vt, *_ = (token+"//").split("/")
                i = int(v)
                if i < 0:
                    i += len(vertices)+1
                if i <= 0 or i > len(vertices):
                    raise ValueError("Invalid OBJ position index")
                face.append(i-1)
                corners.append(f"{i}/{vt}/{i}")
            faces.append(face)
            line = "f " + " ".join(corners)
        elif words and words[0] == "vn":
            continue
        lines.append(line)
    return vertices, faces, lines


def export(field, folder):
    surface = field.surface()
    folder.mkdir(parents=True, exist_ok=True)
    field.save(folder / "field.npz")
    surface.write_obj(folder / "hull.obj")
    field.write_stamps(folder / "columns.inc")
    return surface


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("folder", type=Path)
    parser.add_argument("--stamp", nargs=6, action="append", default=[],
                        metavar=("FIELD", "X", "Y", "Z", "YAW_DEG", "SCALE"))
    options = parser.add_argument_group("source sampling (OBJ and XYZ only)")
    options.add_argument("--resolution", type=int, help="Longest axis cells (default 48)")
    options.add_argument("--pitch", type=float, help="Explicit cell size in asset units")
    options.add_argument("--radius", type=float, help="Dilation in cells (default 2)")
    options.add_argument("--smooth", type=float, help="Gaussian sigma in cells (default 1)")
    options.add_argument("--level", type=float, help="Density threshold (default 0.5)")
    options.add_argument("--no-fill", dest="fill", action="store_false", default=None)
    args = parser.parse_args()
    settings = {k: v for k, v in vars(args).items()
                if k not in ("source", "folder", "stamp") and v is not None}
    try:
        if args.folder.exists():
            raise ValueError("Choose a fresh output directory")
        suffix = args.source.suffix.lower()
        if suffix == ".npz":
            if settings:
                raise ValueError("Sampling flags require OBJ or XYZ input")
            field = Field.load(args.source)
        elif suffix == ".obj":
            p, faces, lines = read_obj(args.source)
            field = bake(p, faces, **settings)
        elif suffix == ".xyz":
            p = np.loadtxt(args.source, ndmin=2)
            field = bake(p, **settings)
        else:
            raise ValueError("Expected .obj, .xyz or field .npz")
        for path, x, y, z, yaw, scale in args.stamp:
            field.stamp(Field.load(path), tuple(map(float, (x, y, z))),
                        np.deg2rad(float(yaw)), float(scale))
        args.folder.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=args.folder.parent) as temp:
            bundle = Path(temp) / "bundle"
            surface = export(field, bundle)
            if suffix == ".obj":
                with (bundle / "shaded.obj").open("w", encoding="utf-8") as out:
                    np.savetxt(out, surface.transfer(p), fmt="vn %.9g %.9g %.9g")
                    out.write("\n".join(lines)+"\n")
            elif suffix == ".xyz":
                np.savetxt(bundle / "shaded.xyz", np.column_stack((p, surface.transfer(p))))
            bundle.rename(args.folder)
        print(json.dumps(dict(shape=field.density.shape, pitch=field.pitch,
                              triangles=len(surface.faces), columns=len(field.columns()))))
    except (ValueError, KeyError, OSError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
