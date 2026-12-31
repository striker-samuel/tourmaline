# SPDX-License-Identifier: MIT
"""Run inside the build directory with a Vulkan device and Pillow.

python ../tests/test_thumbnail_baker.py ./thumbnailbaker.exe [golden_directory]
Reference images are named sphere.png, cube.png and plane.png. Allow one
8-bit code value per channel on the same GPU, shader build and driver.
"""
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile


def run(root):
    from PIL import Image, ImageChops

    guid = "01" * 16
    db = root / ".tourmaline"
    db.mkdir()
    folder = root / "content"
    folder.mkdir()
    material = folder / "test.material"
    with sqlite3.connect(db / "assets.db") as conn:
        conn.execute("CREATE TABLE assets(guid,path,kind,size,mtime)")
        conn.execute("INSERT INTO assets VALUES(?,?, 'material',0,0)", (guid, "content/test.material"))
    conn.close()
    target = material.with_suffix(".material.png")
    target.write_bytes(b"existing")
    text = (f"# Tourmaline material asset v1\nguid={guid}\nname=test\n"
            "baseColor=0.8 0.3 0.2 1\nmetallic=0\nroughness=0.7\n")
    cmd = [Path(sys.argv[1]).resolve(), root, guid]
    for bad in (text.replace(guid, "02" * 16), text + "tex.baseColor=missing.png 1\n"):
        material.write_text(bad)
        assert subprocess.run([*cmd, "sphere"]).returncode != 0
        assert target.read_bytes() == b"existing"
    material.write_text(text)
    renders = set()
    for shape in ("sphere", "cube", "plane"):
        subprocess.run([*cmd, shape], check=True)
        with Image.open(target) as image:
            assert image.size == (256, 256)
            rgb = image.convert("RGB")
            assert any(hi - lo > 15 for lo, hi in rgb.getextrema())
            renders.add(rgb.tobytes())
            if len(sys.argv) > 2:
                with Image.open(Path(sys.argv[2]) / (shape + ".png")) as golden:
                    diff = ImageChops.difference(rgb, golden.convert("RGB"))
                    assert all(hi <= 1 for lo, hi in diff.getextrema())
    assert len(renders) == 3


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(Path(tmp))
