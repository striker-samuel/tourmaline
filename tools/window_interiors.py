# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Bake paired window rooms or pack existing CubemapBaker captures. See docs/window_interiors.md."""

import argparse
import math
from pathlib import Path
import struct
import subprocess
import tempfile

import numpy as np
from PIL import Image


def read_cube(path):
    """Read only the native baker's uncompressed linear RGBA32F KTX2 level zero."""
    with path.open("rb") as stream:
        header = stream.read(104)
        if len(header) != 104 or header[:12] != b"\xabKTX 20\xbb\r\n\x1a\n":
            raise ValueError(f"{path} expected a KTX2 file")
        fmt, unit, w, h, depth, layers, faces, levels, codec = struct.unpack_from("<9I", header, 12)
        if ((fmt, unit, depth, layers, faces, codec) != (109, 4, 0, 0, 6, 0)
                or w != h or not 4 <= w <= 1024 or w & (w - 1)
                or not 1 <= levels <= w.bit_length()):
            raise ValueError(f"{path} expected a power-of-two CubemapBaker float cube")
        offset, length, raw = struct.unpack_from("<3Q", header, 80)
        if (length != raw or raw != 6 * w * w * 16 or offset < 80 + levels * 24
                or offset + length > path.stat().st_size):
            raise ValueError(f"{path} invalid base level")
        stream.seek(offset)
        pixels = np.frombuffer(stream.read(length), dtype="<f4").reshape(6, w, w, 4)
        rgb = pixels[:, :, :, :3]
        if not np.isfinite(rgb).all():
            raise ValueError(f"{path} non-finite radiance")
        return rgb


def pack(pairs, output, white):
    if not pairs or not math.isfinite(white) or not 1e-6 <= white <= 1e12:
        raise ValueError("Supply room pairs and a finite white level in [1e-6, 1e12]")
    if output.suffix.lower() != ".png":
        raise ValueError("Choose a .png output")
    atlas = None
    for i, pair in enumerate(pairs):
        for endpoint, path in enumerate(pair):
            rgb = read_cube(path)
            size = rgb.shape[1]
            if atlas is None:
                if 2 * len(pairs) * size > 8192:
                    raise ValueError("Atlas exceeds 8192 rows")
                atlas = Image.new("RGB", (6 * size, 2 * len(pairs) * size))
            if atlas.width != 6 * size:
                raise ValueError(f"{path} face resolution differs from first capture")
            for face, pixels in enumerate(rgb):
                linear = np.clip(pixels, 0, white) / white
                srgb = np.where(linear <= 0.0031308, 12.92 * linear,
                                1.055 * linear ** (1 / 2.4) - 0.055)
                tile = Image.fromarray(np.rint(srgb * 255).astype(np.uint8))
                atlas.paste(tile, (face * size, (2 * i + endpoint) * size))
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        staged = Path(tmp) / "atlas.png"
        atlas.save(staged)
        staged.replace(output)


def capture(args, root):
    pairs = []
    for i, xyz in enumerate(args.room):
        if not all(map(math.isfinite, xyz)):
            raise ValueError("Room coordinates must be finite")
        pair = []
        for label, sun, sky in (("day", 10000, 600), ("night", 0, 3)):
            name = f"room_{i}_{label}"
            subprocess.run([args.baker, "--content-dir", str(args.content_dir),
                            "--in-vfs", args.geometry, "--out-dir", str(root),
                            "--name", name, "--position", ",".join(map(str, xyz)),
                            "--size", str(args.size), "--sun-intensity", str(sun),
                            "--sky-intensity", str(sky), "--mips", "off", "--blur", "off",
                            "--png", "off", "--verify", "on"], check=True)
            pair.append(root / "gi" / "cubemaps" / (name + ".ktx2"))
        pairs.append(pair)
    return pairs


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--pair", type=Path, nargs=2, action="append", metavar=("DAY", "NIGHT"))
    source.add_argument("--room", type=float, nargs=3, action="append", metavar=("X", "Y", "Z"))
    parser.add_argument("--geometry", help="Derived .geometry VFS path for --room")
    parser.add_argument("--content-dir", type=Path, default=Path("content"))
    parser.add_argument("--baker", default="CubemapBaker")
    parser.add_argument("--size", type=int, choices=[2**i for i in range(2, 11)], default=256)
    parser.add_argument("--white", type=float, default=600, help="Common linear clipping level")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    if args.room and not args.geometry:
        parser.error("--room requires --geometry")
    try:
        with tempfile.TemporaryDirectory() as tmp:
            pack(args.pair or capture(args, Path(tmp)), args.out, args.white)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
