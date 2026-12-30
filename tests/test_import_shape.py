# SPDX-License-Identifier: MIT
"""Run with the Import executable as the only argument."""
from pathlib import Path
import subprocess
import sys
import tempfile


def run(exe, root):
    shape, mesh = root / "primitive.shape", root / "mesh.obj"
    for kind, count in (("box", 12), ("sphere", 80), ("cone", 16),
                        ("cylinder", 32), ("plane", 2)):
        shape.write_text(f"shape 1\nkind {kind}\nsegments 8\nradius 1\nheight 2\n")
        subprocess.run([exe, "--export-obj", shape, mesh], check=True)
        lines = mesh.read_text().splitlines()
        points = [list(map(float, s.split()[1:])) for s in lines if s.startswith("v ")]
        faces = [list(map(int, s.split()[1:])) for s in lines if s.startswith("f ")]
        assert len(faces) == count
        assert all(len(f) == 3 and min(f) >= 1 and max(f) <= len(points) for f in faces)
        assert all(abs(v) <= 1.00001 for p in points for v in p)
        assert min(p[1] for p in points) == (0 if kind == "plane" else -1)
        assert max(p[1] for p in points) == (0 if kind == "plane" else 1)
    original = mesh.read_bytes()
    for kind in ("spline", "point_cloud", "invalid"):
        shape.write_text(f"shape 1\nkind {kind}\npoint 0 0 0\npoint 1 1 1\n")
        assert subprocess.run([exe, "--export-obj", shape, mesh]).returncode != 0
        assert mesh.read_bytes() == original
    subprocess.run([exe, mesh], check=True)
    assert list(root.rglob("*.geometry"))


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(Path(sys.argv[1]).resolve(), Path(tmp))
