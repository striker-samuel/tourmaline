# SPDX-License-Identifier: MIT
"""Command-level packaging and runtime decode of saved placement hulls."""
from pathlib import Path
import subprocess
import sys
import tempfile


def run(root):
    importer, cook, pak, fixture = sys.argv[1:]
    mesh = root / "floor.obj"
    mesh.write_text("o Floor\nv -2 0 -2\nv -2 0 2\nv 2 0 2\nf 1 2 3\n")
    subprocess.run([importer, mesh], check=True)
    scene = root / "room.tour"
    scene.write_text('reference -root -n 0 -source "floor.geometry" -name "Root";\n')
    subprocess.run([cook, root, "--tour", scene, "--lightmap", "off", "--cubemap", "off"],
                   check=True)
    subprocess.run([fixture, "make", root], check=True)
    a, b = root / "a.hull", root / "b.hull"
    one = root / "one.pak"

    def package(path, *args, fail=False):
        result = subprocess.run([pak, root, *args, "--out-pak", path],
                                text=True, capture_output=True)
        log = result.stdout + result.stderr
        assert bool(result.returncode) == fail, log
        return log

    package(one, "--tour", scene)
    subprocess.run([fixture, "none", one], check=True)
    log = package(one, "--tour", scene, "--ray-hulls", a)
    assert "exact=1" in log, log
    subprocess.run([fixture, "single", one], check=True)
    two = root / "two.pak"
    log = package(two, "--world", "Forest", scene, "--world-ray-hulls", a,
                  "--world", "Grove", scene, "--world-ray-hulls", b)
    assert "neutral fallback" in log, log
    subprocess.run([fixture, "worlds", two], check=True)
    bad = root / "broken.hull"
    for corrupt in (False, True):
        if corrupt:
            bad.write_bytes(a.read_bytes()[:-1])
        log = package(root / "failed.pak", "--tour", scene, "--ray-hulls", bad, fail=True)
        assert bad.name in log


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(Path(tmp))
