# SPDX-License-Identifier: MIT
"""python tests/test_gi_layout_cli.py <Import> <GiBaker>"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def floor(root):
    import json
    import struct
    path = root / "floor.gltf"
    vertices = [-2, 0, -2, -2, 0, 2, 2, 0, 2, 2, 0, -2]
    data = struct.pack("<24f6H", *vertices, *([0, 1, 0] * 4), 0, 1, 2, 0, 2, 3)
    (root / "floor.bin").write_bytes(data)
    path.write_text(json.dumps({
        "asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}],
        "nodes": [{"mesh": 0, "name": "Floor"}],
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1},
                                    "indices": 2, "material": 0}]}],
        "materials": [{"name": "stone"}],
        "buffers": [{"uri": "floor.bin", "byteLength": len(data)}],
        "bufferViews": [{"buffer": 0, "byteOffset": i, "byteLength": n}
                        for i, n in [(0, 48), (48, 48), (96, 12)]],
        "accessors": [{"bufferView": 0, "componentType": 5126, "type": "VEC3",
                       "count": 4, "min": [-2, 0, -2], "max": [2, 0, 2]},
                      {"bufferView": 1, "componentType": 5126, "type": "VEC3", "count": 4},
                      {"bufferView": 2, "componentType": 5123, "type": "SCALAR", "count": 6}]
    }))
    return path


def run(root):
    mesh = floor(root)
    subprocess.run([sys.argv[1], mesh], check=True)
    spec = root / "volume.txt"
    spec.write_text("volume room\nbox -2,-1,-2 2,3,2\nspacing 1\n")
    cmd = [sys.argv[2], "--content-dir", root, "--in-vfs", "floor.geometry"]
    before = {p: p.read_bytes() for p in root.rglob("*") if p.is_file()}
    for low, high, budget, use_spec, message in (
            ("2", "1", "99", True, "MIN_SPACING"),
            ("1", "1", "99", False, "No GI volumes"),
            ("1", "1", "1", True, "probe budget"),
            ("0.9", "1.1", "125", True, "")):
        args = cmd + (["--gi-volume-spec", spec] if use_spec else [])
        result = subprocess.run([*args, "--layout-only", low, high, budget],
                                capture_output=True, text=True)
        log = result.stdout + result.stderr
        assert bool(result.returncode) == bool(message) and message in log, log
        if not message:
            line = next(s for s in log.splitlines() if 'layout "room"' in s)
            assert .9 <= float(re.search(r"spacing (\S+)", line)[1]) <= 1.1
            assert 0 < int(re.search(r"probes (\d+)", line)[1]) <= 125
            assert "phase " in line and "coverage " in line
    assert {p: p.read_bytes() for p in root.rglob("*") if p.is_file()} == before


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(Path(tmp))
