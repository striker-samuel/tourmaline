"""Build a separate woodland version of a local SnowDescent project."""
import argparse
import json
from pathlib import Path
import shutil
import struct
import subprocess

import cv2
import numpy as np

from nvforest_scene import mosaic_rules, png, read, write


def woodland(x, z, y, route):
    """Return canopy probability and two neighboring palette rows per texel."""
    u = route["origin"][2] - z
    lateral = np.interp(u / route["spacing"], np.arange(len(route["lateral"])), route["lateral"])
    lane = np.abs(x - lateral)
    noise = np.sin(x / 113 + 1.4 * np.cos(z / 82)) + np.cos(z / 67 + x / 120)
    elevation = y + 85 * noise
    # Sparse dark conifers at the snow line, a dense cedar belt,
    # copper foothills and open warm coastal woodland.
    band = np.interp(elevation, [180, 640, 1150, 2050], [0, 1, 2, 3])
    lo = np.floor(band).astype("u1")
    mix = np.rint((band - lo) * 8).astype("u1")
    density = np.interp(elevation, [0, 280, 640, 1150, 2050, 2650], [0, .35, .64, .93, .38, 0])
    density *= np.clip(.71 + .42 * noise + .12 * np.cos(x / 27 - z / 32), 0, 1)
    density *= np.clip((y - 65) / 85, 0, 1)
    # Retain occasional trunks on the rolling course and denser shoulders.
    trail = np.clip((lane - 11) / 32, 0, 1)
    density *= np.where((u > 0) & (u < route["length"]), .085 + .915 * trail, 1)
    return np.rint(255 * density).astype("u1"), lo, mix


def paint(folder, route):
    meta = folder / "terrain.meta"
    write(meta, meta.read_text().rstrip() + """
palette.ground.meadow=749444,0.93
palette.ground.heath=d8ae73,0.68
palette.ground.wetland=f4f8ff,0.82
""")
    height = np.empty((4096, 4096), dtype="f")
    for j in range(4):
        for i in range(4):
            h = cv2.imread(str(folder / f"h_{i:02}_{j:02}.png"), cv2.IMREAD_UNCHANGED)
            height[j*1024:(j+1)*1024, i*1024:(i+1)*1024] = (
                -512 + (h[:, :, 2].astype("f") * 256 + h[:, :, 1]) * (5120 / 65535))
    rows = (("Meadow", 0, 0), ("Heath", 255, 0), ("Snow", 0, 255),
            ("Coastal lime", 68, 0), ("Copper foothills", 240, 0),
            ("Cedar belt", 0, 185), ("Frost pine", 0, 255))
    axis = (np.arange(10240, dtype="f") + .5) * (40000 / 10240) - 20000
    run = np.dtype([("n", "<u4"), ("ids", "u1", 4), ("weights", "u1", 4)])
    totals = np.zeros(4)
    with (folder / "ecotopes.bin").open("wb") as stream:
        stream.write(struct.pack("<4sIIB", b"ECO1", 40, 256, len(rows)))
        for name, heath, wet in rows:
            stream.write(bytes([len(name)]) + name.encode("ascii") + bytes([heath, wet]))
        for j in range(40):
            z = axis[j*256:(j+1)*256, None]
            for i in range(40):
                x = axis[i*256:(i+1)*256]
                px, pz = np.broadcast_arrays((x+20000)*.1024-.5, (z+20000)*.1024-.5)
                y = cv2.remap(height, px, pz, cv2.INTER_LINEAR, borderMode=cv2.BORDER_REPLICATE)
                density, lo, mix = woodland(x, z, y, route)
                slope = np.hypot(*np.gradient(y, 40000 / 10240))
                density[slope > 1.08] = 0
                path = folder / f"m_{i:02}_{j:02}.png"
                rgba = cv2.imread(str(path), cv2.IMREAD_UNCHANGED)
                # The original game shader used altitude for snow. Carry it
                # into the palette so the standard terrain pass sees it too.
                snow = np.clip((y - 1450 + 80 * np.sin(x / 182 + z / 95)) / 250, 0, 1)
                rgba[:, :, 0] = np.rint(255 * snow)
                rgba[:, :, 2] = np.rint(rgba[:, :, 2] * np.clip((560 - y) / 230, 0, 1))
                rgba[:, :, 1] = density
                png(path, rgba)
                totals += np.bincount(lo.ravel(), weights=density.ravel(), minlength=4)
                # Preserve the underlying snow, grass and sand response in clearings.
                code = np.where(density > 0, 1 + lo * 9 + mix, 0).ravel()
                start = np.r_[0, np.flatnonzero(np.diff(code)) + 1]
                records = np.zeros(len(start), dtype=run)
                records["n"] = np.diff(np.r_[start, code.size])
                r = lo.ravel()[start] + 3
                records["ids"][:, 0] = r
                records["ids"][:, 1] = np.where(r == 6, 5, r + 1)
                total = np.where(code[start] == 0, 0, 100)
                records["weights"][:, 1] = np.rint(total * mix.ravel()[start] / 8)
                records["weights"][:, 0] = total - records["weights"][:, 1]
                stream.write(struct.pack("<I", code.size))
                stream.write(records.tobytes())
    print("Habitat coverage (equivalent full-density km2)", totals / (255 * 256**2))


def trees(forest, folder):
    """Take only the reusable tree prototypes and their shared atlas."""
    src = forest / "content/models/Woodland"
    gltf = read(src / "Woodland.gltf")
    meshes = [m for m in gltf["meshes"] if m["name"].startswith("Prototype_")]
    if len(meshes) != 8 or gltf["meshes"][:8] != meshes:
        raise ValueError("Expected the eight ForestCanopy prototypes")
    folder.mkdir(parents=True, exist_ok=True)
    for image in gltf["images"][:6]:
        shutil.copyfile(src / image["uri"], folder / image["uri"])
    gltf["meshes"] = meshes
    gltf["nodes"] = gltf["nodes"][:8]
    gltf["scenes"] = [{"nodes": list(range(8))}]
    gltf["materials"] = gltf["materials"][:2]
    gltf["images"] = gltf["images"][:6]
    gltf["textures"] = gltf["textures"][:6]
    gltf["accessors"] = gltf["accessors"][:max(
        max(p["indices"], *p["attributes"].values()) for m in meshes for p in m["primitives"]) + 1]
    gltf["bufferViews"] = gltf["bufferViews"][:max(a["bufferView"] for a in gltf["accessors"]) + 1]
    n = max(v.get("byteOffset", 0) + v["byteLength"] for v in gltf["bufferViews"])
    gltf["buffers"] = [{"uri": "Trees.bin", "byteLength": n}]
    with (src / "Woodland.bin").open("rb") as f:
        (folder / "Trees.bin").write_bytes(f.read(n))
    write(folder / "Trees.gltf", json.dumps(gltf))
    return mosaic_rules(meshes, "models/Trees/Trees.geometry", canopy_rows="3 4 5 6")


def woodland_light(zone):
    # Raking light across the descent. A long height falloff keeps haze on the
    # peak while denser air down in the forest catches shadows between trunks.
    zone["daylight"].update(sunAzimuth=135, sunElevation=14, sunIntensity=62000,
                            sunColor=[1., .755, .50], skyIntensity=3050,
                            skyColor=[.42, .61, 1.], fogColor=[.52, .66, .92],
                            fogDensity=.000085, density=.00105, scattering=1.,
                            heightBase=60, heightFalloff=.00049, anisotropy=.61,
                            sunScattering=1.15, exposureEvBias=.05,
                            manualExposure=.000043, exposureMin=.000012, exposureMax=.00014)


def build(base, forest, out, tools):
    if out.exists():
        raise ValueError("Choose a fresh destination for ForestDescent")
    zone = read(base / "zones.json")
    if len(zone["descent"]["balls"]) < 2:
        raise ValueError("Expected the mountain descent with rolling bodies")
    terrain = out / "terrain"
    content = out / "content"
    shutil.copytree(base / "terrain", terrain)
    shutil.copytree(base / "content/models", content / "models")
    woodland_light(zone)
    write(out / "zones.json", json.dumps(zone, indent=2) + "\n")
    for pattern in ("*.procedural", "*.procedural.meta", "*.statemachine"):
        for path in base.glob(pattern):
            shutil.copyfile(path, out / path.name)
    if (base / "content/credits").exists():
        shutil.copytree(base / "content/credits", content / "credits")
    shutil.copytree(forest / "credits", out / "credits")
    rules = trees(forest, content / "models/Trees")
    write(terrain / "ecotopes.placement", rules)
    paint(terrain, zone["descent"])
    tour = out / "ForestDescent.tour"
    # The original capture manifest describes an empty slope. Do not copy
    # baked radiance for a different map.
    lines = [s.replace("SnowIsland", "ForestDescent") for s in
             (base / "SnowIsland.tour").read_text().splitlines() if not s.startswith("giAsset ")]
    lines.append('source -n 0 -p "models/Trees/Trees.geometry" -name "Trees" -resident -t 0 -5000 0 0 0 0;')
    write(tour, "\n".join(lines) + "\n")
    for name, args in (
        ("Import", [content / "models/Trees/Trees.gltf", "--lods", "off", "--impostor", "off", "--force"]),
        ("Cook", [content, "--tour", tour, "--lods", "off", "--lightmap", "off"]),
        ("Pak", [content, "--tour", tour, "--terrain", terrain, "--verify", "on",
                 "--out-pak", out / "ForestDescent.pak"]),
    ):
        subprocess.run([tools / name, *args], cwd=tools, check=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for opt in ("base", "forest", "out", "bin"):
        parser.add_argument("--" + opt, required=True, type=Path)
    args = parser.parse_args()
    build(args.base.resolve(), args.forest.resolve(), args.out.resolve(), args.bin.resolve())
