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
    from project_alias import project_alias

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

    alias = project_alias(root)

    def invoke(*args, name=scene.name, expect="", gpu=False, directory=root):
        result = subprocess.run([host, directory, "content/" + name, *args], cwd=host.parent,
                                env=None if gpu else cpu, capture_output=True, text=True)
        log = result.stdout + result.stderr
        assert bool(result.returncode) == bool(expect) and expect in log, log
        if gpu:
            print(log)
        return log

    initial = invoke("--inspect")
    assert f'node 2 parent 1 uuid {a}' in initial, initial
    assert f'node 2 parent 1 uuid {a}' in invoke("--inspect", directory=alias)
    (root.parent / "outside.tour").write_bytes(original)
    invoke("--inspect", directory=alias, name="../../outside.tour",
           expect="Expected a source .tour inside the project")
    # A prefab can move after authoring. Its ID is the binding, and
    # headless must not mint a replacement or rewrite a duplicate sidecar.
    prefab_id = "05" * 16
    prefab = content / "moved.tour"
    # A distinct geometry triggers the offline page split that used to
    # hide this subtree from the owner's replay. Reusing the root masks it.
    annex = content / "annex.gltf"
    annex.write_bytes((content / "floor.gltf").read_bytes())
    subprocess.run([importer, annex], check=True)
    prefab.write_text(scene.read_text().splitlines()[0].replace("floor.", "annex.") + "\n")
    meta = prefab.with_suffix(".tour.meta")
    meta.write_text(f"guid={prefab_id}\nimporter=scene\nversion=1\n")
    linked = content / "linked.tour"
    linked.write_text(scene.read_text().splitlines()[0] + "\n" +
                      f'reference -n 0 -guid {prefab_id} -name "Annex";\n'
                      'rename -n 5 -name "Annex:FloorShape0" "Annex:Landing";\n')
    assert "Annex:Landing" in invoke("--inspect", name=linked.name)
    duplicate = content / "copy.tour"
    duplicate.write_bytes(prefab.read_bytes())
    copy_meta = duplicate.with_suffix(".tour.meta")
    copy_meta.write_bytes(meta.read_bytes())
    invoke("--inspect", name=linked.name, expect="Ambiguous project asset GUID")
    assert meta.read_bytes() == copy_meta.read_bytes()
    copy_meta.unlink()
    meta.unlink()
    invoke("--inspect", name=linked.name, expect="unresolved prefab GUID")
    assert not meta.exists()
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
    # GUI saves created identities inline so reordering or adding system
    # nodes cannot detach fixture recipes or logical parent targets.
    inline = content / "inline.tour"
    inline.write_text(recipe.read_text()
                      .replace('createTransform -p', f'createTransform -uuid "{parent}" -p')
                      .replace(f'uuid -n 3 -v {parent};', '')
                      .replace('createLight -p', f'createLight -uuid "{light}" -p')
                      .replace(f'uuid -n 4 -v {light};', ''))
    for source in (recipe, inline):
        inspected = invoke("--inspect", name=source.name)
        assert f'node 3 parent 0 uuid {parent} name "Folder"' in inspected, inspected
        assert f'node 4 parent 0 uuid {light} name "Light"' in inspected, inspected
    invoke("--parent", a, parent, "--out", "content/reparented.tour", name=inline.name)
    inspected = invoke("--inspect", name="reparented.tour")
    assert f'node 2 parent 3 uuid {a}' in inspected, inspected
    assert f'node 3 parent 0 uuid {parent} name "Folder"' in inspected, inspected
    assert f'node 4 parent 0 uuid {light} name "Light"' in inspected, inspected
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
            original_pixels = image.convert("RGBA").tobytes()
        png.write_bytes(b"previous")
        invoke("--gpu", "--cookie", light, name=inline.name, gpu=True)
        with Image.open(png) as image:
            assert image.size == (64, 64)
            assert image.convert("RGBA").tobytes() == original_pixels
    assert desc.read_bytes() == descriptor
    assert scene.read_bytes() == original


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(Path(tmp) / "Project Fixture")
