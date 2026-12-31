# SPDX-License-Identifier: MIT
"""python tests/test_terrain_resample.py <TerrainResample> (Pillow required)."""
from pathlib import Path
import subprocess
import sys
import tempfile
import struct
import zlib


def solid(path, size, rgba):
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))

    header = struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0)
    data = zlib.compress((b"\x00" + bytes(rgba) * size) * size)
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) +
                     chunk(b"IDAT", data) + chunk(b"IEND", b""))


def top_right_red(path):
    # STB writes RGBA8. On the first scanline Up is zero, Paeth is Left.
    png = path.read_bytes()
    assert struct.unpack_from(">IIBB", png, 16) == (256, 256, 8, 6)
    data = bytearray()
    at = 8
    while at < len(png):
        size, tag = struct.unpack_from(">I4s", png, at)
        if tag == b"IDAT":
            data.extend(png[at + 8:at + 8 + size])
        at += size + 12
    raw = zlib.decompress(data)
    kind = raw[0]
    assert kind <= 4
    left = 0
    for red in raw[1:1025:4]:
        prediction = left if kind in (1, 4) else left // 2 if kind == 3 else 0
        left = (red + prediction) & 255
    return left


def run(root):
    source, copy = root / "terrain", root / "copy"
    source.mkdir()
    (source / "terrain.meta").write_text(
        "baseY=0\nrange=65535\nworldSize=512\noriginX=-256\noriginZ=-256\n"
        "hTileSize=512\nhRes=1024\ngBlock=256\npacking=rg16\n")
    solid(source / "h_00_00.png", 1024, (0, 1, 0, 255))
    for x in range(2):
        for z in range(2):
            solid(source / f"m_{x:02}_{z:02}.png", 256, (x * 100, z * 100, 4, 255))
    cmd = [sys.argv[1], source]
    original = {p.name: p.read_bytes() for p in source.iterdir()}
    subprocess.run([*cmd, copy], check=True)
    assert subprocess.run([*cmd, copy]).returncode != 0
    assert {p.name: p.read_bytes() for p in copy.iterdir()} == original
    for mode in ("adaptive", "nearest", "bilinear"):
        out = root / mode
        subprocess.run([*cmd, out, "1024", "1024", "768", mode], check=True)
        assert "worldSize=768" in (out / "terrain.meta").read_text()
        assert top_right_red(out / "m_01_00.png") == (0 if mode == "nearest" else 25)
        subprocess.run([sys.argv[1], out, root / (mode + "-reload")], check=True)
    assert subprocess.run([*cmd, root / "bad", "1", "512", "512", "nearest"]).returncode
    assert not (root / "bad").exists()
    assert {p.name: p.read_bytes() for p in source.iterdir()} == original


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(Path(tmp))
