# SPDX-License-Identifier: MIT
"""Run with paths to EditorHeadless, Project, Import and Cook. Add --gpu for Vulkan."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def floor(root):
    import json
    import struct
    path = root / "floor.gltf"
    vertices = [-.3, -.3, 0, .3, -.3, 0, .3, .3, 0, -.3, .3, 0]
    data = struct.pack("<24f6H", *vertices, *([0, 0, 1] * 4), 0, 1, 2, 0, 2, 3)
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
                       "count": 4, "min": [-.3, -.3, 0], "max": [.3, .3, 0]},
                      {"bufferView": 1, "componentType": 5126, "type": "VEC3", "count": 4},
                      {"bufferView": 2, "componentType": 5123, "type": "SCALAR", "count": 6}]
    }))
    return path


def run(root):
    host, project, importer, cook = map(lambda name: Path(name).resolve(), sys.argv[1:5])
    subprocess.run([project, "init", "--project", root], check=True)
    content = root / "content"
    content.mkdir(exist_ok=True)
    subprocess.run([importer, floor(content)], check=True)
    scene = content / "headless.tour"
    a, parent, light, texture = (f"{i:02}" * 16 for i in range(1, 5))
    scene.write_text('reference -root -n 0 -source "content/floor.geometry" -name "Root";\n'
                     'createTransform -p 0 -name "Folder" -t 0 0 0 0 0 0 -s 1 1 1;\n'
                     'editorSet -k "place.test" -v "keep";\n'
                     f'uuid -n 2 -v {a};\nuuid -n 3 -v {parent};\n')
    original = scene.read_bytes()
    cpu = dict(os.environ, SDL_VIDEO_DRIVER="dummy", VK_DRIVER_FILES=str(root / "absent.json"))

    def invoke(*args, name=scene.name, expect="", gpu=False):
        result = subprocess.run([host, root, "content/" + name, *args], cwd=host.parent,
                                env=None if gpu else cpu, capture_output=True, text=True)
        log = result.stdout + result.stderr
        assert bool(result.returncode) == bool(expect) and expect in log, log
        if gpu:
            print(log)
        return log

    initial = invoke("--inspect")
    assert f'node 2 parent 1 uuid {a}' in initial, initial
    changed = content / "changed.tour"
    out = ["--out", "content/changed.tour"]
    invoke("--rename", "00" * 16, "Missing", *out, expect="No live node")
    invoke("--parent", a, parent, "--parent", parent, a, *out, expect="Parent cycle")
    invoke("--undo", *out, expect="No batch edit")
    invoke("--rename", a, "X", "--undo", "--rename", a, "Y", "--redo", *out,
           expect="No batch edit")
    invoke("--out", "content/headless.tour", expect="Choose a new")
    invoke("--out", "../outside.tour", expect="inside the project")
    assert not changed.exists()
    log = invoke("--rename", a, "Stone arch", "--parent", a, parent, "--undo", "--inspect",
                 "--redo", "--inspect", *out)
    before = f'node 2 parent 1 uuid {a} name "Stone arch"'
    after = f'node 2 parent 3 uuid {a} name "Stone arch"'
    assert log.index(before) < log.index(after), log
    assert after in invoke("--inspect", name=changed.name)
    for token in ["content/floor.geometry", 'editorSet -k "place.test" -v "keep"', a, parent]:
        assert token in changed.read_text()
    subprocess.run([cook, root, "--tour", changed, "--lightmap", "off", "--cubemap", "off"],
                   check=True)
    recipe = content / "cookie.tour"
    stem = "fixture_" + texture
    recipe.write_text(scene.read_text() +
                      'createLight -p 0 -name "Light" -at spot -t 0 0 1 100 10 15 30 0 1;\n'
                      f'uuid -n 4 -v {light};\n'
                      f'lightCookieBake -light "{light}" -output "content/textures/{stem}.texture" '
                      f'-resolution 64 -samples 16 -distance 3 -softness 2 -occluder "{a}";\n')
    textures = content / "textures"
    textures.mkdir(exist_ok=True)
    desc, png = (textures / (stem + ext) for ext in (".texture", ".png"))
    desc.write_text(f"guid={texture}\nname=fixture\nsource={stem}.png\n"
                    "colorspace=linear\nformat=rgba8\nwrap=clamp\n")
    descriptor = desc.read_bytes()
    png.write_bytes(b"previous")
    invoke("--cookie", light, name=recipe.name, expect="requires --gpu")
    invoke("--gpu", "--cookie", light, name=recipe.name, expect="EditorHeadless:")
    assert png.read_bytes() == b"previous"
    invoke("--rename", a, "Recovered", "--out", "content/recovered.tour")
    if "--gpu" in sys.argv[5:]:
        from PIL import Image
        invoke("--gpu", "--cookie", light, name=recipe.name, gpu=True)
        with Image.open(png) as image:
            assert image.size == (64, 64)
            assert image.convert("L").getextrema()[0] < image.convert("L").getextrema()[1]
    assert desc.read_bytes() == descriptor
    assert scene.read_bytes() == original


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(Path(tmp))
