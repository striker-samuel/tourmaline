"""Reconstruct exposed rock backs for the island's box-projected scan library.

Run in Blender after island_prototypes.py. Pass the original prototype
directory and a separate output directory after --. Only changed prototypes
are written. Preserve the originals, including their source atlas UVs.
"""
import sys
from pathlib import Path

import numpy as np


def welded_boundary(vertices, indices):
    """Identify open edges after joining vertices split along UV seams."""
    points, mapping = np.unique(vertices[:, :3], return_inverse=True, axis=0)
    faces = mapping.ravel()[indices.reshape(-1, 3)]
    edges = np.vstack([faces[:, pair] for pair in ((0, 1), (1, 2), (2, 0))])
    _, first, counts = np.unique(np.sort(edges, axis=1), return_index=True,
                                 return_counts=True, axis=0)
    boundary = edges[first[counts == 1]]
    return points, faces, boundary, counts


def rim_samples(vertices, indices):
    """Probe the open scan edges, including the spans between endpoints."""
    points, _, edges, _ = welded_boundary(vertices, indices)
    a, b = points[edges[:, 0]], points[edges[:, 1]]
    return np.vstack([a+(b-a)*t for t in (0., .25, .5, .75, 1.)])


def rock_shell(vertices, indices):
    """Return a closed volume for voxelization, or None for a buried opening.

    The point map welds split UV seams before detecting the scan boundary.
    The missing face can be almost upright, so use the sum of area vectors
    rather than the global vertical. Return the scanned relief around the
    opening plane with a small lip and a thicker core.
    """
    points, faces, boundary, counts = welded_boundary(vertices, indices)
    if not len(boundary):
        return None
    rim = points[np.unique(boundary)]
    buried = rim[:, 1].max() - points[:, 1].min() < .39 * np.ptp(points[:, 1])
    if counts.max() == 2 and buried:
        return None
    a, b, c = points[faces].transpose(1, 0, 2)
    axis = np.cross(b-a, c-a).sum(axis=0)
    length = np.linalg.norm(axis)
    if length < 1.e-6:
        raise ValueError("Cannot determine the open side of this rock scan")
    axis /= length
    relief = (points - rim.mean(axis=0)) @ axis
    # Keep a continuous return at the cut even on jagged boundaries.
    # A finite span lets the voxelizer resolve the wall at grazing angles.
    # A non-manifold scan open only at the foot just needs a solid base.
    # Keep its original height profile.
    if buried:
        offset = .04 + np.maximum(relief, 0.)
    else:
        offset = .07 + 1.65 * np.maximum(relief, 0.)
    back = points - offset[:, None] * axis
    n = len(points)
    left, right = boundary.T
    shell = np.vstack([faces, faces[:, ::-1]+n,
                       np.column_stack([right, left, left+n]),
                       np.column_stack([left+n, right+n, right])])
    return np.vstack([points, back]), shell


def remesh(points, faces, budget):
    """Resolve overhang intersections in a solid grid before meshoptimizer."""
    import bpy
    bpy.ops.wm.read_factory_settings(use_empty=True)
    mesh = bpy.data.meshes.new("Rock")
    mesh.from_pydata(points.tolist(), [], faces.tolist())
    mesh.update()
    obj = bpy.data.objects.new("Rock", mesh)
    bpy.context.collection.objects.link(obj)
    bpy.context.view_layer.objects.active = obj
    obj.select_set(True)
    mesh.remesh_voxel_size = float(np.ptp(points, axis=0).max()) / 144
    mesh.use_remesh_preserve_volume = True
    bpy.ops.object.voxel_remesh()
    mesh.calc_loop_triangles()
    if not len(mesh.loop_triangles):
        raise ValueError("Empty volume after rock remesh")
    decimate = obj.modifiers.new("Retain silhouette", "DECIMATE")
    decimate.ratio = min(1., budget / len(mesh.loop_triangles))
    bpy.ops.object.modifier_apply(modifier=decimate.name)
    mesh.calc_loop_triangles()
    pos = np.array([v.co[:] for v in mesh.vertices])
    normal = np.array([v.normal[:] for v in mesh.vertices])
    tri = np.array([t.vertices[:] for t in mesh.loop_triangles])
    # Tiny isolated shards can survive a voxel union. A single prop
    # should contain only the largest connected stone.
    pos, normal, tri = main_component(pos, normal, tri)
    # The placement rules measure scale along the longest axis with the
    # origin on the underside. Keep that contract even after thickening.
    pos -= (pos.max(axis=0) + pos.min(axis=0)) * .5
    pos[:, 1] -= pos[:, 1].min()
    pos /= np.ptp(pos, axis=0).max()
    # Assign fresh box UVs to the new topology, including the return.
    a, b, c = pos[tri].transpose(1, 0, 2)
    axis = np.argmax(abs(np.cross(b-a, c-a)), axis=1)
    axes = np.array([[2, 1], [0, 2], [0, 1]])[axis]
    uv = np.take_along_axis(pos[tri], axes[:, None, :], axis=2).reshape(-1, 2) * 1.8
    rows = np.column_stack((pos[tri.ravel()], normal[tri.ravel()], uv)).astype("f")
    vertices, indices = np.unique(rows, axis=0, return_inverse=True)
    return vertices, indices.ravel().astype("u4")


def main_component(pos, normal, tri):
    """Keep the largest connected set, remapping the indices after removal."""
    neighbors = [[] for _ in pos]
    for a, b, c in tri:
        neighbors[a].extend((b, c))
        neighbors[b].extend((a, c))
        neighbors[c].extend((a, b))
    labels = np.full(len(pos), -1)
    for i in range(len(pos)):
        if labels[i] >= 0:
            continue
        todo = [i]
        labels[i] = i
        while todo:
            for j in neighbors[todo.pop()]:
                if labels[j] == -1:
                    labels[j] = i
                    todo.append(j)
    keep = labels == np.bincount(labels).argmax()
    return pos[keep], normal[keep], (np.cumsum(keep) - 1)[tri[keep[tri[:, 0]]]]


def build(source, target):
    if source.resolve() == target.resolve():
        raise ValueError("Use a separate prototype cache")
    target.mkdir(exist_ok=True, parents=True)
    for path in sorted(source.glob("Aset_rock_*.npz")):
        with np.load(path, allow_pickle=False) as data:
            indices = data["indices"]
            shell = rock_shell(data["vertices"], indices)
        if shell is None:
            continue
        v, t = remesh(*shell, max(2400, len(indices)//3))
        np.savez(target / path.name, vertices=v, indices=t)
        print(path.name, len(indices)//3, "to", len(t)//3, flush=True)


if __name__ == "__main__":
    build(*(Path(p) for p in sys.argv[sys.argv.index("--")+1:]))
