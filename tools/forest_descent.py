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

from map_nodes import append_descent
from island_noise import noise as _groves
from nvforest_scene import mosaic_rules, png, read, write


def woodland(x, z, y, route):
    """Return canopy probability and two neighboring palette rows per texel."""
    station = route["origin"][2] - z
    lateral = np.interp(station / route["spacing"], np.arange(len(route["lateral"])), route["lateral"])
    lane = np.abs(x - lateral)
    # Far canopy shadows read this same probability. Bend the grove
    # boundaries at catchment scale and rotate successive bands, retaining
    # small clearings without stamping a wave into every tree shadow.
    u = x + 215 * _groves(x/716 + 33, z/716 - 62)
    v = z + 215 * _groves(x/716 - 84, z/716 + 17)
    noise = (1.55 * _groves((.8*u + .6*v)/314, (.8*v - .6*u)/314)
             + 1.28 * _groves((.96*u - .28*v)/143 + 47, (.96*v + .28*u)/143 - 13)
             + .65 * _groves((.6*x + .8*z)/53 - 15, (.6*z - .8*x)/53 + 82))
    elevation = y + 85 * noise
    # Sparse dark conifers at the snow line, a dense cedar belt,
    # copper foothills and open warm coastal woodland.
    band = np.interp(elevation, [180, 640, 1150, 2050], [0, 1, 2, 3])
    lo = np.floor(band).astype("u1")
    mix = np.rint((band - lo) * 8).astype("u1")
    density = np.interp(elevation, [0, 280, 640, 1150, 2050, 2650], [0, .35, .64, .93, .38, 0])
    density *= np.clip(.71 + .46 * noise, 0, 1)
    density *= np.clip((y - 65) / 85, 0, 1)
    # Retain occasional trunks on the rolling course and denser shoulders.
    trail = np.clip((lane - 11) / 32, 0, 1)
    density *= np.where((station > 0) & (station < route["length"]), .085 + .915 * trail, 1)
    return np.rint(255 * density).astype("u1"), lo, mix


def load_height(folder):
    height = np.empty((4096, 4096), dtype="f")
    for j in range(4):
        for i in range(4):
            h = cv2.imread(str(folder / f"h_{i:02}_{j:02}.png"), cv2.IMREAD_UNCHANGED)
            height[j*1024:(j+1)*1024, i*1024:(i+1)*1024] = (
                -512 + (h[:, :, 2].astype("f") * 256 + h[:, :, 1]) * (5120 / 65535))
    return height


def graded_ground(folder, route, *, waterways, roads, sea, water_out=None):
    height = load_height(folder)
    clearing = None
    valley = None
    if waterways:
        from island_waters import carve
        clearing, valley = carve(height, water_out or folder)
    deposits = clearing
    if roads is not None:
        roads.verify_clearance(route)
        deposits = clearing.copy() if clearing is not None else np.zeros_like(height)
        roads.grade(height, deposits, sea=sea)
    return height, clearing, valley, deposits


def _woodland_runs(rgba, lo, mix, scanned):
    """Encode the two neighboring woodland rows after local ground blending."""
    density = rgba[:, :, 1]
    total = np.where(density > 0, 100, 0).astype("u1")
    second = np.minimum(total, np.rint(12.5 * mix).astype("u1"))
    first = total - second
    if scanned:
        # Copper is row 4 in either slot. On bare meadow the full tint
        # would add 94/255 heath even for a sparse treeline. Below 16/255
        # canopy keep its contribution below DuneBed's .26 threshold.
        # Eight-level steps keep the mask compressible. Never thin authored sand.
        cap = 56 + 8 * (np.minimum(density, 48) // 8)
        cap[rgba[:, :, 2] != 0] = 100
        first = np.where(lo == 1, np.minimum(first, cap), first)
        second = np.where(lo == 0, np.minimum(second, cap), second)

    # A change in either resolved weight must split a run, even if the
    # stand mix is unchanged. Empty cells share a single key.
    key = np.where(density > 0, lo, 0).astype("u4")
    key = ((key << 16) | (first.astype("u4") << 8) | second).ravel()
    start = np.r_[0, np.flatnonzero(np.diff(key)) + 1]
    records = np.zeros(len(start), dtype=[("n", "<u4"), ("ids", "u1", 4), ("weights", "u1", 4)])
    records["n"] = np.diff(np.r_[start, key.size])
    r = lo.ravel()[start] + 3
    records["ids"][:, 0] = r
    records["ids"][:, 1] = np.where(r == 6, 5, r + 1)
    records["weights"][:, 0] = first.ravel()[start]
    records["weights"][:, 1] = second.ravel()[start]
    return records


def paint(folder, route, *, waterways=True, scanned=False, roads=None, erosion=None, region=None, trace=None):
    sea = read(folder / "world.effects").get("waterLevel", 29.) if scanned or roads is not None or erosion else 29.
    height, clearing, valley, protected = graded_ground(folder, route, waterways=waterways, roads=roads, sea=sea)
    if erosion:
        from island_erosion import transfer
        delta = transfer(height, *erosion, protected, route, sea, region=region)
        print(f"Erosion changed {np.count_nonzero(abs(delta) >= .04)} samples by at least 4 cm")
        del delta
    if waterways:
        from island_waters import finish_bed, fit_west_outlet, open_west_mouth
        path = folder / "rivers.bin"
        ribbons = path.read_bytes()
        finish_bed(height, ribbons)
        open_west_mouth(height, ribbons, sea)
        path.write_bytes(fit_west_outlet(ribbons, sea))
    rows = (("Meadow", 0, 0), ("Heath", 255, 0), ("Snow", 0, 255),
            ("Coastal lime", 68, 0), ("Copper foothills", 240, 0),
            ("Cedar belt", 0, 185), ("Frost pine", 0, 255))
    axis = (np.arange(10240, dtype="f") + .5) * (40000 / 10240) - 20000
    totals = np.zeros(4)
    copses = roads.copses if scanned and roads is not None else ()
    if scanned:
        from island_population import lowland_mask, plant_copses
        canopy = np.empty((len(axis), len(axis)), dtype="u1")
        strand = np.empty_like(canopy)
        heath_rows = np.asarray([row[1] for row in rows], dtype=np.int32)
    with (folder / "ecotopes.bin").open("wb") as stream:
        # The island chooses Meadow, Heath and Snow for unpainted source masks.
        stream.write(struct.pack("<4sIIB3B", b"ECO2", 40, 256, len(rows), 0, 1, 2))
        for name, heath, wet in rows:
            stream.write(bytes([len(name)]) + name.encode("ascii") + bytes([heath, wet]))
        for j in range(40):
            z = axis[j*256:(j+1)*256, None]
            for i in range(40):
                x = axis[i*256:(i+1)*256]
                px, pz = np.broadcast_arrays((x+20000)*.1024-.5, (z+20000)*.1024-.5)
                y = cv2.remap(height, px, pz, cv2.INTER_LINEAR, borderMode=cv2.BORDER_REPLICATE)
                density, lo, mix = woodland(x, z, y, route)
                observe = trace is not None and (i, j) == (trace.x, trace.z)
                if observe:
                    trace.record("woodland", density)
                if copses:
                    plant_copses(density, copses, x, z, y, route, sea)
                if observe:
                    trace.record("copses", density, len(copses) > 0)
                if clearing is not None:
                    wet = cv2.remap(clearing, px, pz, cv2.INTER_LINEAR, borderMode=cv2.BORDER_REPLICATE)
                    density = np.rint(density * (1 - wet)).astype("u1")
                if observe:
                    trace.record("water", density, clearing is not None)
                slope = np.hypot(*np.gradient(y, 40000 / 10240))
                density[slope > 1.08] = 0
                if observe:
                    trace.record("slope", density)
                path = folder / f"m_{i:02}_{j:02}.png"
                rgba = cv2.imread(str(path), cv2.IMREAD_UNCHANGED)
                # Paint meadow on the banks, leaving unmodified slopes and
                # the snow descent corridor on their authored ground weights.
                if clearing is not None:
                    meadow = cv2.remap(valley, px, pz, cv2.INTER_LINEAR, borderMode=cv2.BORDER_REPLICATE)
                    rgba[:, :, 2] = np.rint(rgba[:, :, 2] * (1 - meadow))
                    rgba[:, :, 0] = np.rint(rgba[:, :, 0] * (1 - meadow))
                # Woodland owns the placement channel. Preserve coverage.
                rgba[:, :, 1] = density
                if scanned:
                    # Finalise the ground before writing canopy probability,
                    # shadows and the matching ecotope collection runs.
                    rgba = lowland_mask(rgba, x, z, y, route)
                    density = rgba[:, :, 1]
                if observe:
                    trace.record("lowland", density, scanned)
                if roads is not None:
                    roads.clear_trees(x, z, density)
                    rgba[:, :, 1] = density
                png(path, rgba)
                if observe:
                    trace.record("roads", density, roads is not None)
                totals += np.bincount(lo.ravel(), weights=density.ravel(), minlength=4)
                records = _woodland_runs(rgba, lo, mix, scanned)
                if scanned:
                    # Match EcotopeTable::Resolve, including its rounding.
                    # Copper foliage also contributes to the heath channel.
                    u, v = slice(256*i, 256*(i+1)), slice(256*j, 256*(j+1))
                    canopy[v, u] = density
                    weighted = (heath_rows[records["ids"]] * records["weights"]).sum(axis=1)
                    base = rgba[:, :, 2].astype("i4")
                    total = records["weights"].sum(axis=1, dtype="i4")
                    remaining = 255 - np.repeat(total, records["n"]).reshape(base.shape)
                    painted = np.repeat(weighted, records["n"]).reshape(base.shape)
                    # A canopy tint can conceal dry soil but cannot hydrate it.
                    strand[v, u] = np.maximum(base, (base*remaining + painted + 127)//255)
                stream.write(struct.pack("<I", density.size))
                stream.write(records.tobytes())
    print("Habitat coverage (equivalent full-density km2)", totals / (255 * 256**2))
    if scanned:
        from island_dunes import sculpt
        from island_meadows import sculpt as raise_meadows
        sculpt(height, strand, canopy, protected, route, sea)
        raise_meadows(height, strand, canopy, protected, route, sea)
    if waterways or scanned or roads is not None or erosion:
        packed = np.rint((height + 512) * (65535 / 5120)).clip(0, 65535).astype("u2")
        for j in range(4):
            for i in range(4):
                path = folder / f"h_{i:02}_{j:02}.png"
                tile = cv2.imread(str(path), cv2.IMREAD_UNCHANGED)
                band = packed[j*1024:(j+1)*1024, i*1024:(i+1)*1024]
                tile[:, :, 2], tile[:, :, 1] = band >> 8, band & 255
                png(path, tile)
    if scanned:
        return canopy, cv2.dilate(strand, np.ones((3, 3), "u1"))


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


def reflection_probes(stations, extra):
    """Combine the course with authored XYZ positions and support radii in metres."""
    if not isinstance(extra, list) or not 1 <= len(stations) + len(extra) <= 64:
        raise ValueError("Expected 1..64 reflection probes including the descent stations")
    probes = [(*pos, 650.) for pos in stations]
    seen = {tuple(np.asarray(p[:3], dtype="f").tolist()) for p in probes}
    for i, row in enumerate(extra):
        error = f"Invalid reflectionProbes[{i}] position or radius"
        if not isinstance(row, dict):
            raise ValueError(error)
        pos, radius = row.get("position"), row.get("radius")
        if not isinstance(pos, list) or len(pos) != 3:
            raise ValueError(error)
        if any(type(n) not in (int, float) or not -1.e7 < n < 1.e7 for n in [*pos, radius]):
            raise ValueError(error)
        # Match the float32 sweep and Cook's support checks before spending
        # any GPU time. Two distinct JSON doubles can name the same probe centre.
        probe = np.asarray([*pos, radius], dtype="f")
        if not (np.linalg.norm(probe[:3]) < 1.e7 and 0 < probe[3] < 1.e6):
            raise ValueError(error)
        key = tuple(probe[:3].tolist())
        if key in seen:
            raise ValueError(f"Duplicate reflectionProbes[{i}] position")
        seen.add(key)
        probes.append((*key, float(probe[3])))
    return probes


def write_probe_stream(root, probes, side, keys):
    """Match Cook's RCF2 order and publish only after all faces validate."""
    with (root / "capture").open("wb") as stream:
        stream.write(struct.pack("<4sIII", b"RCF2", side, len(probes), keys))
        for i, probe in enumerate(probes):
            stream.write(struct.pack("<4f", *probe))
            for key in range(keys):
                for face in range(6):
                    index = (i*keys + key)*6 + face
                    image = np.fromfile(root / f"{index}.rgba32f", dtype="<f4")
                    stream.write(probe_face(image, side).tobytes())


def island_preview_environment(source):
    """Isolate local island previews from unrelated renderer overrides."""
    env = {k: v for k, v in source.items() if not k.startswith("TOURMALINE_")}
    if "TOURMALINE_PIPELINE_CACHE_DIR" in source:
        env["TOURMALINE_PIPELINE_CACHE_DIR"] = source["TOURMALINE_PIPELINE_CACHE_DIR"]
    # TEMPORARY island development allowance (+256 MiB) for the scanned
    # vegetation and its view atlases. Remove after the island texture pass.
    # Keep the engine's 8 GiB target and shipping budgets unchanged.
    key = "TOURMALINE_MEM_TEXTURE_MB"
    env[key] = source.get(key, "1280")
    return env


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
    probes = reflection_probes(poses, zones.get("reflectionProbes", []))
    with tempfile.TemporaryDirectory(dir=out) as folder:
        root = Path(folder)
        pak = root / "ForestEnvironment.pak"
        run("Cook", content, "--tour", env_tour, "--lods", "on", "--meshlets", "on", "--lightmap", "off")
        run("Pak", content, "--tour", env_tour, "--terrain", terrain, "--out-pak", pak)
        plan = root / "sweep.json"
        # The host validates this count and supplies the shared adaptive BakeSun keys.
        keys = 10
        plan.write_text(json.dumps(dict(positions=[p[:3] for p in probes], keyCount=keys)), encoding="utf-8")
        env = island_preview_environment(os.environ)
        settings = dict(PROBE_SWEEP=plan, BENCH_HIDDEN=1, VOLUMETRIC=1,
                        TERRAIN_HFSHADOW="full", DDGI=0, SSGI=0, SH9=0, AA="off",
                        BENCH_OUTPUT=f"{4*n}x{4*n}", RENDER_SCALE=1, RNG_SEED=42)
        # Close rock faces can falsely shadow themselves if their caster
        # is much coarser than the visible mesh. Match the scan demo setup.
        if (content / "models/Island/Island.geometry").is_file():
            settings["SHADOW_LODBUDGET"] = .5
        env.update({"TOURMALINE_"+key: str(value) for key,value in settings.items()})
        exe = bins.resolve() / ("Benchmark.exe" if os.name == "nt" else "Benchmark")
        # ProbeSweep holds the first view for 48 ticks, then 12 per remaining face.
        frames = len(probes) * (48 + (6*keys-1)*12) + 32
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
        write_probe_stream(root, probes, n, keys)
        (root/"capture").replace(asset)
        return manifest


def cook(out, tools, lines, bake, zone):
    def run(name, *args):
        subprocess.run([tools / name, *args], cwd=tools, check=True)

    terrain, content = out / "terrain", out / "content"
    tour = out / "ForestDescent.tour"
    flags = []
    if bake:
        # Keep the root, canopy and static dressing. Roll* actors and their lights
        # are transient and must never be embedded in the static reflection.
        static_scene = [s for s in lines if s.startswith("reference ") or
                        (s.startswith("source ") and any(f'-name "{name}"' in s
                                                        for name in ("Trees", "TreeOctahedra", "Island", "Camp")))]
        manifest = capture_probes(out, tools, terrain, zone, run, static_scene)
        lines = [*lines, f'giAsset -kind captures -source "{manifest}";']
        flags = ["--cubemap", "on", "--cubemap-size", "128", "--cubemap-png", "off",
                 "--cubemap-solar", "on"]
    write(tour, "\n".join(lines) + "\n")
    run("Cook", content, "--tour", tour, "--lods", "on", "--meshlets", "on", "--lightmap", "off", *flags)
    run("Pak", content, "--tour", tour, "--terrain", terrain, "--verify", "on",
        "--schema", Path(__file__).resolve().parents[1] / "benchmarks/maps.nodeschema",
        "--out-pak", out / "ForestDescent.pak")


DESCENT_CLOCK = {"startHour": 16.76, "daySeconds": 3890}


def water_materials(zone):
    """Fill missing island water rows without replacing project-authored values.

    Deep colour carries extinction. Shallows carry wave amplitude. Both
    colours are sRGB and get decoded before the renderer blends habitats.
    """
    defaults = {
        "altitude": ("3799b7,0.64", "9bd5d3,0.92"),
        "base": ("2c8085,0.84", "75aba0,0.91"),
        "red": ("365f70,1.14", "c0ad7b,1.05"),
        "blue": ("285561,1.28", "819770,0.83"),
    }
    for habitat in zone["ecotopes"].values():
        deep, shallows = defaults[habitat["mask"]]
        materials = zone["assetPalettes"][habitat["assets"]].setdefault("materials", {})
        materials.setdefault("water", deep)
        materials.setdefault("shallows", shallows)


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
        "altitude": (7, "heavyStorm", .18, .34),
        "base": (20, "clear", 3.05, 1.10),
        "red": (37, "clear", .18, .47),
        "blue": (17, "clear", 1.25, .57),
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
        # Wetland blue also paints the sea. Let mist build where the
        # green canopy channel closes over damp ground, leaving the
        # original coastal visibility intact on open water.
        if row["mask"] == "blue":
            values.setdefault("openFogDensityScale", min(.28, values["fogDensityScale"]))
        if row["mask"] == "base":
            # Thin the veil in clearings. Keep the direct sun component
            # as the canopy opens so shafts still read along the edge.
            values.setdefault("openFogDensityScale", min(.94, values["fogDensityScale"]))
            values.setdefault("openSunScatterScale", .22)
            # Keep the hillside and understorey legible in shade without
            # bleaching the visible sky or increasing alpine snow radiance.
            values.setdefault("daylightIblScale", 2.45)
    return {**weather, "ecotopes": rows}


def graph_guid(meta):
    fields = dict(line.split("=", 1) for line in meta.read_text(encoding="utf-8").splitlines()
                  if "=" in line)
    return fields["guid"]


def island_effect_palettes(zone, *, scanned_trees):
    """Set up sample effects only where the project has no authored binding."""
    root = Path(__file__).with_name("procedurals")
    palettes = zone.setdefault("effectPalettes", {})
    if scanned_trees:
        import island_trees
        zone.setdefault("canopyPalette", [
            dict(prototype=i, standMin=72, standMax=94, gain=[3.30, 2.02, .22])
            for i, form in enumerate(island_trees.FORMS) if form[0] == "birch"])

    def palette(name, graph):
        if name not in palettes:
            palettes[name] = [graph_guid(root / (graph + ".procedural.meta"))]
        return name

    authored_tiles = "effectTiles" in zone
    for name, row in zone["ecotopes"].items():
        mask = row["mask"]
        assets = zone["assetPalettes"][row["assets"]]
        if mask in ("altitude", "base") and not authored_tiles:
            tiles = zone.setdefault("effectTiles", {"size": 256, "blend": 16, "tiles": []})["tiles"]
            # Exposed ridge shoulders. Adjacent sheltered hollows retain
            # their ordinary flakes and streamers without surface spray.
            if mask == "altitude":
                local = palette("ridge", "ridge_spindrift")
                bands = (-27, -19)
            else:
                local = palette("summer", "meadow_seed")
                bands = (-49, -47, -46)
            tiles.extend({"x": -2, "z": z, "palette": local, "ecotope": name} for z in bands)
        if "effectPalette" in assets:
            continue
        if mask == "base" and scanned_trees:
            assets["effectPalette"] = palette("copper", "autumn_leaves")
        elif mask == "red":
            assets["effectPalette"] = palette("dune", "dune_drift")


def effect_assets(effects):
    """Gather referenced graphs once, including sparse signed tile overrides."""
    keys = set(effects.get("procedurals", []))
    palettes = {tile["palette"] for tile in effects.get("effectTiles", {}).get("tiles", [])}
    if "effectPalette" in effects:
        palettes.add(effects["effectPalette"])
    for row in effects["ecotopes"].values():
        assets = effects["assetPalettes"][row["assets"]]
        keys.update(assets.get("procedurals", []))
        if "effectPalette" in assets:
            palettes.add(assets["effectPalette"])
    for key in palettes:
        if key not in effects.get("effectPalettes", {}):
            raise ValueError(f"Unknown effect palette {key}")
        for item in effects["effectPalettes"][key]:
            keys.add(item["guid"] if isinstance(item, dict) else item)
    return keys


def stage_effects(base, terrain, zone, weather=None, *, waterways=False):
    """Keep palette bindings by GUID. Project-authored assets override the samples."""
    library = Path(__file__).with_name("procedurals")
    folder = terrain / "effects"
    folder.mkdir(exist_ok=True)

    table = {}
    for directory in (library, base):
        local = {}
        for meta in directory.glob("*.procedural.meta"):
            guid = graph_guid(meta)
            if guid in local:
                raise ValueError(f"Duplicate procedural GUID {guid} in {directory}")
            local[guid] = meta
        table.update(local)
    effects = {k: zone[k] for k in ("version", "ecotopes", "assetPalettes", "daylight",
                                    "effectPalettes", "effectPalette", "effectTiles", "canopyPalette",
                                    "wind", "clouds", "atmosphereScale", "weather", "snowBumpsCm") if k in zone}
    shore = graph_guid(library / "breakers.procedural.meta")
    debris = graph_guid(library / "contact_debris.procedural.meta")
    rain = graph_guid(library / "rain.procedural.meta")
    for setting in ("ssr", "ssgi", "diffuseProbes"):
        effects[setting] = zone.get(setting, True)
    effects["moonIntensity"] = zone.get("moonIntensity", 3300)
    # Keep sunlit snow readable when a shaded slope fills the foreground.
    effects["exposureHighlightKey"] = zone.get("exposureHighlightKey", .725)
    if "daylightHorizon" in zone:
        effects["daylightHorizon"] = zone["daylightHorizon"]
    if "weather" not in effects:
        effects["weather"] = descent_weather(zone)
    if weather is not None:
        effects["weather"] = {**effects["weather"], "active": weather}
    graphs = [*zone.get("procedurals", []), shore, debris, rain]
    if waterways:
        graphs.append(graph_guid(library / "river_spray.procedural.meta"))
    effects["procedurals"] = list(dict.fromkeys(graphs))
    effects["waterLevel"] = 29
    effects.update({key: zone.get(key, value) for key, value in DESCENT_CLOCK.items()})
    keys = effect_assets(effects)
    for guid in sorted(keys):
        meta = table[guid]
        shutil.copyfile(meta, folder / (guid + ".procedural.meta"))
        shutil.copyfile(meta.with_suffix(""), folder / (guid + ".procedural"))
    write(terrain / "world.effects", json.dumps(effects, indent=2) + "\n")


def build(base, forest, out, tools, bake=True, weather=None, waterways=True, library=None, roads=None,
          scanned_trees=False, canopy_roundness=1., grass_coverage_min=4, scale_reference=None,
          erosion=None, erosion_region=None, trace=None, canopy_iso=0., export_crowns=False):
    if erosion_region is not None and not erosion:
        raise ValueError("An erosion region requires a seed and an erosion export")
    if not 0 <= grass_coverage_min <= 512:
        raise ValueError("Grass coverage minimum must be 0..512 texels per cell")
    if not 0. <= canopy_iso <= 1. or ((canopy_iso or export_crowns) and not scanned_trees):
        raise ValueError("Crown export and canopy iso blend [0,1] require scanned trees")
    if not 0. <= canopy_roundness <= 1.:
        raise ValueError("Canopy roundness must be in [0,1]")
    if out.exists():
        raise ValueError("Choose a fresh destination for ForestDescent")
    if roads is not None:
        from island_roads import Roads
        if not library or not waterways:
            raise ValueError("Island roads need the scanned riverbank materials")
        roads = Roads.load(roads)
    zone = read(base / "zones.json")
    if len(zone["descent"]["balls"]) < 2:
        raise ValueError("Expected the mountain descent with rolling bodies")
    terrain = out / "terrain"
    content = out / "content"
    shutil.copytree(base / "terrain", terrain)
    shutil.copytree(base / "content/models", content / "models")
    light_descent(zone)
    water_materials(zone)
    if library:
        island_effect_palettes(zone, scanned_trees=scanned_trees)
    if waterways and library:
        from island_waters import lake_air
        zone["weather"].setdefault("clearAirZones", lake_air())
    stage_effects(base, terrain, zone, weather, waterways=waterways)
    if (base / "content/credits").exists():
        shutil.copytree(base / "content/credits", content / "credits")
    shutil.copytree(forest / "credits", out / "credits")
    if scanned_trees:
        if not library:
            raise ValueError("Scanned trees require a prepared library")
        import island_trees
        island_trees.emit(content / "models/Trees", library, roundness=canopy_roundness,
                          iso_blend=canopy_iso, iso_folder=out / "crowns" if export_crowns else None,
                          crown_file=out / "bakes/canopy.crowns" if export_crowns else None)
        rules = 'ecotopes1\nrule "GPU canopy" 3 4 5 6\n' + island_trees.canopy_rules()
    else:
        rules = trees(forest, content / "models/Trees")
    if not scanned_trees and library and (library / "sources/bark_brown_02/Diffuse.png").exists():
        from island_bark import build_trunks
        build_trunks(content / "models/Trees", library / "sources/bark_brown_02",
                     library / "ground/turf/moss")
    write(terrain / "ecotopes.placement", rules)
    masks = paint(terrain, zone["descent"], waterways=waterways, scanned=library is not None, roads=roads,
                  erosion=erosion, region=erosion_region, trace=trace)
    # The original capture manifest describes an empty slope. Do not copy
    # baked radiance for a different map.
    lines = [s.replace("SnowIsland", "ForestDescent") for s in
             (base / "SnowIsland.tour").read_text().splitlines() if not s.startswith("giAsset ")]
    lines.append('source -n 0 -p "models/Trees/Trees.geometry" -name "Trees" -resident -t 0 -5000 0 0 0 0;')
    if scanned_trees:
        island_trees.import_trees(content / "models/Trees", tools)
        lines.append(island_trees.OCTAHEDRAL_SOURCE)
    else:
        subprocess.run([tools / "Import", content / "models/Trees/Trees.gltf", "--lods", "on",
                        "--meshlets", "on", "--force"], cwd=tools, check=True)
    if library:
        from island_population import populate
        populate(out, library, tools, lines, masks, waterways, roads=roads, route=zone["descent"],
                 grass_coverage_min=grass_coverage_min)
        if roads and (roads.camps or roads.rests):
            from island_camp import stage
            stage(out, library, tools, roads, lines)
    if trace is not None:
        trace.finish(terrain, library is not None)
    if scale_reference is not None:
        from island_scale import stage as stage_scale
        stage_scale(out, tools, read(scale_reference), lines)
    append_descent(lines, zone["descent"], base)
    cook(out, tools, lines, bake, zone)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for opt in ("base", "forest", "out", "bin"):
        parser.add_argument("--" + opt, required=True, type=Path)
    parser.add_argument("--dry-valleys", action="store_true", help="Keep the source terrain without new rivers and lakes")
    parser.add_argument("--library", type=Path, help="Local island scan library with prototypes/ and sources/")
    parser.add_argument("--grass-coverage-min-cell", type=int, default=4, metavar="TEXELS",
                        help="Smallest grass mip cell to correct (default 4, 0 disables, 1 includes 1x1)")
    parser.add_argument("--canopy-iso", type=float, default=0.,
                        help="Blend scanned foliage normals toward the detailed crown hull [0,1]")
    parser.add_argument("--export-crowns", action="store_true",
                        help="Write the editor crown library and per-species bundles under crowns/")
    parser.add_argument("--canopy-roundness", type=float, default=1.,
                        help="Baked leaf normal blend, 0 for individual sprigs to 1 for rounded crowns")
    parser.add_argument("--scanned-trees", action="store_true",
                        help="Build close, reduced and octahedral canopy from library/boughs")
    parser.add_argument("--roads", type=Path, help="Road spline and pad JSON, requires --library and waterways")
    parser.add_argument("--wm-erosion", type=Path, nargs=2, metavar=("SEED", "HEIGHT"),
                        help="Transfer local relief from a matching World Machine 16-bit build")
    parser.add_argument("--erosion-region", type=float, nargs=3, action="append", metavar=("X", "Z", "RADIUS"),
                        help="Limit erosion to the union of feathered circles in world metres, repeat for each area")
    parser.add_argument("--scale-reference", type=Path, metavar="JSON",
                        help="Reference renders only. Place 1.78 m humans at footXZ facing cameraXZ, with optional floor footY")
    parser.add_argument("--skip-probes", action="store_true", help="Quick preview without the GPU reflection bake")
    parser.add_argument("--weather", choices=("clear", "storm", "heavyStorm"),
                        help="Fix one profile for both probe capture and playback. Defaults to the map.")
    parser.add_argument("--woodland-trace-dir", type=Path, help="Fresh diagnostic directory outside output")
    parser.add_argument("--woodland-trace-tile", nargs=2, type=int, metavar=("TX", "TZ"))
    args = parser.parse_args()
    if (args.woodland_trace_dir is None) != (args.woodland_trace_tile is None):
        parser.error("Provide both --woodland-trace-dir and --woodland-trace-tile")
    trace = None
    if args.woodland_trace_dir is not None:
        from woodland_trace import WoodlandTrace
        trace = WoodlandTrace(args.woodland_trace_dir, args.woodland_trace_tile, args.out)
    build(args.base.resolve(), args.forest.resolve(), args.out.resolve(), args.bin.resolve(),
          bake=not args.skip_probes, weather=args.weather, waterways=not args.dry_valleys,
          library=args.library, roads=args.roads, scanned_trees=args.scanned_trees,
          canopy_iso=args.canopy_iso, export_crowns=args.export_crowns,
          canopy_roundness=args.canopy_roundness, grass_coverage_min=args.grass_coverage_min_cell,
          scale_reference=args.scale_reference, erosion=args.wm_erosion, erosion_region=args.erosion_region, trace=trace)
