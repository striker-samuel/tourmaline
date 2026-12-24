#!/usr/bin/env python3
# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Convert the extracted NVIDIA 20261112 forest pack to a Tourmaline source project."""

import argparse
import itertools
import json
import math
import os
import shutil
import struct
import subprocess
import uuid
from pathlib import Path

os.environ.setdefault("OPENCV_IO_ENABLE_OPENEXR", "1")
import cv2
import numpy as np


def read(path):
    return json.loads(path.read_text(encoding="utf-8-sig"))


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def png(path, image):
    if not cv2.imwrite(str(path), image):
        raise OSError(path)


def load_maps(source, scene):
    geo = scene["terrain"]["geometry"]
    if geo["terrainsizex"] != 5000 or geo["terrainsizey"] != 5000:
        raise ValueError("This importer targets NVIDIA's 5 km forest")
    maps = geo["maps"]

    def load(name):
        p = source / name
        img = cv2.imread(str(p), cv2.IMREAD_UNCHANGED)
        if img is None or img.shape != (8192, 8192):
            raise ValueError(p)
        return img

    height = load(maps["height"]["file"])
    if height.dtype != np.float32 or not np.isfinite(height).all():
        raise ValueError("Expected finite EXR heights in metres")
    height -= height.min()

    def density(level):
        raw = load(maps[level + "VegetationDensityMap"])
        if raw.dtype != np.uint16:
            raise ValueError("Expected 16-bit planting densities")
        return (raw >> 8).astype("u1")

    large = density("high")
    medium = np.maximum(large, density("medium"))
    low = np.maximum(medium, density("low"))
    return height, {"large": large, "medium": medium, "small": low, "groundcover": low}


def valley_course():
    """Author a headwater pool and outlet in the saddle above the west slope.

    The pack labels wet soil, not open water. These are world-space survey
    points for this heightfield, downstream in X, Y, Z, wetted width.
    """
    controls = np.array(
        [
            [892, 639, 1347, 5],
            [870, 637.4, 1354, 19],
            [848, 637, 1361, 49],
            [817, 636.95, 1371, 62],
            [798, 636.9, 1377, 46],
            [775, 636.8, 1385, 16],
            [752, 636.5, 1390, 9],
            [733, 636.3, 1398, 13],
            [716, 636.1, 1414, 11],
            [699, 635.8, 1420, 7],
            [680, 635.3, 1423, 13],
            [654, 634.5, 1441, 11],
            [639, 634.1, 1443, 8],
            [621, 633.4, 1438, 13],
            [598, 631.1, 1442, 9],
            [575, 626.1, 1436, 8],
            [550, 618, 1418, 10],
            [525, 611, 1415, 7],
            [503, 602, 1409, 6],
            [480, 587, 1409, 3],
        ]
    )
    # A gentle curve keeps adjacent miters from folding over each other.
    x = np.arange(892, 479, -4)
    points = np.column_stack([np.interp(-x, -controls[:, 0], v) for v in controls.T])
    kernel = np.array([1, 4, 6, 4, 1]) / 16
    for col in (1, 2, 3):
        points[:, col] = np.convolve(
            np.pad(points[:, col], 2, mode="edge"), kernel, "valid"
        )
    return points


def cut_river(height, density, points):
    """Modify only the channel footprint. Return a local bank mask for painting."""
    pitch = 5000 / height.shape[0]
    pad = points[:, 3].max() * 0.5 + 24
    xz = points[:, [0, 2]]
    lo = np.maximum(0, np.floor((xz.min(axis=0) - pad + 2500) / pitch).astype(int))
    hi = np.minimum(
        height.shape[0], np.ceil((xz.max(axis=0) + pad + 2500) / pitch).astype(int)
    )
    roi = np.s_[lo[1] : hi[1], lo[0] : hi[0]]
    x = (np.arange(lo[0], hi[0]) + 0.5) * pitch - 2500
    z = ((np.arange(lo[1], hi[1]) + 0.5) * pitch - 2500)[:, None]
    distance = np.full(height[roi].shape, np.inf)
    level = np.zeros_like(distance)
    radius = np.zeros_like(distance)
    for a, b in itertools.pairwise(points):
        dx, dy, dz, dw = b - a
        # Restrict the projection to the box around this reach.
        l, r = np.searchsorted(x, [min(a[0], b[0]) - pad, max(a[0], b[0]) + pad])
        cols = np.s_[:, l:r]
        u, v = x[l:r] - a[0], z - a[2]
        t = np.clip((u * dx + v * dz) / (dx * dx + dz * dz), 0, 1)
        d = np.hypot(u - t * dx, v - t * dz)
        nearer = d < distance[cols]
        distance[cols][nearer] = d[nearer]
        level[cols][nearer] = a[1] + t[nearer] * dy
        radius[cols][nearer] = (a[3] + t[nearer] * dw) * 0.5
    # Uneven banks hide the ribbon's straight sides. Bury both end caps.
    irregular = (
        0.65 * np.sin(x * 0.48 + z * 0.67)
        + 0.38 * np.sin(x * 1.65 - z)
        + 0.8 * np.cos(x * 0.34 - z * 0.41)
    )
    edge = distance - radius + irregular
    end = np.minimum(points[0, 0] - x, x - points[-1, 0])
    edge = np.maximum(edge, 5 - end)
    depth = np.clip(1.05 + radius * 0.14, 1.25, 5)
    bank = np.clip(edge * 0.55, -depth, 2.9)
    fade = np.clip((edge - 5) / 13, 0, 1)
    fade = fade * fade * (3 - 2 * fade)
    height[roi] = level + bank + (height[roi] - level - bank) * fade
    # Break the treeline into clearings. Mature trees stand farther back
    # than saplings, leaving the meanders visible from the valley walls.
    clearing = 0.5 + 0.25 * np.sin(x / 29 + z / 47) + 0.25 * np.cos(z / 17 - x / 43)
    for category, margin, extent in (
        ("large", 15, 15),
        ("medium", 5, 6),
        ("small", 2, 2),
    ):
        field = density[category][roi]
        fade = np.clip((edge - margin - extent * clearing) / extent, 0, 1)
        field[:] = field * fade**2
    return roi, np.uint8(255 * np.clip((6 - edge) / 6, 0, 1))


def river_blob(points):
    # Extend the ribbon under the banks. Depth testing cuts out the
    # irregular shoreline in both the depth prepass and main pass.
    flow = np.asarray(points, dtype="<f4").copy()
    flow[:, 3] += 8
    return struct.pack("<4sIff", b"TRV1", len(flow), 1.35, 0.38) + flow.tobytes()


def mosaic_paint(path, blocks=32, side=256):
    """Author blended woodland habitats on a continuous, world-space field."""
    rows = (("Meadow", 0, 0), ("Heath", 255, 0), ("Wetland", 0, 255),
            ("Copper ridge", 238, 0), ("Lime glade", 60, 16), ("Cedar hollow", 0, 241))
    with path.open("wb") as stream:
        stream.write(struct.pack("<4sIIB3B", b"ECO2", blocks, side, len(rows), 0, 1, 2))
        for name, heath, wet in rows:
            stream.write(bytes([len(name)]) + name.encode("ascii") + bytes([heath, wet]))
        # Sample at mask resolution. Quantize the mix, not the coordinates.
        # Each horizontal run is shared by the GPU mask cook and tree tint bake.
        step = 5000 / (side * blocks)
        axis = (np.arange(side * blocks) + 0.5) * step - 2500
        run = np.dtype([("n", "<u4"), ("ids", "u1", 4), ("weights", "u1", 4)])
        for tz in range(blocks):
            z = axis[tz * side:(tz + 1) * side, None]
            for tx in range(blocks):
                x = axis[tx * side:(tx + 1) * side]
                field = (0.85 * np.sin(x / 47 + z / 91 + 0.7 * np.cos(z / 39))
                         + 0.55 * np.sin(z / 23 - x / 35) + 0.22 * np.cos(x / 14 + z / 28))
                band = np.rint(16 * np.clip(field, -1, 1)).astype("i").ravel()
                start = np.r_[0, np.flatnonzero(np.diff(band)) + 1]
                v = band[start]
                records = np.zeros(len(v), dtype=run)
                records["n"] = np.diff(np.r_[start, band.size])
                records["ids"][:, 0] = 4
                records["ids"][:, 1] = np.where(v < 0, 3, 5)
                # Leave 16% of the original road and stream-bank response.
                records["weights"][:, 1] = np.rint(np.abs(v) * 214 / 16)
                records["weights"][:, 0] = 214 - records["weights"][:, 1]
                stream.write(struct.pack("<I", band.size))
                stream.write(records.tobytes())


def mosaic_rules(meshes, uri, *, canopy_rows="3 4 5"):
    """Bind the placement outputs to their painted habitat and actual footprint."""
    groups = {}
    for i, mesh in enumerate(meshes):
        name = mesh["name"]
        if name.startswith("Prototype_"):
            rule = ("GPU canopy", canopy_rows)
        elif "_habitat" in name:
            zone = int(name.rsplit("_habitat", 1)[1])
            rule = ("Detailed trees", str(3 + zone))
        elif name.startswith("Grove_"):
            rule = ("Layered branches" if name.endswith("_1") else "Canopy", "3 4 5")
        elif name in ("Fern_B", "Nettles_A"):
            rule = ("Hollow understory", "4 5")
        else:
            rule = ("Ground cover and rocks", "3 4 5")
        op = "canopy" if name.startswith("Prototype_") else "placed"
        groups.setdefault(rule, []).append(f'{op} "{uri}#mesh.{i}/prim.0"')
    lines = ["ecotopes1"]
    for (name, rows), members in groups.items():
        lines.append(f'rule "{name}" {rows}')
        lines.extend(members)
    return "\n".join(lines) + "\n"


def apply_ecotope_paint(path, attr, side=256):
    """Apply indexed paint to the forest's BGR habitat map before sampling tree roots."""
    if not path.exists():
        return
    with path.open("rb") as stream:
        def take(n):
            data = stream.read(n)
            if len(data) != n:
                raise ValueError(f"Truncated ecotope paint in {path}")
            return data

        magic, blocks, width, count = struct.unpack("<4sIIB", take(13))
        if (magic not in (b"ECO1", b"ECO2") or count > 32 or
                (magic == b"ECO1" and count < 3) or width != side or
                attr.shape[:2] != (blocks * side, blocks * side)):
            raise ValueError(f"Ecotope table does not match terrain in {path}")
        if magic == b"ECO2" and any(i != 255 and i >= count for i in take(3)):
            raise ValueError("Invalid source mask binding")
        palette = np.zeros((count, 2), "i")
        for i in range(count):
            length = take(1)[0]
            if not length:
                raise ValueError("Invalid ecotope row name")
            take(length).decode("utf-8")
            palette[i] = tuple(take(2))
            if palette[i].sum() > 255:
                raise ValueError("Invalid ecotope surface mix")
        for tile in range(blocks * blocks):
            size = struct.unpack("<I", take(4))[0]
            if size == 0:
                continue
            if size != side * side:
                raise ValueError("Invalid ecotope tile size")
            paint = np.empty((size, 8), "u1")
            start = 0
            while start < size:
                n = struct.unpack("<I", take(4))[0]
                if not 0 < n <= size - start:
                    raise ValueError("Invalid ecotope run")
                paint[start:start+n] = np.frombuffer(take(8), dtype="u1")
                start += n
            ids, weights = paint[:, :4], paint[:, 4:].astype("i")
            remaining = 255 - weights.sum(1)
            if ids.max() >= count or remaining.min() < 0:
                raise ValueError("Invalid ecotope index or weight")
            z, x = divmod(tile, blocks)
            area = attr[z * side:(z + 1) * side, x * side:(x + 1) * side]
            base = area[:, :, [2, 0]].reshape(-1, 2).astype("i")
            base[:, 1] = np.minimum(base[:, 1], 255 - base[:, 0])
            resolved = (palette[ids] * weights[:, :, None]).sum(1)
            resolved = (resolved + base * remaining[:, None] + 127) // 255
            resolved[:, 1] = np.minimum(resolved[:, 1], 255 - resolved[:, 0])
            area[:, :, [2, 0]] = resolved.reshape(side, side, 2)
        if stream.read(1):
            raise ValueError(f"Unexpected data after ecotope tiles in {path}")


def habitat_map(source, scene, banks):
    """The same heath and wetland weights feed terrain and tree pigmentation."""
    spec = scene["terrain"]["geometry"]["maps"]["attributes"]
    path = source / next(m["file"] for m in spec if m["channels"].get("r") == "road")
    attr = cv2.imread(str(path), cv2.IMREAD_COLOR)
    attr = cv2.resize(attr, (8192, 8192), interpolation=cv2.INTER_AREA)
    roi, wetness = banks
    attr[roi][:, :, 0] = np.maximum(attr[roi][:, :, 0], wetness)
    attr[roi][:, :, 2] = np.minimum(attr[roi][:, :, 2], 255 - wetness)
    return attr


def terrain(folder, source, scene, height, density, attr):
    folder.mkdir(parents=True, exist_ok=True)
    span = float(height.max())
    write(
        folder / "terrain.meta",
        f"""baseY=0
range={span}
worldSize=5000
originX=-2500
originZ=-2500
hTileSize=625
hRes=1024
gBlock=156.25
packing=rg16
palette.ground.base=68733f,0.93
palette.ground.red=8b7854,0.84
palette.ground.blue=3d4c32,0.62
palette.water.base=304442,0.86
palette.water.red=394540,0.8
palette.water.blue=263e40,0.95
palette.shallows.base=827958,0.58
palette.shallows.red=907258,0.58
palette.shallows.blue=75634f,0.52
""",
    )
    # OpenCV writes BGRA. Height bytes occupy R and G in the source.
    for z in range(8):
        for x in range(8):
            heights = height[z * 1024 : (z + 1) * 1024, x * 1024 : (x + 1) * 1024]
            q = np.rint(heights * (65535 / span)).astype("u2")
            image = np.zeros((1024, 1024, 4), dtype="u1")
            image[:, :, 2], image[:, :, 1] = q >> 8, q & 255
            png(folder / f"h_{x:02}_{z:02}.png", image)
    for z in range(32):
        for x in range(32):
            region = np.s_[z * 256 : (z + 1) * 256, x * 256 : (x + 1) * 256]
            wet, _, road = cv2.split(attr[region])
            # Cliff material comes from geometric slope. Keep the
            # trail channel available for pebbles on flatter ground.
            bare = road
            mask = cv2.merge(
                [
                    np.minimum(wet, 255 - bare),
                    density["groundcover"][region],
                    bare,
                    np.full_like(bare, 255),
                ]
            )
            png(folder / f"m_{x:02}_{z:02}.png", mask)
    print("Wrote 8192-square terrain and world channels", flush=True)


def mip_chain(stream, rgba, *, srgb=False):
    """Write all mip levels in terrain_surfaces.h order. Average albedo in linear space."""
    if srgb:
        rgb = rgba[:, :, :3] / np.float32(255)
        rgba = rgba.astype("f")
        rgba[:, :, :3] = np.where(
            rgb <= 0.04045, rgb / 12.92, ((rgb + 0.055) / 1.055) ** 2.4
        )
    while True:
        if srgb:
            rgb = rgba[:, :, :3]
            out = np.empty(rgba.shape, "u1")
            out[:, :, :3] = np.rint(
                255
                * np.where(
                    rgb <= 0.0031308, rgb * 12.92, 1.055 * rgb ** (1 / 2.4) - 0.055
                )
            )
            out[:, :, 3] = np.rint(rgba[:, :, 3])
        else:
            out = rgba
        stream.write(out.tobytes())
        if len(rgba) == 1:
            return
        rgba = cv2.resize(rgba, (len(rgba) // 2,) * 2, interpolation=cv2.INTER_AREA)


def surfaces(folder, source, scene, points, species, height):
    """World colour and sky occlusion, followed by four repeating material pairs."""

    def load(name, side, color=False):
        img = cv2.imread(
            str(source / name), cv2.IMREAD_COLOR if color else cv2.IMREAD_GRAYSCALE
        )
        if img is None:
            raise ValueError(name)
        img = cv2.resize(img, (side, side), interpolation=cv2.INTER_AREA)
        return cv2.cvtColor(img, cv2.COLOR_BGR2RGB) if color else img

    maps = scene["terrain"]["geometry"]["maps"]
    overview = load(maps["albedo"], 2048, True)
    # Broad sky occlusion from concave terrain and canopy footprint. Sun
    # shadows are evaluated separately by the renderer as the light moves.
    h = cv2.resize(height, (2048, 2048), interpolation=cv2.INTER_AREA)
    ao = np.clip(1 - (cv2.GaussianBlur(h, (0, 0), 6) - h) * 0.035, 0.52, 1)
    for category, width, strength in (("large", 1.65, 4.7), ("medium", 0.85, 1.35)):
        trees = points[np.isin(points[:, 3], species[category])]
        x, z = ((trees[:, [0, 2]] / 5000 + 0.5) * 2048).astype("i").T
        canopy = np.zeros_like(ao)
        np.add.at(canopy, (z, x), trees[:, 5])
        ao *= 0.28 + 0.72 * np.exp(-strength * cv2.GaussianBlur(canopy, (0, 0), width))

    materials = scene["terrain"]["materials"]
    road = Path(materials["road"]) / "dry"
    path = {
        key: road / ("forest_rocky_path_" + suffix)
        for key, suffix in (
            ("basecolor", "Base_Color.jpg"),
            ("displacement", "Height.png"),
            ("normal", "Normal.jpg"),
            ("roughness", "Roughness.jpg"),
            ("occlusion", "Ambient_Occlusion.jpg"),
        )
    }
    layers = [
        materials["lowVegetation"]["variants"]["dry"],
        path,
        materials["ground"]["variants"]["wet"],
        materials["rock"]["variants"]["strata"],
    ]
    with (folder / "surfaces.bin").open("wb") as stream:
        stream.write(b"TSF1")
        mip_chain(stream, np.dstack((overview, (ao * 255).astype("u1"))), srgb=True)
        for layer in layers:
            color = load(layer["basecolor"], 1024, True)
            normal = load(layer["normal"], 1024, True)
            rough = load(layer["roughness"], 1024)
            cavity = load(layer["occlusion"], 1024)
            displacement = load(layer["displacement"], 1024)
            mip_chain(stream, np.dstack((color, rough)), srgb=True)
            mip_chain(stream, np.dstack((normal[:, :, :2], displacement, cavity)))


def sample(height, x, z):
    """Match the editor's centred, bilinear height samples."""
    ix = np.clip((x / 5000 + 0.5) * 8192 - 0.5, 0, 8190.999)
    iz = np.clip((z / 5000 + 0.5) * 8192 - 0.5, 0, 8190.999)
    u, v = np.int32(ix), np.int32(iz)
    a, b = ix - u, iz - v
    return (height[v, u] * (1 - a) + height[v, u + 1] * a) * (1 - b) + (
        height[v + 1, u] * (1 - a) + height[v + 1, u + 1] * a
    ) * b


def camera(scene, height):
    eye = np.array(scene["camera"]["eye"])
    ray = np.array(scene["camera"]["ctr"]) - eye
    ray = ray / np.linalg.norm(ray)
    # The orbit pivot must lie on the source heightfield. Use the first
    # crossing of the authored view ray, keeping the original eye.
    for distance in np.arange(2, 2500, 0.1):
        x, y, z = eye + ray * distance
        if sample(height, x, z) >= y:
            yaw = math.degrees(math.atan2(-ray[0], -ray[2]))
            return f"{x} {z} {distance} {yaw} {math.degrees(math.asin(ray[1]))}"
    raise ValueError("Forest camera does not meet the heightfield")


def crown_shell(bounds, coords):
    """Four inclined, outward-facing foliage projections around a shared trunk."""
    lo, hi = bounds
    width = np.mean(hi[:2] - lo[:2])
    vertices, uv = [], []
    for axis in (0, 1):
        for face in (-1, 1):
            # Tilt toward the trunk to keep the silhouette from above.
            corners = np.array([[0, 1], [1, 1], [1, 0], [0, 0]], dtype="f")
            quad = np.zeros((4, 3))
            quad[:, 1] = hi[2] - corners[:, 1] * (hi[2] - lo[2])
            quad[:, axis * 2] = (corners[:, 0] - 0.5) * width * 1.14
            quad[:, 2 - axis * 2] = face * width * (0.25 * corners[:, 1] - 0.18)
            # Back faces are culled. Preserve the lighting normals
            # around the crown instead of flipping them at the crossing.
            order = [0, 1, 2, 3] if face == 1 - 2 * axis else [1, 0, 3, 2]
            vertices.extend(quad[order])
            uv.extend(coords[axis][order])
    return vertices, uv


def wind_channels(height, tip, habitat):
    """Pack height above root, compliance, heath-to-wetland tint and coverage."""
    h, t, e = np.broadcast_arrays(height, tip, habitat)
    return np.stack((np.sqrt(np.clip(h / 48, 0, 1)), np.clip(t, 0, 1),
                     np.clip(e, 0, 1), np.ones_like(h)), axis=-1).astype("f")


def crown_detail(coverage, green):
    """Extract bands that survive minification into a 15-60 pixel crown."""
    signal = coverage * (0.56 + green.astype("f") / 255)
    local = cv2.GaussianBlur(signal, (0, 0), 5.0)
    broad = cv2.GaussianBlur(signal, (0, 0), 18.0)
    return np.clip((local - broad) * 3.8, -0.65, 0.48)


def plant_atlas(plants, folder, layered):
    """Build matching UV tables for distant crowns and nearby sliced models."""
    cols, size = (16, 256) if layered else (8, 512)
    atlas = np.zeros((4096, 4096, 4), dtype="u1")
    normals = np.empty((4096, 4096, 3), "u1")
    normals[:] = (255, 128, 128)
    planes, coords, slot = [], [], 0
    for bounds, views in plants:
        lo, hi = bounds
        positions, uvs = [], []
        for axis, layers in enumerate(views):
            cross = 1 - axis
            if not layered:
                merged = layers[0].copy()
                for layer in layers[1:]:
                    valid = layer[:, :, 3] != 0
                    merged[valid] = layer[valid]
                layers = [merged]
            for i, layer in enumerate(layers):
                # Downsample premultiplied and dilate edge colour into transparent
                # texels so bilinear filtering doesn't leave a black fringe.
                img = cv2.resize(
                    layer, (size - 8, size - 8), interpolation=cv2.INTER_AREA
                )
                a = img[:, :, 3:4].astype("f")
                rgb = img[:, :, :3].astype("f") * (255 / np.maximum(a, 1))
                rgb = np.clip(rgb, 0, 255).astype("u1")
                img[:, :, :3] = np.where(
                    a > 0, rgb, cv2.dilate(rgb, np.ones((5, 5), "u1"))
                )
                # Preserve openings between branches. Small and large crown
                # gradients make leaf clusters respond to the scene light.
                coverage = a[:, :, 0] / 255
                fine = cv2.GaussianBlur(coverage, (0, 0), 1.45)
                coarse = cv2.GaussianBlur(coverage, (0, 0), size / 54)
                relief = 2.8 * fine + size * 0.035 * coarse
                opacity = coverage * 1.18
                if not layered:
                    # At small screen sizes a binary union fills nearly every
                    # hole. Emphasize branch-scale gaps and retain the stem.
                    branch = crown_detail(coverage, img[:, :, 1])
                    relief += 12.0 * branch
                    opacity = coverage * np.clip(0.75 + branch, 0.12, 1.22)
                    bark = img[:, :, 2] >= img[:, :, 1]
                    opacity[bark] = coverage[bark] * 1.18
                gy, gx = np.gradient(relief)
                tangent = np.dstack((np.ones_like(gx), gy, -gx))
                tangent /= np.linalg.norm(tangent, axis=2, keepdims=True)
                modulation = (1.13 - 0.32 * coarse + 0.57 * (fine - coarse))[:, :, None]
                if not layered:
                    modulation *= np.clip(1.05 + branch[:, :, None] * 0.92, 0.57, 1.44)
                    # Mimic the shade of the upper canopy on the lower boughs.
                    modulation *= np.linspace(1.38, 0.82, len(img))[:, None, None]
                img[:, :, :3] = np.clip(img[:, :, :3] * modulation, 0, 255)
                img[:, :, 3] = np.minimum(opacity * 255, 255)
                u, v = (slot % cols) * size + 4, (slot // cols) * size + 4
                atlas[v : v + size - 8, u : u + size - 8] = img
                normals[v : v + size - 8, u : u + size - 8] = (tangent + 1) * 127.5
                slot += 1
                corners = np.array([[0, 1], [1, 1], [1, 0], [0, 0]], dtype="f")
                uvs.append((corners * (size - 8) + [u, v]) / 4096)
                if not layered:
                    continue
                vertices = np.zeros((4, 3))
                vertices[:, 1] = hi[2] - corners[:, 1] * (hi[2] - lo[2])
                vertices[:, axis * 2] = lo[axis] + corners[:, 0] * (hi[axis] - lo[axis])
                vertices[:, cross * 2] = lo[cross] + (i + 0.5) * (
                    hi[cross] - lo[cross]
                ) / len(layers)
                positions.extend(vertices)
        if not layered:
            positions, uvs = crown_shell(bounds, uvs)
        planes.append(positions)
        coords.append(np.vstack(uvs))
    label = "Branches" if layered else "Canopy"
    from vegetation_textures import write_set

    write_set(folder / label, atlas, tile_size=size, normal=normals)
    return np.array(planes, "f"), np.array(coords, "f")


class Model:
    def __init__(self, path, *, canopy=True):
        self.path = path
        self.doc = {
            "asset": {"version": "2.0", "generator": "Tourmaline forest importer"},
            "scene": 0,
            "scenes": [{"nodes": []}],
            "nodes": [],
            "meshes": [],
            "accessors": [],
            "bufferViews": [],
            "images": [],
            "textures": [],
            "materials": [],
        }
        self.blob = path.with_suffix(".bin").open("wb")
        if not canopy:
            return
        for label in ("Canopy", "Branches"):
            index = self.plant_material(label)
            self.doc["materials"][index]["doubleSided"] = label == "Branches"

    def plant_material(self, label, *, bark=False):
        index = self.material(label, label + ".png", not bark)
        material = self.doc["materials"][index]
        material.setdefault("extensions", {})["SMVK_materials_vegetation"] = {"enabled": True}
        if "SMVK_materials_vegetation" not in self.doc["extensionsUsed"]:
            self.doc["extensionsUsed"].append("SMVK_materials_vegetation")
        if not bark:
            material["extensions"]["SMVK_materials_translucency"]["factor"] = 0.78
            material["normalTexture"] = {"index": self.texture(label + "Normal.png")}
            pbr = material["pbrMetallicRoughness"]
            pbr["roughnessFactor"] = 1.0
            pbr["metallicRoughnessTexture"] = {"index": self.texture(label + "Surface.png")}
        return index

    def texture(self, image):
        i = len(self.doc["images"])
        self.doc["images"].append({"uri": image})
        self.doc["textures"].append({"source": i})
        return i

    def material(self, name, image, mask):
        i = len(self.doc["materials"])
        tex = self.texture(image)
        self.doc["materials"].append(
            {
                "name": name,
                "doubleSided": True,
                "alphaMode": "MASK" if mask else "OPAQUE",
                "alphaCutoff": 0.41,
                "pbrMetallicRoughness": {
                    "baseColorTexture": {"index": tex},
                    "metallicFactor": 0,
                    "roughnessFactor": 0.86,
                },
            }
        )
        if mask:
            self.doc.setdefault("extensionsUsed", ["SMVK_materials_translucency"])
            self.doc["materials"][i]["extensions"] = {
                "SMVK_materials_translucency": {"factor": 0.32}
            }
        return i

    def accessor(self, a, indices=False):
        a = np.ascontiguousarray(a, dtype="<u4" if indices else "<f4")
        item = len(self.doc["accessors"])
        self.doc["bufferViews"].append(
            {"buffer": 0, "byteOffset": self.blob.tell(), "byteLength": a.nbytes}
        )
        a.tofile(self.blob)
        desc = {
            "bufferView": item,
            "componentType": 5125 if indices else 5126,
            "count": len(a),
            "type": "SCALAR" if indices else "VEC" + str(a.shape[1]),
        }
        if not indices:
            desc.update(min=a.min(axis=0).tolist(), max=a.max(axis=0).tolist())
        self.doc["accessors"].append(desc)
        return item

    def mesh(self, label, material, pos, norm, uv, indices, *, instanced=False, colors=None):
        attrs = {
            "POSITION": self.accessor(pos),
            "NORMAL": self.accessor(norm),
            "TEXCOORD_0": self.accessor(uv),
        }
        if colors is not None:
            attrs["COLOR_0"] = self.accessor(colors)
        i = len(self.doc["meshes"])
        self.doc["meshes"].append(
            {
                "name": label,
                "primitives": [
                    {
                        "attributes": attrs,
                        "indices": self.accessor(indices.ravel(), True),
                        "material": material,
                    }
                ],
            }
        )
        if not instanced:
            self.instance(i, label)
        return i

    def instance(self, mesh, label, position=(0, 0, 0), yaw=0, scale=1):
        self.doc["scenes"][0]["nodes"].append(len(self.doc["nodes"]))
        self.doc["nodes"].append(
            {
                "mesh": mesh,
                "name": label,
                "rotation": [0, math.sin(yaw / 2), 0, math.cos(yaw / 2)],
                "scale": [scale] * 3,
                "translation": list(position),
            }
        )

    def save(self):
        # The glTF importer applies a 180-degree Y rotation at the root.
        # Cancel it here because the terrain registry is already in engine space.
        root = {
            "name": "Forest",
            "rotation": [0, 1, 0, 0],
            "children": self.doc["scenes"][0]["nodes"],
        }
        self.doc["scenes"][0]["nodes"] = [len(self.doc["nodes"])]
        self.doc["nodes"].append(root)
        self.doc["buffers"] = [
            {"uri": self.path.stem + ".bin", "byteLength": self.blob.tell()}
        ]
        self.blob.close()
        write(self.path, json.dumps(self.doc))


def canopy_density(density, eye):
    # Match the sparse-forest response used by the static reference. The
    # green placement channel contains probabilities, never tree positions.
    field = np.maximum(density["large"], density["medium"] // 3)
    field = np.rint(np.sqrt(field.astype("f") * 255)).astype("u1")
    centre = tuple(np.int32((np.asarray(eye)[[0, 2]] / 5000 + 0.5) * field.shape[0]))
    cv2.circle(field, centre, round(14 * field.shape[0] / 5000), 0, -1)
    return field


def canopy_prototypes(model, species, atlas):
    models, coords = atlas
    ids = [species["large"][i] for i in (0, 1, 3, 5, 6, 8)]
    ids.extend(species["medium"][i] for i in (1, 5))
    for i in ids:
        p = models[i].reshape(-1, 3).copy()
        n = p.copy()
        n[:, 1] = (p[:, 1] - p[:, 1].mean()) * 0.28 + 0.75 + np.ptp(p[:, 1]) * 0.13
        n /= np.maximum(1e-6, np.linalg.norm(n, axis=1, keepdims=True))
        p[:, 1] -= 0.45
        base = np.arange(0, len(p), 4, dtype="u4")
        indices = base[:, None] + np.array([0, 1, 2, 0, 2, 3], dtype="u4")
        label = f"Prototype_{i}"
        mesh = model.mesh(label, 1, p, n, coords[i].reshape(-1, 2), indices,
                          instanced=True, colors=wind_channels(p[:, 1], 0.38, 0.5))
        # The scene supplies one mesh/material binding per species for the
        # placement pass. Keep these source nodes below the heightfield.
        model.instance(mesh, label, (0, -100, 0))


def place(height, density, scene, species, rng, *, ground_only=False):
    eye = np.asarray(scene["camera"]["eye"])[[0, 2]]
    batches = []
    # The outer forest spans the full world. Keep the smaller understory
    # local to the authored shot to bound the static editor mesh.
    for category, extent, per_ha in (
        ("large", 5000, 500),
        ("medium", 680, 1000),
        ("small", 195, 3000),
        ("groundcover", 80, 20000),
    ):
        if ground_only and category != "groundcover":
            continue
        per_ha = scene.get(
            "maxPlantsPerHectare"
            + ("GroundCover" if category == "groundcover" else category.capitalize()),
            per_ha,
        )
        radius = min(2500, extent)
        centre = np.zeros(2) if radius == 2500 else eye
        n = round((radius * 2) ** 2 * per_ha / 10000)
        # Approximate importance sampling with a denser stratified grid and
        # a soft response in sparse forest. Keep truly bare cells empty.
        if category == "large":
            n *= 2
        if category == "medium":
            n = round(n * 1.35)
        side = int(math.sqrt(n))
        grid = np.indices((side, side), dtype="f").reshape(2, -1).T
        xz = centre + (grid + rng.random(grid.shape)) * (2 * radius / side) - radius
        uv = np.int32((xz / 5000 + 0.5) * 8192)
        weight = density[category][uv[:, 1], uv[:, 0]] / 255.0
        if category in ("large", "medium"):
            weight = np.sqrt(weight)
        accepted = rng.random(len(xz)) < weight
        dist = np.linalg.norm(xz - eye, axis=1)
        if radius < 2500:
            accepted &= dist < radius
        # Avoid intersecting an upright card with the authored camera.
        clearance = {"large": 14.0, "medium": 6.0, "small": 2.0, "groundcover": 1.5}
        accepted &= dist > clearance[category]
        x, z = xz[accepted].T
        count = len(x)
        print(category, count, flush=True)
        y = sample(height, x, z) - (0.27 if category == "large" else 0.075)
        batches.append(
            np.column_stack(
                (
                    x,
                    y,
                    z,
                    rng.choice(species[category], count),
                    rng.uniform(0, 2 * math.pi, count),
                    rng.uniform(0.72, 1.12, count),
                    dist[accepted],
                )
            )
        )
    if ground_only:
        return np.vstack(batches)
    # Carry the mid-storey into the far valleys. Thin, clustered stands
    # keep the silhouette budget independent of groundcover density.
    seeds = rng.uniform(-2480, 2480, (146000, 2))
    # Complete the understorey along the river and above the pool.
    seeds = np.vstack([seeds, rng.uniform([445, 1220], [1000, 1640], (4500, 2))])
    u, v = ((seeds / 5000 + 0.5) * 8192).astype("i").T
    seeds = seeds[
        (np.linalg.norm(seeds - eye, axis=1) > 700)
        & (rng.random(len(seeds)) < np.sqrt(density["medium"][v, u] / 255))
    ]
    xz = np.repeat(seeds, 4, axis=0) + np.clip(
        rng.normal(0, 4, (4 * len(seeds), 2)), -18, 18
    )
    # Apply the footprint after cluster jitter too, including the riverbed.
    u, v = ((xz / 5000 + 0.5) * 8192).astype("i").T
    xz = xz[density["medium"][v, u] != 0]
    x, z = xz.T
    count = len(xz)
    batches.append(
        np.column_stack(
            (
                x,
                sample(height, x, z) - 0.15,
                z,
                rng.choice(species["medium"], count),
                rng.uniform(0, 2 * math.pi, count),
                rng.uniform(0.78, 1.52, count),
                np.linalg.norm(xz - eye, axis=1),
            )
        )
    )
    print("Distant saplings", count, flush=True)
    return np.vstack(batches)


def vegetation(model, points, atlases):
    nearby = points[:, 6] < 100
    # More depth slices in the river corridor, including the overlook.
    nearby |= (
        (points[:, 0] > 525)
        & (points[:, 0] < 790)
        & (points[:, 2] > 1320)
        & (points[:, 2] < 1500)
    )
    for lod, (models, coords) in enumerate(atlases):
        chosen = points[nearby == bool(lod)]
        cell = 20 if lod else 100
        grid = np.int32((chosen[:, [0, 2]] + 2500) / cell)
        keys = grid[:, 0] + grid[:, 1] * int(5000 / cell)
        order = np.argsort(keys)
        for group in np.split(order, np.flatnonzero(np.diff(keys[order])) + 1):
            if not len(group):
                continue
            rows = chosen[group]
            ids = rows[:, 3].astype("i")
            local = models[ids]
            c, s = np.cos(rows[:, 4:5]), np.sin(rows[:, 4:5])
            p = local.copy()
            p[:, :, 0] = c * local[:, :, 0] - s * local[:, :, 2]
            p[:, :, 2] = s * local[:, :, 0] + c * local[:, :, 2]
            # Use the same lighting normal on both sides of each shared edge.
            if not lod:
                # Vary proportions independently of uniform scale. Avoid a wall
                # of identical spires on the distant slopes.
                p[:, :, 1] *= 0.77 + 0.15 * np.sin(rows[:, 4:5] * 5)
            normals = p.copy()
            normals[:, :, 1] = (
                (local[:, :, 1] - local[:, :, 1].mean(axis=1, keepdims=True)) * 0.28
                + 0.75
                + np.ptp(local[:, :, 1], axis=1, keepdims=True) * 0.13
            )
            normals /= np.maximum(
                1.0e-6, np.linalg.norm(normals, axis=2, keepdims=True)
            )
            p = p * rows[:, None, 5:6] + rows[:, None, :3]
            base = np.arange(0, p.size // 3, 4, dtype="u4")
            indices = base[:, None] + np.array([0, 1, 2, 0, 2, 3], dtype="u4")
            # Distance-based streaming tracks instance origins. Keep each
            # cell's local vertices near its own origin, including altitude.
            origin = rows[:, :3].mean(axis=0)
            label = f"Grove_{keys[group[0]]}_{lod}"
            mesh = model.mesh(
                label,
                lod,
                p.reshape(-1, 3) - origin,
                normals.reshape(-1, 3),
                coords[ids].reshape(-1, 2),
                indices,
                instanced=True,
                colors=wind_channels(p[:, :, 1] - rows[:, 1:2], 0.28 if lod else 0.0,
                                     rows[:, 7:8]).reshape(-1, 4),
            )
            model.instance(mesh, label, origin)


def detail_radii(paths, categories, pine):
    # Cornus has hundreds of unique one-off elements instead of repeated
    # twig templates. Keep its three-layer representation.
    limits = np.zeros(len(paths), dtype="f")
    for group, radius in (("large", 52), ("medium", 24), ("small", 11), ("groundcover", 11)):
        for i in categories[group]:
            name = paths[i].stem
            if name.startswith("SM_Pine_") == pine and "Cornus" not in name:
                limits[i] = 60 if pine else radius
    return limits


def close_plants(model, source, paths, points, categories, *, pine):
    """Project individual source twigs, retaining each attachment and rotation."""
    import xml.etree.ElementTree as ET

    from nvforest_plants import meshes, raster, texture

    from vegetation_textures import write_set

    # The source conifers contain hundreds of unique needle clusters. Broadleaf
    # models reuse a smaller set, so spend the extra space on visible detail.
    limits = detail_radii(paths, categories, pine)
    close = points[:, 6] < np.take(limits, points[:, 3].astype(int))
    if not close.any():
        return points
    side, cell = (4048, 88) if pine else (4032, 192)
    atlas = np.zeros((side, side, 4), dtype="u1")
    slot = 0
    label = "Twigs" if pine else "Broadleaf"
    leaves = model.plant_material(label)
    woods = {}
    for species in np.unique(points[close, 3].astype(int)):
        path = source / "biome" / paths[species]
        tree = ET.parse(path)
        mats = {int(m.get("ID")): m for m in tree.iter("Material")}
        leaf = int(next(tree.iter("Mesh")).get("Material"))
        wood = None
        bark = next((k for k in mats if k != leaf), None)
        if bark is not None:
            key = mats[bark][0].get("File")
            if key not in woods:
                name = ("PineBark" if pine else "TreeBark") + str(len(woods))
                bark_img = texture(path.parent, mats[bark])[:, :, :3]
                png(model.path.parent / (name + ".png"), bark_img)
                woods[key] = model.plant_material(name, bark=True)
            wood = woods[key]
        tex = texture(path.parent, mats[leaf])
        twigs, texcoords, branches, bark_uvs = [], [], [], []
        for mat, xyz, uv, indices, matrices in meshes(tree):
            if mat != leaf:
                # Cluster wood vertices at 5 cm. Discard faces that collapsed.
                p = np.rint(xyz[indices] / 0.05) * 0.05
                valid = np.any(np.cross(p[:, 1] - p[:, 0], p[:, 2] - p[:, 0]), axis=1)
                branches.append(p[valid].reshape(-1, 3))
                bark_uvs.append(uv[indices[valid]].reshape(-1, 2))
                continue
            # Project just one twig template, then reuse it at the original
            # positions and rotations. Cross the two planes along its long axis.
            centre = xyz.mean(0)
            _, basis = np.linalg.eigh(np.cov((xyz - centre).T))
            local = ((xyz - centre) @ basis).astype("f")
            lo, hi = local.min(0), local.max(0)
            if np.any(hi - lo < 1e-5):
                continue
            for axis in (0, 1):
                if slot >= (side // cell) ** 2:
                    raise ValueError(f"Too many nearby {label} templates for the atlas")
                u, v = slot % (side // cell) * cell, slot // (side // cell) * cell
                slot += 1
                color = atlas[None, v : v + cell, u : u + cell]
                depth = np.full((1, cell, cell), -np.inf, dtype="f")
                raster(
                    local,
                    uv,
                    indices,
                    np.eye(4, dtype="f")[None, :3],
                    tex,
                    axis,
                    lo,
                    hi,
                    color,
                    depth,
                )
                corners = np.array([[0, 1], [1, 1], [1, 0], [0, 0]], "f")
                quad = np.tile((lo + hi) * 0.5, (4, 1))
                quad[:, axis] = lo[axis] + corners[:, 0] * (hi[axis] - lo[axis])
                quad[:, 2] = hi[2] - corners[:, 1] * (hi[2] - lo[2])
                p = (quad @ basis.T + centre) @ matrices[:, :, :3].transpose(
                    0, 2, 1
                ) + matrices[:, None, :, 3]
                twigs.append(p.reshape(-1, 3))
                texcoords.append(
                    np.tile((corners * (cell - 4) + [u + 2, v + 2]) / side, (len(p), 1))
                )

        for material, positions, uvs in (
            (wood, branches, bark_uvs),
            (leaves, twigs, texcoords),
        ):
            if not positions:
                continue
            p = np.vstack(positions)[:, [0, 2, 1]]
            if material == wood:
                idx = np.arange(len(p), dtype="u4").reshape(-1, 3)[:, ::-1]
                a, b, d = p.reshape(-1, 3, 3).transpose(1, 0, 2)
                normals = np.repeat(np.cross(d - a, b - a), 3, axis=0)
                uv = np.vstack(uvs) * [1, -1]
            else:
                idx = np.arange(0, len(p), 4, dtype="u4")[:, None] + [
                    0,
                    1,
                    2,
                    0,
                    2,
                    3,
                ]
                normals = p.copy()
                normals[:, 1] = 1.0
                uv = np.vstack(uvs)
            normals /= np.maximum(1e-6, np.linalg.norm(normals, axis=1, keepdims=True))
            tag = f"{path.stem}_{material}"
            group = points[close & (points[:, 3] == species)]
            # Weight outer twigs toward their child joint. Keep attachment
            # points on the same trunk motion as the corresponding wood.
            radial = np.linalg.norm(p[:, [0, 2]], axis=1)
            flexibility = 0
            if material != wood:
                extent = max(0.1, np.percentile(radial, 75))
                flexibility = np.clip(radial / extent, 0, 1)
            # Share the detailed prototype within each ecotope, not across
            # opposite ends of the heath-to-wetland colour ramp.
            zones = np.digitize(group[:, 7], [0.33, 0.67])
            for zone in np.unique(zones):
                members = group[zones == zone]
                colors = wind_channels(p[:, 1], flexibility, members[:, 7].mean())
                name = f"{tag}_habitat{zone}"
                mesh = model.mesh(
                    name, material, p, normals, uv, idx, instanced=True, colors=colors
                )
                for j, (x, y, z, _, angle, scale, _, _) in enumerate(members):
                    model.instance(mesh, f"{name}_{j}", (x, y, z), -angle, scale)
            print(tag, idx.size // 3, "triangles", flush=True)
    print(label, slot, "twig projections", flush=True)
    write_set(model.path.parent / label, atlas, tile_size=cell)
    return points[~close]


def ground_props(model, source, scene, height, density):
    """Reuse real glTF geometry close to the entry, including opaque rocks."""
    rng = np.random.default_rng(42)
    root = source / scene["scatter"]
    centre = np.asarray(scene["camera"]["eye"])[[0, 2]]
    # Select individual source meshes (one plant, not the aggregated patches).
    for family, count, radius, scale in (
        ("Rock_Forest_Pebbles", 290, 22, 0.48),
        ("rock_moss_set_01", 90, 65, 1.08),
        ("rock_moss_set_02", 65, 47, 0.65),
        ("cliff_boulders", 26, 82, 2.45),
        ("Dead_Trunk_A1_01", 8, 41, 1.95),
        ("Dead_Branch_A", 84, 22, 1.35),
        ("WildGrass", 310, 18, 0.012),
        ("Fern_B", 68, 23, 1.7),
        ("Nettles_A", 72, 26, 1),
        ("Tree_A_Sprout", 56, 32, 1),
    ):
        path = next(iter(sorted((root / family).glob("*.gltf"))))
        src = read(path)
        buffers = [(path.parent / b["uri"]).read_bytes() for b in src["buffers"]]

        def array(index, src=src, buffers=buffers):
            a = src["accessors"][index]
            view = src["bufferViews"][a["bufferView"]]
            offset = view.get("byteOffset", 0) + a.get("byteOffset", 0)
            typ = {5123: "<u2", 5125: "<u4", 5126: "<f4"}[a["componentType"]]
            size = np.dtype(typ).itemsize
            n = {"VEC3": 3, "VEC2": 2, "SCALAR": 1}[a["type"]]
            return np.ndarray(
                (a["count"], n),
                typ,
                buffer=buffers[view["buffer"]],
                offset=offset,
                strides=(view.get("byteStride", size * n), size),
            )

        prim = src["meshes"][0]["primitives"][0]
        attr = prim["attributes"]
        pos = array(attr["POSITION"]).copy()
        normal, uv, indices = (
            array(attr["NORMAL"]),
            array(attr["TEXCOORD_0"]),
            array(prim["indices"]),
        )
        mat = src["materials"][prim["material"]]
        image = mat["pbrMetallicRoughness"]["baseColorTexture"]["index"]
        uri = src["images"][src["textures"][image]["source"]]["uri"]
        if Path(uri).name != uri or "\\" in uri:
            raise ValueError(f"Expected a local scatter texture name in {path}")
        shutil.copyfile(path.parent / uri, model.path.parent / uri)
        foliage = mat.get("alphaMode") == "MASK"
        material = model.material(family, uri, foliage)
        out = model.doc["materials"][material]
        pbr = out["pbrMetallicRoughness"]
        # The source supplies tangent-space normals and packed ORM maps.
        # Keep the metallic channel off for leaves whose third channel is subsurface.
        for key, desc in (
            ("normalTexture", mat),
            ("metallicRoughnessTexture", mat["pbrMetallicRoughness"]),
        ):
            if key not in desc:
                continue
            tex = src["textures"][desc[key]["index"]]
            filename = src["images"][tex["source"]]["uri"]
            if Path(filename).name != filename or "\\" in filename:
                raise ValueError(f"Expected a local PBR texture in {path}")
            image = cv2.imread(str(path.parent / filename))
            if image is None:
                raise ValueError(filename)
            dim = min(max(image.shape[:2]), 1024)
            dest = family + "_" + key + ".png"
            png(
                model.path.parent / dest,
                cv2.resize(image, (dim, dim), interpolation=cv2.INTER_AREA),
            )
            slot = {"index": model.texture(dest)}
            if key == "normalTexture":
                out[key] = slot
            else:
                pbr[key] = slot
                pbr["roughnessFactor"] = 1
                if "occlusionTexture" in mat:
                    out["occlusionTexture"] = slot
        pos -= (pos.min(axis=0) + pos.max(axis=0)) * 0.5
        pos[:, 1] -= pos[:, 1].min()
        mesh = model.mesh(family, material, pos, normal, uv, indices, instanced=True)
        # Place props on the original surface, favouring the understory
        # channel for vegetation and keeping the entrance road readable.
        placed = 0
        for offset in rng.uniform(-radius, radius, (count * 8, 2)):
            x, z = centre + offset
            if np.linalg.norm(offset) < (7 if family == "cliff_boulders" else 1.2):
                continue
            if (
                family in ("cliff_boulders", "rock_moss_set_01", "rock_moss_set_02")
                and np.linalg.norm(offset) < 22
                and abs(offset[0] * 0.422 + offset[1] * 0.906) < 1.9
            ):
                continue
            u, v = np.int32(((x + 2500) * 8192 / 5000, (z + 2500) * 8192 / 5000))
            if (
                foliage
                and family != "Dead_Branch_A"
                and rng.random() * 255 > density["groundcover"][v, u]
            ):
                continue
            y = float(sample(height, x, z))
            angle = rng.uniform(0, math.pi)
            s = float(scale * rng.uniform(0.72, 1.35))
            sink = 0.018 if foliage else pos[:, 1].max() * s * 0.32
            model.instance(
                mesh, f"{family}_{placed}", (x, float(y - sink), z), angle * 2, s
            )
            placed += 1
            if placed == count:
                break
        print(family, placed, flush=True)
        if family == "rock_moss_set_02":
            # Share the low-poly rock beyond the entry clearing. Group
            # outcrops on the supplied rock mask and scatter scree nearby.
            scatter = np.random.default_rng(814)
            maps = scene["terrain"]["geometry"]["maps"]["attributes"]
            path = next(m["file"] for m in maps if m["channels"].get("g") == "rock")
            rock = cv2.imread(str(source / path), cv2.IMREAD_REDUCED_COLOR_4)[:, :, 1]
            seeds = scatter.uniform(-2470, 2470, (4400, 2))
            u, v = ((seeds / 5000 + 0.5) * rock.shape[0]).astype("i").T
            seeds = seeds[
                (np.linalg.norm(seeds - centre, axis=1) > 95)
                & (scatter.random(len(seeds)) < 0.095 + 0.85 * rock[v, u] / 255)
            ]
            rocks = np.repeat(seeds, 3, axis=0) + scatter.uniform(
                -6, 6, (3 * len(seeds), 2)
            )
            y = sample(height, *rocks.T)
            for i, ((x, z), h) in enumerate(zip(rocks, y)):
                scale = float(scatter.uniform(1.7, 4.6) * (1 if i % 3 == 0 else 0.44))
                model.instance(
                    mesh,
                    f"Outcrop_{i}",
                    (x, float(h - pos[:, 1].max() * scale * 0.41), z),
                    scatter.uniform(0, math.tau),
                    scale,
                )
            print("Outcrop rocks", len(rocks), flush=True)


def bank_placement(course, uri):
    """Make a second, independently editable spline for the stony margins."""
    return (
        f'spline1\nmesh "{uri}"\n'
        "instances 980 0.36 1.65 590 12087 2\n"
        "curve 1 0 1 0 3.2 -0.13 0.96\n"
        "band 3.8 0\n"
        + "".join(
            f"knot {x:.4f} {z:.4f} {width / 2 + 1.35:.4f}\n"
            for x, _, z, width in course[2:-2]
        )
    )


def project(source, output, importer, cache, reuse_terrain=False, *, mosaic=False, gpu_trees=False):
    from nvforest_plants import bake_all

    scene = read(source / "nvidia_forest.nvforest")
    output.mkdir(exist_ok=True, parents=True)
    marker = output / "project.tourproj"
    mosaic |= gpu_trees
    name = "ForestCanopy" if gpu_trees else "ForestMosaic" if mosaic else "Forest"
    project_name = name if mosaic else "NvidiaForest"
    if marker.exists() and f"name={project_name}" not in marker.read_text().splitlines():
        raise ValueError(f"Refusing to overwrite an unrelated project at {marker}")
    if not marker.exists():
        write(marker, f"name={project_name}\nguid={uuid.uuid4().hex}\nversion=2\n")
    model_path = output / "content/models/Woodland/Woodland.gltf"
    model_path.parent.mkdir(parents=True, exist_ok=True)
    folder = output / "content/terrain" / name
    for license_path in [
        source / "LICENSE",
        *source.glob("biome/**/LICENSE"),
        source / "scatter/THIRD_PARTY_ASSETS.md",
    ]:
        dest = output / "credits" / license_path.relative_to(source)
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(license_path, dest)
    bake_all(source, cache)
    catalog = read(source / "biome/plant_categorization.json")["plant_categories"]
    plants, species, paths = [], {}, []
    for kind, group in catalog.items():
        species[kind] = []
        for plant_path in group:
            paths.append(Path(plant_path.replace("\\", "/")))
            with np.load(cache / (paths[-1].stem + ".npz")) as data:
                species[kind].append(len(plants))
                plants.append((data["bounds"], data["images"]))
    atlases = [
        plant_atlas(plants, model_path.parent, layered) for layered in (False, True)
    ]
    height, density = load_maps(source, scene)
    course = valley_course()
    banks = cut_river(height, density, course)
    view = camera(scene, height)
    print("Entry view", view, flush=True)
    attr = habitat_map(source, scene, banks)
    if not reuse_terrain:
        fields = dict(density)
        if gpu_trees:
            fields["groundcover"] = canopy_density(density, scene["camera"]["eye"])
        terrain(folder, source, scene, height, fields, attr)
        (folder / "rivers.bin").write_bytes(river_blob(course))
    descriptor = folder / f"{name}.terrain"
    meta = folder / f"{name}.terrain.meta"
    if mosaic and not (folder / "ecotopes.bin").exists():
        mosaic_paint(folder / "ecotopes.bin")
    if not meta.exists():
        write(meta, f"guid={uuid.uuid4().hex}\nimporter=terrain\n")
    guid = next(
        line[5:] for line in meta.read_text().splitlines() if line.startswith("guid=")
    )
    write(descriptor, f"terrain 1\nview {view}\n")
    model = Model(model_path)
    if gpu_trees:
        species["groundcover"] = [i for i in species["groundcover"]
                                  if not paths[i].stem.startswith("SM_Maple_")]
        canopy_prototypes(model, species, atlases[1])
    points = place(height, density, scene, species, np.random.default_rng(20261112),
                   ground_only=gpu_trees)
    # Keep the largest flat crowns out of the starting clearing.
    broad = [i for i in species["large"] if not paths[i].stem.startswith("SM_Pine_")]
    points = points[~(np.isin(points[:, 3], broad) & (points[:, 6] < 38))]
    # On the valley's rocky slopes, favour short growth over tall conifers.
    x, z = points[:, [0, 2]].T
    valley = np.clip(1.0 - ((x - 763) / 465) ** 2 - ((z - 1390) / 350) ** 2, 0, 1)
    points[:, 5] *= 1 - valley * np.where(
        np.isin(points[:, 3], species["large"]), 0.34, 0.15
    )
    print("Total plant placements", len(points), flush=True)
    surfaces(folder, source, scene, points, species, height)
    # Read the same wetland and heath weights as the terrain ecotopes.
    apply_ecotope_paint(folder / "ecotopes.bin", attr)
    wet = sample(attr[:, :, 0], x, z) / 255
    heath = sample(attr[:, :, 2], x, z) / 255
    tint = 0.5 + 0.5 * (np.minimum(wet, 1 - heath) - heath)
    points = np.column_stack((points, tint + 0.085 * np.sin(points[:, 4] * 3)))
    del attr
    if not gpu_trees:
        for pine in (True, False):
            points = close_plants(model, source, paths, points, species, pine=pine)
    vegetation(model, points, atlases)
    ground_props(model, source, scene, height, density)
    rock = next(
        i
        for i, mesh in enumerate(model.doc["meshes"])
        if mesh["name"] == "Rock_Forest_Pebbles"
    )
    uri = model_path.relative_to(output).with_suffix(".geometry").as_posix()
    if mosaic:
        write(folder / "ecotopes.placement", mosaic_rules(model.doc["meshes"], uri))
    write(folder / "spline.placement", bank_placement(course, f"{uri}#mesh.{rock}/prim.0"))
    model.save()
    from vegetation_textures import cook_cutouts
    cook_cutouts(model_path, importer.parent, {"Canopy": "8x8", "Branches": "16x16",
                                               "Twigs": "46x46", "Broadleaf": "21x21"})
    print("Importing", model_path, flush=True)
    subprocess.run(
        [importer, model_path, "--lods", "off", "--impostor", "off", "--force"],
        check=True,
    )
    manifest = model_path.with_suffix(".gltf.meta").read_text(encoding="utf-8")
    geometry = next(
        s.split()[1] for s in manifest.splitlines() if s.startswith("geometry=")
    )
    # Raking sunlight from the left of the entry view, cool sky fill and valley haze.
    lighting = {
        "env.default.sunElevation": 41,
        "env.default.sunAzimuth": 182,
        "env.default.sunIntensity": 33100,
        "env.default.sunColor": "1.0 0.88 0.74",
        "env.default.skyIntensity": 4450,
        "env.default.skyColor": "0.40 0.56 1.0",
        "env.default.fogQuality": 1,
        "env.default.fogDensity": 0.00082,
        "env.default.fogColor": "0.78 1.25 2.4",
        "render.manualExposure": 0.00022,
    }
    settings = "".join(f'editorSet -k "{k}" -v "{v}" ;\n' for k, v in lighting.items())
    write(
        output / "content/scenes" / f"{name}.tour",
        f'//Name: {name}.tour\nreference -root -n 0 -source "{uri}" '
        f'-guid {geometry} -name "Woodland";\nterrainAsset -guid {guid} -width 8192 ;\n'
        + settings,
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "source", type=Path, help="Extracted NVIDIA forest content pack"
    )
    parser.add_argument("output", type=Path, help="Dedicated output project directory")
    parser.add_argument("--importer", type=Path, required=True)
    parser.add_argument("--mosaic", action="store_true", help="Generate the separate ForestMosaic project")
    parser.add_argument("--gpu-trees", action="store_true", help="Generate ForestCanopy with GPU tree placement")
    parser.add_argument("--plant-cache", type=Path, help="Reuse baked plant projections")
    args = parser.parse_args()
    project(
        args.source.resolve(),
        args.output.resolve(),
        args.importer.resolve(),
        args.plant_cache or args.output / ".plant-cache",
        mosaic=args.mosaic,
        gpu_trees=args.gpu_trees,
    )


if __name__ == "__main__":
    main()
