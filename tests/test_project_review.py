# SPDX-License-Identifier: MIT
"""python tests/test_project_review.py <Project> <Import> <Cook> <Pak>"""
from pathlib import Path
import subprocess
import sys
import tempfile


def run(root):
    from project_alias import project_alias

    project, importer, cook, pak = sys.argv[1:]
    subprocess.run([project, "init", "--project", root], check=True)
    content = root / "content"
    content.mkdir(exist_ok=True)
    mesh = content / "floor.obj"
    mesh.write_text("o Floor\nv -2 0 -2\nv -2 0 2\nv 2 0 2\nf 1 2 3\n")
    subprocess.run([importer, mesh], check=True)
    scene = content / "room.tour"
    scene.write_text('reference -root -n 0 -source "content/floor.geometry" -name "Root";\n')
    subprocess.run([cook, root, "--tour", scene, "--cubemap", "off", "--lightmap", "off"],
                   check=True)
    notes = content / "room.tour.notes"
    args = [project, "review", "--project", root, "--scene", "content/room.tour",
            "--notes", "content/room.tour.notes", "--output"]
    out = Path("review-candidates/room.pak")
    for bad in (None, "WorldNotes1 0\n", "bad"):
        if bad:
            notes.write_text(bad)
        assert subprocess.run([*args, out]).returncode != 0 and not (root / out).exists()
    notes.write_text('WorldNotes1 1\n1 2 3 2 "Caf\u00e9"\n', encoding="utf-8")
    release = root / "build"
    release.mkdir(exist_ok=True)
    (release / "game.tapp").write_bytes(b"untouched")
    lighting = content / "gi"
    lighting.mkdir(exist_ok=True)
    (lighting / "room.givolume").write_bytes(b"existing lighting")
    subprocess.run([pak, root, "--tour", scene, "--out-pak", release / "game.pak"], check=True)
    assert b"#candidate-notes" not in (release / "game.pak").read_bytes()
    before = {p: p.read_bytes() for d in (release, lighting) for p in d.iterdir() if p.is_file()}
    assert subprocess.run([*args, "build/other.pak"]).returncode != 0
    alias = project_alias(root)
    outside = root.parent / "outside.tour"
    outside.write_bytes(scene.read_bytes())
    outside.with_suffix(".tour.notes").write_bytes(notes.read_bytes())
    rejected = subprocess.run([project, "review", "--project", alias,
                               "--scene", "../outside.tour", "--notes", "../outside.tour.notes",
                               "--output", out], capture_output=True)
    assert rejected.returncode and b"Expected a project scene" in rejected.stderr
    assert not (root / out).exists()
    subprocess.run([*args, out], check=True)
    subprocess.run([project, "review", "--project", alias, "--scene", "content/room.tour",
                    "--notes", "content/room.tour.notes", "--output",
                    "review-candidates/alias.pak"], check=True)
    assert b"#candidate-notes" in (root / "review-candidates/alias.pak").read_bytes()
    assert b"#candidate-notes" in (root / out).read_bytes()
    assert subprocess.run([*args, out]).returncode != 0
    assert {p: p.read_bytes() for d in (release, lighting) for p in d.iterdir() if p.is_file()} == before


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(Path(tmp) / "Project Fixture")
