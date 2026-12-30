# SPDX-License-Identifier: MIT
"""python tests/test_terrain_resample.py <TerrainResample> (Pillow required)."""
from pathlib import Path
import subprocess
import sys
import tempfile
from PIL import Image


def run(root):
    source, copy = root / "terrain", root / "copy"
    source.mkdir()
    (source / "terrain.meta").write_text(
        "baseY=0\nrange=65535\nworldSize=512\noriginX=-256\noriginZ=-256\n"
        "hTileSize=512\nhRes=1024\ngBlock=256\npacking=rg16\n")
    Image.new("RGBA", (1024, 1024), (0, 1, 0, 255)).save(source / "h_00_00.png")
    for x in range(2):
        for z in range(2):
            Image.new("RGBA", (256, 256), (x * 100, z * 100, 4, 255)).save(
                source / f"m_{x:02}_{z:02}.png")
    cmd = [sys.argv[1], source]
    original = {p.name: p.read_bytes() for p in source.iterdir()}
    subprocess.run([*cmd, copy], check=True)
    assert subprocess.run([*cmd, copy]).returncode != 0
    assert {p.name: p.read_bytes() for p in copy.iterdir()} == original
    for mode in ("adaptive", "nearest", "bilinear"):
        out = root / mode
        subprocess.run([*cmd, out, "1024", "1024", "768", mode], check=True)
        assert "worldSize=768" in (out / "terrain.meta").read_text()
        with Image.open(out / "m_01_00.png") as image:
            assert image.getpixel((255, 0))[0] == (0 if mode == "nearest" else 25)
        subprocess.run([sys.argv[1], out, root / (mode + "-reload")], check=True)
    assert subprocess.run([*cmd, root / "bad", "1", "512", "512", "nearest"]).returncode
    assert not (root / "bad").exists()
    assert {p.name: p.read_bytes() for p in source.iterdir()} == original


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(Path(tmp))
