"""Build a separate woodland version of a local SnowDescent project."""
import argparse
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess

import cv2
import numpy as np

from level_zones import read_zones, write_zones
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
                # Woodland owns only the placement channel. Keep the original
                # ground weights and coverage for rendering and contact physics.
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


def probe_face(image, side):
    """Convert a 4x supersampled right-handed camera to Vulkan cube UVs."""
    # A right-handed lookAt points screen-right opposite to Vulkan cube U.
    # Average in radiance space before GGX, preserving linear highlights.
    image = image.reshape(side*4, side*4, 4)[:, ::-1]
    pixels = image.reshape(side, 4, side, 4, 4).mean(axis=(1, 3))
    if not np.isfinite(pixels).all() or pixels[:, :, :3].max() <= 0:
        raise ValueError("invalid rendered probe face")
    return pixels.astype("<f4")


def write_probe_stream(root, poses, side, keys):
    """Match Cook's RCF2 order and publish only after all faces validate."""
    with (root / "capture").open("wb") as stream:
        stream.write(struct.pack("<4sIII", b"RCF2", side, len(poses), keys))
        for i, pose in enumerate(poses):
            stream.write(struct.pack("<4f", *pose, 650.))
            for key in range(keys):
                for face in range(6):
                    index = (i*keys + key)*6 + face
                    image = np.fromfile(root / f"{index}.rgba32f", dtype="<f4")
                    stream.write(probe_face(image, side).tobytes())


def capture_probes(out, bins, terrain, zones, run, static_scene):
    """Render the static map, including GPU placement, before cooking moving actors."""
    import tempfile
    import uuid

    content = out / "content"
    descent = zones["descent"]
    env_tour = out / "ForestEnvironment.tour"
    env_tour.write_text("\n".join(static_scene) + "\n", encoding="utf-8")
    n = 128
    stations = [32, 365, 705, 1050, 1400, 1750, 2100, 2450, 2840, 3250, 3650,
                4120, 4600, 5090, 5590, 6090, 6590, 7090, 7590, 8040, 8490, 8940, 9320]
    meta = dict(line.split("=", 1) for line in (terrain / "terrain.meta").read_text().splitlines())
    poses, tiles = [], {}
    for s in stations:
        x = float(np.interp(s/descent["spacing"], np.arange(len(descent["lateral"])),
                            descent["lateral"]))
        z = descent["origin"][2] - s
        u, v = (x+20000)*.0001, (z+20000)*.0001
        tile = terrain / f"h_{int(u):02}_{int(v):02}.png"
        if tile not in tiles:
            tiles[tile] = cv2.imread(str(tile), cv2.IMREAD_UNCHANGED)[:, :, 2::-1]
        hi, lo = tiles[tile][int(v%1*1024), int(u%1*1024), :2]
        y = float(meta["baseY"]) + (int(hi)*256 + int(lo))*float(meta["range"])/65535
        poses.append([x, max(29, y) + 10., z])
    with tempfile.TemporaryDirectory(dir=out) as folder:
        root = Path(folder)
        pak = root / "ForestEnvironment.pak"
        run("Cook", content, "--tour", env_tour, "--lods", "off", "--lightmap", "off")
        run("Pak", content, "--tour", env_tour, "--terrain", terrain, "--out-pak", pak)
        plan = root / "sweep.json"
        # The host validates this count and supplies the shared adaptive BakeSun keys.
        keys = 10
        plan.write_text(json.dumps(dict(positions=poses, keyCount=keys)), encoding="utf-8")
        env = {k:v for k,v in os.environ.items() if not k.startswith("TOURMALINE_")}
        settings = dict(PROBE_SWEEP=plan, VOLUMETRIC=1,
                        TERRAIN_HFSHADOW="full", DDGI=0, SSGI=0, SH9=0, AA="off",
                        BENCH_OUTPUT=f"{4*n}x{4*n}", RENDER_SCALE=1, RNG_SEED=42)
        if "TOURMALINE_PIPELINE_CACHE_DIR" in os.environ:
            settings["PIPELINE_CACHE_DIR"] = os.environ["TOURMALINE_PIPELINE_CACHE_DIR"]
        env.update({"TOURMALINE_"+key: str(value) for key,value in settings.items()})
        exe = bins.resolve() / ("Benchmark.exe" if os.name == "nt" else "Benchmark")
        # ProbeSweep holds the first view for 48 ticks, then 12 per remaining face.
        frames = len(poses) * (48 + (6*keys-1)*12) + 32
        subprocess.run([exe, "--pak", pak, "--bench", str(frames), "--disable_control",
                        "--present", "immediate", "--no-dlss", "--without", "motion,ssr,dof"],
                       cwd=bins, env=env, check=True)
        identity = out / "capture-id"
        if not identity.exists():
            identity.write_text(uuid.uuid4().hex, encoding="ascii")
        base = uuid.UUID(identity.read_text(encoding="ascii")).hex
        manifest = f"gi/cubemaps/{base}.cubemanifest"
        asset = content / (manifest + ".radiance")
        asset.parent.mkdir(exist_ok=True, parents=True)
        write_probe_stream(root, poses, n, keys)
        (root/"capture").replace(asset)
        return manifest


def cook(out, tools, lines, bake):
    def run(name, *args):
        subprocess.run([tools / name, *args], cwd=tools, check=True)

    terrain, content = out / "terrain", out / "content"
    tour = out / "ForestDescent.tour"
    flags = []
    if bake:
        # Keep the root and tree prototypes. Roll* actors and their lights
        # are transient and must never be embedded in the static reflection.
        static_scene = [s for s in lines if s.startswith("reference ") or
                        (s.startswith("source ") and '-name "Trees"' in s)]
        manifest = capture_probes(out, tools, terrain, read_zones(out / "zones.msgpack"), run, static_scene)
        lines = [*lines, f'giAsset -kind captures -source "{manifest}";']
        flags = ["--cubemap", "on", "--cubemap-size", "128", "--cubemap-png", "off",
                 "--cubemap-solar", "on"]
    write(tour, "\n".join(lines) + "\n")
    run("Cook", content, "--tour", tour, "--lods", "off", "--lightmap", "off", *flags)
    run("Pak", content, "--tour", tour, "--terrain", terrain, "--verify", "on",
        "--out-pak", out / "ForestDescent.pak")


DESCENT_CLOCK = {"startHour": 16.76, "daySeconds": 3890}


def light_descent(zone):
    """Keep the sun low across the forest and above the horizon at the coast."""
    zone.update(**DESCENT_CLOCK)
    zone["daylight"] = {
        **zone.get("daylight", {}),
        "sunIntensity": 91800, "sunColor": [1, .745, .52],
        "skyIntensity": 2020, "skyColor": [.23, .46, 1],
        "fogColor": [.285, .47, .89], "fogDensity": .000084,
        "heightBase": 985, "heightFalloff": .0022, "density": .00112,
        "scattering": .94, "sunScattering": 3.25, "anisotropy": .51,
        "manualExposure": .000062, "autoExposure": True, "exposureEvBias": .45,
        "exposureMin": .000028, "exposureMax": .000143,
        "bloomEnabled": True, "bloomThreshold": 820, "bloomIntensity": .125,
    }
    zone["weather"] = descent_weather(zone)


def descent_weather(zone):
    # The forest catches shafts between trunks. Keep the sky visible
    # above the storm bank and preserve the horizon over open water.
    climate = {
        "snow": (7, "heavyStorm", .18, .34),
        "meadow": (20, "clear", 1, 1),
        "heath": (37, "clear", .18, .47),
        "wetland": (17, "clear", .28, .57),
    }
    weather = dict(zone.get("weather", {}))
    weather.setdefault("stormExtinction", .00072)
    weather.setdefault("heatPixels", 4.5)
    weather.setdefault("windGain", 1.1)
    weather.setdefault("lapseRate", 11)
    weather.setdefault("nightCooling", 10)
    rows = {k: dict(v) for k, v in weather.get("ecotopes", {}).items()}
    for name, row in zone["ecotopes"].items():
        temp, state, density, sun = climate[row["mask"]]
        values = rows.setdefault(name, {})
        values.setdefault("temperatureC", temp)
        values.setdefault("profile", state)
        values.setdefault("fogDensityScale", density)
        values.setdefault("sunScatterScale", sun)
    return {**weather, "ecotopes": rows}


def stage_effects(base, terrain, zone, weather=None):
    """Keep palette bindings by GUID. Project-authored assets override the samples."""
    library = Path(__file__).with_name("procedurals")
    folder = terrain / "effects"
    folder.mkdir(exist_ok=True)
    def identity(meta):
        fields = dict(line.split("=", 1) for line in meta.read_text(encoding="utf-8").splitlines()
                      if "=" in line)
        return fields["guid"]

    table = {}
    for directory in (library, base):
        local = {}
        for meta in directory.glob("*.procedural.meta"):
            guid = identity(meta)
            if guid in local:
                raise ValueError(f"Duplicate procedural GUID {guid} in {directory}")
            local[guid] = meta
        table.update(local)
    effects = {k: zone[k] for k in ("version", "ecotopes", "assetPalettes", "daylight",
                                    "wind", "clouds", "atmosphereScale", "weather", "snowBumpsCm") if k in zone}
    shore = identity(library / "breakers.procedural.meta")
    debris = identity(library / "contact_debris.procedural.meta")
    for setting in ("ssr", "ssgi", "diffuseProbes"):
        effects[setting] = zone.get(setting, True)
    effects["moonIntensity"] = zone.get("moonIntensity", 3300)
    if "weather" not in effects:
        effects["weather"] = descent_weather(zone)
    if weather is not None:
        effects["weather"] = {**effects["weather"], "active": weather}
    effects["procedurals"] = list(dict.fromkeys([*zone.get("procedurals", []), shore, debris]))
    effects["waterLevel"] = 29
    effects.update({key: zone.get(key, value) for key, value in DESCENT_CLOCK.items()})
    keys = set(effects["procedurals"])
    for row in effects["assetPalettes"].values():
        keys.update(row.get("procedurals", []))
    for guid in sorted(keys):
        meta = table[guid]
        shutil.copyfile(meta, folder / (guid + ".procedural.meta"))
        shutil.copyfile(meta.with_suffix(""), folder / (guid + ".procedural"))
    write(terrain / "world.effects", json.dumps(effects, indent=2) + "\n")


def build(base, forest, out, tools, bake=True, weather=None):
    if out.exists():
        raise ValueError("Choose a fresh destination for ForestDescent")
    zone = read_zones(base / "zones.msgpack")
    if len(zone["descent"]["balls"]) < 2:
        raise ValueError("Expected the mountain descent with rolling bodies")
    terrain = out / "terrain"
    content = out / "content"
    shutil.copytree(base / "terrain", terrain)
    shutil.copytree(base / "content/models", content / "models")
    light_descent(zone)
    write_zones(out / "zones.msgpack", zone)
    stage_effects(base, terrain, zone, weather)
    for path in base.glob("*.statemachine"):
        shutil.copyfile(path, out / path.name)
    if (base / "content/credits").exists():
        shutil.copytree(base / "content/credits", content / "credits")
    shutil.copytree(forest / "credits", out / "credits")
    rules = trees(forest, content / "models/Trees")
    write(terrain / "ecotopes.placement", rules)
    paint(terrain, zone["descent"])
    # The original capture manifest describes an empty slope. Do not copy
    # baked radiance for a different map.
    lines = [s.replace("SnowIsland", "ForestDescent") for s in
             (base / "SnowIsland.tour").read_text().splitlines() if not s.startswith("giAsset ")]
    lines.append('source -n 0 -p "models/Trees/Trees.geometry" -name "Trees" -resident -t 0 -5000 0 0 0 0;')
    subprocess.run([tools / "Import", content / "models/Trees/Trees.gltf", "--lods", "off",
                    "--impostor", "off", "--force"], cwd=tools, check=True)
    cook(out, tools, lines, bake)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for opt in ("base", "forest", "out", "bin"):
        parser.add_argument("--" + opt, required=True, type=Path)
    parser.add_argument("--skip-probes", action="store_true", help="Quick preview without the GPU reflection bake")
    parser.add_argument("--weather", choices=("clear", "storm", "heavyStorm"),
                        help="Fix one profile for both probe capture and playback. Defaults to the map.")
    args = parser.parse_args()
    build(args.base.resolve(), args.forest.resolve(), args.out.resolve(), args.bin.resolve(),
          bake=not args.skip_probes, weather=args.weather)
