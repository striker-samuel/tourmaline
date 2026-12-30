# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Build a .tileset from native 2D KTX2 mip chains. Original files stay editable."""
import argparse
import hashlib
from pathlib import Path
import struct
import tempfile
import zlib

MAGIC = b"TMTILE01"
KTX = b"\xabKTX 20\xbb\r\n\x1a\n"
HEADER = struct.Struct("<8sIIIIQ")
ENTRY = struct.Struct("<HHIQI")
LEVEL = struct.Struct("<QQQ")
MAX_FILE = 512 << 20


def describe(data):
    if len(data) < 104 or len(data) > MAX_FILE or data[:12] != KTX:
        raise ValueError("expected a 2D KTX2 file of at most 512 MiB")
    fmt, unit, w, h, depth, layers, faces, count, compression, dfd, n = struct.unpack_from("<11I", data, 12)
    if (fmt not in (37, 43) or unit != 1 or not 1 <= w <= 16384 or not 1 <= h <= 16384
            or depth or layers or faces != 1 or compression not in (0, 2)
            or not 1 <= count <= max(w, h).bit_length()
            or dfd < 80 + LEVEL.size * count or not 4 <= n <= 4096 or dfd + n > len(data)):
        raise ValueError("use native RGBA8 UNORM or sRGB, raw or Zstd, with a valid mip index")
    end = len(data)
    levels = []
    for i in range(count):
        start, size, raw = LEVEL.unpack_from(data, 80 + i * LEVEL.size)
        if (start < dfd + n or not size or start + size > end
                or raw != 4 * max(1, w >> i) * max(1, h >> i)
                or (not compression and size != raw)):
            raise ValueError(f"invalid or overlapping KTX2 mip {i}")
        levels.append((start, size))
        end = start
    return levels


def pack(sources, output):
    output = Path(output)
    if output.suffix.lower() != ".tileset":
        raise ValueError("choose a .tileset output")
    sources = sorted(map(Path, sources), key=lambda p: p.name.casefold())
    if not 1 <= len(sources) <= 65536:
        raise ValueError("expected 1 to 65536 KTX2 textures")
    output.parent.mkdir(parents=True, exist_ok=True)
    names, ranges, table = set(), {}, bytearray()
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        staged = Path(tmp) / output.name
        with staged.open("wb") as stream:
            stream.write(bytes(HEADER.size))
            for path in sources:
                key = path.name.encode("utf-8")
                if (path.stat().st_size > MAX_FILE or len(key) > 1024 or path.suffix.lower() != ".ktx2"
                        or path.name.casefold() in names or b"\\" in key or b":" in key):
                    raise ValueError(f"invalid or duplicate tile {path}")
                names.add(path.name.casefold())
                data = path.read_bytes()
                levels = describe(data)
                digest = hashlib.sha256(data).digest()
                if digest not in ranges:
                    stream.write(bytes(-stream.tell() % 16))
                    ranges[digest] = stream.tell()
                    stream.write(data)
                table.extend(ENTRY.pack(len(key), len(levels), len(data), ranges[digest], zlib.crc32(data)))
                table.extend(key)
                for start, size in levels:
                    table.extend(struct.pack("<I", zlib.crc32(memoryview(data)[start:start+size])))
                if len(table) > 16 << 20:
                    raise ValueError("tileset directory exceeds 16 MiB")
            offset = stream.tell()
            stream.write(table)
            stream.seek(0)
            stream.write(HEADER.pack(MAGIC, len(names), len(table), zlib.crc32(table), 0, offset))
        staged.replace(output)
    return len(names), len(ranges)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("output", type=Path, nargs="?")
    args = parser.parse_args()
    output = args.output or args.folder / (args.folder.name + ".tileset")
    total, distinct = pack(args.folder.glob("*.ktx2"), output)
    print(f"{output}  {total} textures, {distinct} unique, {output.stat().st_size} bytes")
