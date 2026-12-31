# SPDX-License-Identifier: MIT
"""Verify the offline lighting products on a flat four-metre square."""
from pathlib import Path
import subprocess
import sys
import tempfile

try:
    from PIL import Image
except ImportError:
    sys.exit(77)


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


def run(root, enabled):
    root.mkdir()
    subprocess.run([sys.argv[1], floor(root)], check=True)
    scene = root / "floor.tour"
    scene.write_text('reference -root -n 0 -source "floor.geometry" -name "Root";\n'
                     'setLightmap -n 1 -type "bool" -v 1;\n')
    subprocess.run([sys.argv[2], root, "--tour", scene, "--lightmap", enabled,
                    "--cubemap", "off", "--lm-atlas-width", "256", "--lm-proxy-res", "0",
                    "--lm-meters-per-texel", "0.25", "--lm-rays", "16", "--lm-debug-pink", "on",
                    "--sun-intensity", "0", "--sky-intensity", "0"], check=True)
    gi = root / "gi"
    if enabled == "off":
        assert not list(gi.glob("*.png")) and not list(gi.glob("*.sglm"))
        return
    atlas, = gi.glob("*.sglm")
    fault = root / "fault.png"
    output = subprocess.check_output([sys.argv[3], atlas, fault], text=True)
    size = tuple(map(int, output.strip().splitlines()[-1].split()))
    images = {}
    for name in ("atlas", "charts", "pink"):
        path, = gi.glob(f"*_{name}.png")
        with Image.open(path) as image:
            assert image.size == size == (256, 20)
            images[name] = image.convert("RGB")
    charts = images["charts"]
    assert charts.getbbox() == (0, 0, 18, 18)
    assert sum(charts.getpixel((1, 1))) > sum(charts.getpixel((0, 0))) > 0
    assert charts.getpixel((18, 1)) == (0, 0, 0)
    pink = (255, 0, 255)
    assert images["pink"].getpixel((8, 8)) == images["atlas"].getpixel((8, 8)) != pink
    with Image.open(fault) as marked:
        assert marked.getpixel((8, 8))[:3] == pink
        assert marked.getpixel((18, 8))[:3] != pink


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        for mode in ("on", "off"):
            run(Path(tmp) / mode, mode)
