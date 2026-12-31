# SPDX-License-Identifier: MIT
"""python tests/test_seam_baker.py <SeamBaker> <Import>"""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def streams(path):
    doc = json.loads(path.read_text())
    data = (path.parent / doc["buffers"][0]["uri"]).read_bytes()
    for view, fmt in zip(doc["bufferViews"], ("fff", "fff", "ff", "ffff", "I"), strict=True):
        offset = view["byteOffset"]
        yield list(struct.iter_unpack("<" + fmt, data[offset:offset + view["byteLength"]]))


def run(root):
    mesh, terrain, out = root / "wall.obj", root / "terrain", root / "result"
    terrain.write_text("2 2 -2 0 -2 4 4\n0 0 0 0\n")
    cmd = [sys.argv[1], mesh, "--terrain", terrain, out]
    mesh.write_text("v 0 1 1\nv 1 1 1\nv 0 1 0\nf 1 2 3\n")
    assert b"curves 0" in subprocess.check_output(cmd) and not out.exists()
    mesh.write_text("v 0 1 1\nf 1 2 5\n")
    assert subprocess.run(cmd).returncode and not out.exists()
    mesh.write_text("v -1 -1 0\nv 1 -1 0\nv 0 1 0\nf 1 2 3\n")
    assert b"curves 1" in subprocess.check_output(cmd)
    assert "\nl " in (out / "curves.obj").read_text()
    ribbon = out / "ribbon.gltf"
    pos, normals, uv, colors, indices = streams(ribbon)
    assert len(pos) == len(normals) == len(uv) == len(colors) > 0
    assert all(abs(y - .015) < 1e-5 for x, y, z in pos)
    assert all(y > .99 for x, y, z in normals)
    assert [v for u, v in uv[:3]] == [0, .5, 1]
    assert [color[3] for color in colors[:3]] == [0, 1, 0]
    assert indices and all(i < len(pos) for i, in indices)
    skirt = next(streams(out / "skirt.gltf"))
    assert abs(min(y for x, y, z in skirt) + .5) < 1e-4
    subprocess.run([sys.argv[2], ribbon], check=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(Path(tmp))
