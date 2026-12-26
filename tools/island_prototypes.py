"""Blender background import for the optional island scan library.

Run with --factory-startup --disable-autoexec --background --python
tools/island_prototypes.py -- <verified scans> <model directories> <cache>.
Place selected LOD3 summit scans in the scans/alpine subdirectory to
retain their nonrepeating atlas UVs for the snow material bake.
Select detailed woodland rocks and stumps in scans/thicket.
Only geometry and UVs are exported. No project assets belong in Git.
"""
import sys
from pathlib import Path

import bpy
import numpy as np


def convert(path, target, *, alpine=False, keep_uv=False):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    # The local Aset OBJ scans use centimetres. Their FBX counterparts
    # carry the unit conversion. Keep the normalised mesh unchanged.
    metres = .01 if path.suffix.lower() == ".obj" and path.stem.startswith("Aset_") else 1.
    if path.suffix.lower() == ".fbx":
        with path.open("rb") as stream:
            binary = stream.read(18).startswith(b"Kaydara FBX Binary")
        if binary:
            bpy.ops.import_scene.fbx(filepath=str(path), use_anim=False, use_image_search=False)
        else:
            # The original plant files are ASCII FBX, supported by the
            # native importer in Blender 5.
            bpy.ops.wm.fbx_import(filepath=str(path), use_anim=False)
    elif path.suffix.lower() == ".obj":
        bpy.ops.wm.obj_import(filepath=str(path))
    else:
        bpy.ops.import_scene.gltf(filepath=str(path))
    meshes = [obj for obj in bpy.context.scene.objects if obj.type == "MESH"]
    name = ("Alpine_" if alpine else "") + path.stem
    scan = path.stem.startswith(("Aset_", "Sctr_"))
    for i, obj in enumerate(meshes):
        # Keep the source topology. Tourmaline builds meshlets and LODs
        # after import, with the final placed scale available at cook time.
        bpy.context.view_layer.update()
        mesh = obj.evaluated_get(bpy.context.evaluated_depsgraph_get()).to_mesh()
        mesh.transform(obj.matrix_world)
        mesh.calc_loop_triangles()
        indices = np.array([t.loops[:] for t in mesh.loop_triangles]).ravel()
        corners = np.array([loop.vertex_index for loop in mesh.loops])
        pos = np.array([v.co[:] for v in mesh.vertices])[corners]
        normal = np.array([v.normal[:] for v in mesh.vertices])[corners]
        uv = np.array([v.uv[:] for v in mesh.uv_layers.active.data]) if mesh.uv_layers.active else None
        pos = pos[:, [0, 2, 1]] * [1, 1, -1]
        normal = normal[:, [0, 2, 1]] * [1, 1, -1]
        extent = np.ptp(pos, axis=0)
        if not len(indices) or np.max(extent) < 1.e-5 or not np.isfinite(pos).all():
            raise ValueError(f"Bad geometry in {path}")
        pos -= (pos.max(axis=0)+pos.min(axis=0))*.5
        pos[:, 1] -= pos[:, 1].min()
        pos /= max(extent)
        if scan and not (alpine or keep_uv):
            # Some recovered archives only have the mesh. Use box projection
            # with a tileable replacement material on those prototypes.
            faces = pos[indices].reshape(-1, 3, 3)
            axis = np.argmax(abs(np.cross(faces[:, 1]-faces[:, 0], faces[:, 2]-faces[:, 0])), axis=1)
            axes = np.array([[2, 1], [0, 2], [0, 1]])[axis]
            uv = np.take_along_axis(faces, axes[:, None, :], axis=2).reshape(-1, 2)*1.8
        else:
            if uv is None:
                raise ValueError(f"{path} requires a UV atlas")
            uv = uv[indices] * [1, -1] + [0, 1]
        rows = np.column_stack((pos[indices], normal[indices], uv)).astype("f")
        vertices, ids = np.unique(rows, axis=0, return_inverse=True)
        np.savez(target / f"{name}-{i}.npz", vertices=vertices,
                 indices=ids.ravel().astype("u4"), extentMetres=np.float32(metres*max(extent)))
        print("Prototype", name, i, len(ids)//3, metres*extent, flush=True)


if __name__ == "__main__":
    scans, models, cache = [Path(p).resolve() for p in sys.argv[sys.argv.index("--")+1:]]
    cache.mkdir(parents=True, exist_ok=True)
    # The forest plant layout uses the original atlas UVs. Start from
    # the full mesh and let the importer build its own LOD chain.
    herbs = [p for k in ("Fern", "Oxalis", "TallGrass") for p in scans.glob(k+"_Var*_LOD0.fbx")]
    for path in sorted(scans.glob("Aset_*_LOD4.*")) + sorted(herbs) + sorted(models.glob("*/*.gltf")):
        if path.suffix.lower() in {".fbx", ".obj", ".gltf"}:
            convert(path, cache)
    # Keep detailed windthrow and embedded stones independent of the
    # lowland/coastal palettes. Only source meshes go in this folder.
    for path in sorted((scans / "thicket").glob("Aset_*_LOD3.*")):
        if path.suffix.lower() in {".fbx", ".obj"}:
            (cache / "thicket").mkdir(exist_ok=True)
            convert(path, cache / "thicket")
    # Preserve authored UVs for the meadow plant cards. LOD0 rock and
    # driftwood geometry uses the replacement materials in island_population.
    for path in sorted((scans / "lake").glob("*_LOD0.*")):
        if path.suffix.lower() in {".fbx", ".obj"}:
            (cache / "lake").mkdir(exist_ok=True)
            convert(path, cache / "lake")
    # Preserve the source UV islands on scans with matching material
    # maps. Untextured neighbours use the replacement rock and bark sets.
    for section in ("wayside", "wayside/painted", "ledge/painted", "wash/painted", "bank/painted",
                    "strand/painted"):
        for path in sorted((scans / section).glob("*_LOD0.*")):
            if path.suffix.lower() in {".fbx", ".obj"}:
                (cache / section).mkdir(exist_ok=True, parents=True)
                convert(path, cache / section, keep_uv=section.endswith("/painted"))
    for section in ("", "cornice"):
        for path in sorted((scans / "alpine" / section).glob("Aset_rock_*_LOD3.*")):
            if path.suffix.lower() in {".fbx", ".obj"}:
                (cache / section).mkdir(exist_ok=True)
                convert(path, cache / section, alpine=True)
