"""Audit authored rock density in the flat, external-buffer island glTF.

Example:
    python tools/island_texels.py model/Island.gltf --eye -527 667 -10086 --radius 45
The report uses source texture dimensions. Resident GPU mips may be smaller.
The screen estimate assumes front-facing surfaces at the given range.
Pass --terrain to exclude triangles with no corner above the near bed.
"""
import argparse
import json
import math
from pathlib import Path
import re

import numpy as np
from PIL import Image


def jacobian(vertices, uv, indices, scale, texture_size):
    """World area, min and max texels/m for each nonzero-area triangle.

    In a local orthonormal basis the first edge is (length,0), the second
    (along,height). Invert that triangular basis and apply its inverse to
    both texture edges. The determinant preserves collapsed UVs as zero.
    """
    t = np.asarray(indices).reshape(-1, 3)
    v = np.asarray(vertices, dtype=float)[t] * scale
    p = np.asarray(uv, dtype=float)[t] * texture_size
    if not np.isfinite(v).all() or not np.isfinite(p).all():
        raise ValueError("Non-finite mesh")
    a, b = v[:, 1]-v[:, 0], v[:, 2]-v[:, 0]
    twice = np.linalg.norm(np.cross(a, b), axis=1)
    keep = twice > 1e-12
    a, b, p, twice = a[keep], b[keep], p[keep], twice[keep]
    length = np.linalg.norm(a, axis=1)
    along = np.sum(a*b, axis=1) / length
    u = (p[:, 1]-p[:, 0])/length[:, None]
    w = (p[:, 2]-p[:, 0]-along[:, None]*u)*(length/twice)[:, None]
    det = abs(u[:, 0]*w[:, 1]-u[:, 1]*w[:, 0])
    half = .5*np.sum(u*u + w*w, axis=1)
    high = np.sqrt(half + np.sqrt(np.maximum(0., half*half-det*det)))
    low = np.divide(det, high, out=np.zeros_like(det), where=high > 0.)
    return .5*twice, low, high


def metrics(area, low, high, target):
    if not len(area):
        raise ValueError("No non-degenerate triangles")
    order = np.argsort(low)
    cdf = np.cumsum(area[order])
    quantiles = low[order[np.searchsorted(cdf, cdf[-1]*np.array([.1, .5, .9]))]]
    def percentage(mask):
        return round(float(100*area[mask].sum()/cdf[-1]), 2)
    return dict(m2=round(float(cdf[-1]), 2), triangles=len(area),
                p10=round(float(quantiles[0]), 1), median=round(float(quantiles[1]), 1),
                p90=round(float(quantiles[2]), 1), under_percent=percentage(low < target),
                stretched_percent=percentage(high > 4.*low), collapsed_percent=percentage(low == 0.))


def pixel_demand(distance, vertical_fov=67., render_height=1620):
    """Central projected pixels per metre for one eye-space depth."""
    if distance <= 0 or not 0 < vertical_fov < 180 or render_height <= 0:
        raise ValueError("Invalid projected size")
    return .5 * render_height / (math.tan(math.radians(vertical_fov*.5))*distance)


def audit(path, eye, radius, select, render_height, vertical_fov, terrain=None):
    """The input is the Island.gltf written by nvforest_scene.Model."""
    from scipy.spatial.transform import Rotation
    if terrain is not None:
        from forest_descent import load_height
        from island_population import near_ground
        h = load_height(terrain)
        effects = json.loads((terrain/"world.effects").read_bytes())
        bumps = .01*effects.get("snowBumpsCm", 0.)
        sea = effects.get("waterLevel", 29.)
    doc = json.loads(path.read_bytes())
    buf, = doc["buffers"]

    def source(uri):
        file = (path.parent / uri).resolve()
        if file.parent != path.parent.resolve():
            raise ValueError("Expected a sibling image or buffer")
        return file

    blob = np.memmap(source(buf["uri"]), mode="r", dtype="u1")
    if len(blob) != buf["byteLength"]:
        raise ValueError("Mismatched geometry blob")

    def get(index, kind):
        data = doc["accessors"][index]
        view = doc["bufferViews"][data["bufferView"]]
        dtype, size = {"SCALAR": (5125, 1), "VEC3": (5126, 3), "VEC2": (5126, 2)}[kind]
        if (data["type"] != kind or data["componentType"] != dtype or "sparse" in data
                or data.get("normalized") or view.get("byteStride", size*4) != size*4
                or view["buffer"] != 0 or data.get("byteOffset", 0) + data["count"]*size*4 > view["byteLength"]):
            raise ValueError("Expected packed island attributes")
        start = view.get("byteOffset", 0) + data.get("byteOffset", 0)
        return np.frombuffer(blob, "<u4" if size == 1 else "<f4", count=size*data["count"],
                             offset=start).reshape(-1, size)

    sizes = {}
    matcher = re.compile(select, re.IGNORECASE)
    records = []
    root, = doc["scenes"][0]["nodes"]
    # The export basis is cancelled by the importer. Island cameras are
    # already in the coordinates of the Forest node's children.
    parent = doc["nodes"][root]
    if parent.get("name") != "Forest" or parent.get("rotation") != [0, 1, 0, 0]:
        raise ValueError("Expected the Forest export root")
    for idx in parent["children"]:
        node = doc["nodes"][idx]
        if "matrix" in node or "children" in node:
            raise ValueError("Expected flat TRS instances")
        if "mesh" not in node:
            continue
        mesh = doc["meshes"][node["mesh"]]
        prim, = mesh["primitives"]
        mat = doc["materials"][prim["material"]]
        if not matcher.search(mat["name"] + " " + mesh["name"]):
            continue
        translation = node.get("translation", [0., 0., 0.])
        scale = np.asarray(node.get("scale", [1., 1., 1.]))
        attr = prim["attributes"]
        box = doc["accessors"][attr["POSITION"]]
        # Check the model bound too. Some procedural rocks bake the origin
        # into the vertices. A pivot-only filter loses those meshes entirely.
        bound = np.linalg.norm(np.maximum(np.abs(box["min"]), np.abs(box["max"]))*scale)
        if math.dist(translation, eye) > radius + bound:
            continue
        pos = get(attr["POSITION"], "VEC3")
        rotation = Rotation.from_quat(node.get("rotation", [0., 0., 0., 1.]))
        local_eye = rotation.inv().apply(np.asarray(eye)-translation)
        ranges = np.linalg.norm(pos*scale-local_eye, axis=1)
        distance = float(ranges.min())
        if distance > radius:
            continue
        uv = get(attr["TEXCOORD_0"], "VEC2")
        indices = get(prim["indices"], "SCALAR")
        if terrain is not None:
            v = rotation.apply(pos*scale) + translation
            exposed = v[:, 1] > near_ground(h, v[:, ::2], bumps, sea)
            if not np.any(exposed):
                continue
            distance = float(ranges[exposed].min())
            if distance > radius:
                continue
            triangles = indices.reshape(-1, 3)
            indices = triangles[exposed[triangles].any(axis=1)]
        target = pixel_demand(max(distance, .1), vertical_fov, render_height)
        channels = {"color": mat["pbrMetallicRoughness"]["baseColorTexture"]}
        if "normalTexture" in mat:
            channels["normal"] = mat["normalTexture"]
        stats = {}
        for channel, ref in channels.items():
            uri = doc["images"][doc["textures"][ref["index"]]["source"]]["uri"]
            if uri not in sizes:
                with Image.open(source(uri)) as im:
                    sizes[uri] = im.size
            size = sizes[uri]
            if size not in stats:
                stats[size] = metrics(*jacobian(pos, uv, indices, scale, size), target)
            records.append(dict(name=node["name"], mesh=mesh["name"], channel=channel, image=uri,
                                size=size, vertex_distance=round(distance, 3),
                                target=round(target, 1), **stats[size]))
    return sorted(records, key=lambda x:x["vertex_distance"])


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("gltf", type=Path)
    cli.add_argument("--eye", type=float, nargs=3, required=True)
    cli.add_argument("--radius", type=float, default=30.)
    cli.add_argument("--match", default="rock|stone|granite|cliff|strata|scarp|talus")
    cli.add_argument("--render-height", type=int, default=1620)
    cli.add_argument("--vfov", type=float, default=67.)
    cli.add_argument("--terrain", type=Path, help="Island terrain directory for the exposed-face estimate")
    params = cli.parse_args()
    print(json.dumps(audit(params.gltf, params.eye, params.radius, params.match, params.render_height,
                           params.vfov, params.terrain), indent=2, allow_nan=False))
