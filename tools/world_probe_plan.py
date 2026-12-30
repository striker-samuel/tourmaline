"""Split world-space lighting into local GPU jobs and verify their solar output.

Run plan on a source terrain. Each job contains a ProbeSweep JSON file,
a signed DDGI page list, and a camera for building the local RT scene.
Use bake to run Benchmark, then collect to assemble completed jobs.
See docs/world_probes.md.
"""
import argparse
from collections import defaultdict
from functools import lru_cache
import json
import math
import os
import subprocess
from pathlib import Path
import shutil
import struct
import tempfile


KEYS = 10
WEATHER_PROFILES = ("clear", "storm", "heavyStorm")  # Engine/WorldPartition/WeatherState.h
SPACINGS = (2, 4, 16, 192)
MAX_FAR_PAGES = 464  # Engine/GI/ddgi_far_field.h, one 64 MiB directional field
HEADER = struct.Struct("<II3i4f4I4x8Q")


class Heightfield:
    def __init__(self, path):
        self.path = path
        meta = dict(line.split("=", 1) for line in
                    (path / "terrain.meta").read_text(encoding="utf-8").splitlines() if "=" in line)
        self.origin = float(meta["originX"]), float(meta["originZ"])
        self.size = float(meta["worldSize"])
        self.pitch = float(meta["hTileSize"])
        self.res = int(meta["hRes"])
        self.base = float(meta["baseY"])
        self.scale = float(meta["range"]) / 65535
        if (meta["packing"] != "rg16" or self.res <= 0 or self.pitch <= 0 or self.size <= 0
                or not math.isclose(self.size / self.pitch, round(self.size / self.pitch))):
            raise ValueError("Expected complete RG16 terrain tiles")
        self.samples = round(self.size / self.pitch) * self.res

    @lru_cache(maxsize=16)
    def tile(self, i, j):
        from PIL import Image
        with Image.open(self.path / f"h_{i:02}_{j:02}.png") as image:
            if image.mode not in ("RGB", "RGBA") or image.size != (self.res, self.res):
                raise ValueError("Invalid RG16 height source")
            return image.copy()

    def height(self, x, z):
        def tap(i, j):
            tx, u = divmod(max(0, min(self.samples - 1, i)), self.res)
            tz, v = divmod(max(0, min(self.samples - 1, j)), self.res)
            r, g = self.tile(tx, tz).getpixel((u, v))[:2]
            return 256 * r + g

        u, v = [(p - o) * self.res / self.pitch - .5 for p, o in zip((x, z), self.origin)]
        i, j = math.floor(u), math.floor(v)
        a, b = u - i, v - j
        lower = (1 - a) * tap(i, j) + a * tap(i + 1, j)
        upper = (1 - a) * tap(i, j + 1) + a * tap(i + 1, j + 1)
        return self.base + self.scale * ((1 - b) * lower + b * upper)


def terrain_pages(field, sea, level=3, bounds=None, canopy=64., margin=24.):
    """Cover every land texel, including the bilinear footprint at page edges."""
    import numpy as np
    if (level not in range(len(SPACINGS)) or not all(map(math.isfinite, (sea, canopy, margin)))
            or min(canopy, margin) < 0):
        raise ValueError("Invalid DDGI terrain envelope")
    ox, oz = field.origin
    left, top, right, bottom = bounds or (ox, oz, ox + field.size, oz + field.size)
    if not (ox <= left < right <= ox + field.size and oz <= top < bottom <= oz + field.size):
        raise ValueError("Bounds must lie inside the terrain")
    side = 7 * SPACINGS[level]
    pitch = field.pitch / field.res
    def axis(a, b):
        return range(math.floor(a / side), math.ceil(b / side))
    xs, zs = axis(left, right), axis(top, bottom)
    if len(xs) * len(zs) > 4000000:
        raise ValueError("Choose coarser pages or split the bounds")
    @lru_cache(maxsize=8)
    def heights(i, j):
        image = np.asarray(field.tile(i, j))
        return 256 * image[:, :, 0].astype(np.uint16) + image[:, :, 1]

    def footprint(key, origin):
        # Extend past both edges by the bilinear support, even across source tiles.
        a = max(0, math.floor((key * side - origin) / pitch - .5))
        b = min(field.samples, math.floor(((key + 1) * side - origin) / pitch - .5) + 2)
        for t in range(a // field.res, (b - 1) // field.res + 1):
            yield t, slice(max(0, a - t * field.res), min(field.res, b - t * field.res))

    for z in zs:
        for x in xs:
            low, high = 65535, 0
            for j, rows in footprint(z, oz):
                for i, cols in footprint(x, ox):
                    h = heights(i, j)[rows, cols]
                    low, high = min(low, int(h.min())), max(high, int(h.max()))
            lo = max(sea, field.base + low * field.scale)
            hi = field.base + high * field.scale
            if hi < sea:
                continue
            for y in range(math.floor((lo - margin) / side), math.floor((hi + canopy) / side) + 1):
                yield (x, y, z, level)


def coverage_plan(field, sea, level, bounds, canopy, margin, batch):
    if not 1 <= batch <= 512:
        raise ValueError("Choose 1..512 DDGI pages per job")
    jobs, count = [], 0
    for page in terrain_pages(field, sea, level, bounds, canopy, margin):
        if count % batch == 0:
            eye = [(n + .5) * 7 * SPACINGS[level] for n in page[:3]]
            jobs.append(dict(id=f"level{level}_{len(jobs)}", eye=eye, probes=[], pages=[]))
        jobs[-1]["pages"].append(page)
        count += 1
    if not count:
        raise ValueError("No land in this DDGI region")
    return dict(pins=[], jobs=jobs, pages=count, probes=0)


def valid_probe(row):
    p = row["position"]
    if not isinstance(p, list) or len(p) != 3:
        raise ValueError("Expected XYZ position")
    values = [*p, row["radius"]]
    if (any(type(n) not in (int, float) or not math.isfinite(n) for n in values)
            or math.hypot(*p) >= 1e7 or not 0 < values[3] < 1e6):
        raise ValueError("Invalid probe position or radius")
    row = struct.unpack("<4f", struct.pack("<4f", *values))
    if not (math.hypot(*row[:3]) < 1e7 and 0 < row[3] < 1e6):
        raise ValueError("Invalid probe after conversion to renderer precision")
    return row


def plan(field, pins, step, sea, batch, bounds=None):
    """Choose sparse outdoor sites plus authored sites, keeping every pin."""
    if not 1 <= batch <= 32 or not math.isfinite(sea) or not 14 <= step <= 1e5:
        raise ValueError("Use finite sea level, 14..100000 m spacing and 1..32 sites per job")
    if len(pins) > 64:
        raise ValueError("Pinned cubemaps exceed the shader's 64 resident slots")
    manual = [valid_probe(row) for row in pins]
    if any(math.dist(p[:3], q[:3]) <= .01 for i, p in enumerate(manual) for q in manual[:i]):
        raise ValueError("Two pins match the same rendered position")
    sites = list(manual)
    ox, oz = field.origin
    left, top, right, bottom = bounds or (ox, oz, ox + field.size, oz + field.size)
    if not (ox <= left < right <= ox + field.size and oz <= top < bottom <= oz + field.size):
        raise ValueError("Bounds must lie inside the terrain")
    # Keep one world-aligned lattice when rebuilding a subregion.
    count = math.ceil(field.size / step)
    spacing = field.size / count
    def axis(lo, hi, origin):
        return range(math.ceil((lo - origin) / spacing - .5),
                     math.ceil((hi - origin) / spacing - .5))
    xs, zs = axis(left, right, ox), axis(top, bottom, oz)
    if len(xs) * len(zs) > 4_000_000:
        raise ValueError("Choose a coarser survey or split the source terrain")
    for j in zs:
        z = oz + (j + .5) * spacing
        for i in xs:
            x = ox + (i + .5) * spacing
            y = field.height(x, z)
            if y <= sea:
                continue
            probe = valid_probe(dict(position=[x, y + 4, z], radius=spacing))
            if not any(math.dist(p[:3], probe[:3]) <= .01 for p in manual):
                sites.append(probe)
    if not sites:
        raise ValueError("No land samples or authored pins")
    groups = defaultdict(list)
    for p in sites:
        groups[math.floor(p[0] / 256), math.floor(p[2] / 256)].append(p)
    jobs = []
    seen = set()
    for (x, z), rows in sorted(groups.items()):
        for start in range(0, len(rows), batch):
            probes = rows[start:start+batch]
            pages = []
            for p in probes:
                for level, edge in enumerate((14, 28)):
                    key = [*(math.floor(v / edge) for v in p[:3]), level]
                    if tuple(key) not in seen:
                        pages.append(key)
                        seen.add(tuple(key))
            jobs.append(dict(id=f"{x}_{z}_{start//batch}", eye=probes[0][:3],
                             probes=probes, pages=pages))
    return dict(pins=manual, jobs=jobs, pages=len(seen), probes=len(sites))


def check_far_budget(jobs):
    count = sum(key[3] == 3 for job in jobs for key in job.get("pages", ()))
    if count > MAX_FAR_PAGES:
        raise ValueError(f"{count} level 3 DDGI pages exceed the {MAX_FAR_PAGES}-page "
                         "resident field budget across all districts")


def plan_weather(data):
    profile = data.get("weather")
    if profile is not None and profile not in WEATHER_PROFILES:
        raise ValueError(f"Unknown weather profile {profile!r}")
    return profile


def write_jobs(root, data):
    plan_weather(data)
    check_far_budget(data["jobs"])
    root.mkdir(parents=True, exist_ok=False)
    for job in data["jobs"]:
        folder = job_folder(root, job)
        folder.mkdir()
        sweep = dict(positions=[p[:3] for p in job["probes"]], keyCount=KEYS)
        (folder / "sweep.json").write_text(json.dumps(sweep), encoding="ascii")
        if job["pages"]:
            (folder / "pages.txt").write_text(
                "".join("%d %d %d %d\n" % tuple(p) for p in job["pages"]), encoding="ascii")
    (root / "districts.json").write_text(json.dumps(data, indent=2), encoding="ascii")


def page_name(key):
    x, y, z, level = key
    if level not in range(len(SPACINGS)) or any(type(n) is not int for n in key):
        raise ValueError("Invalid signed page key")
    return (f"c{level}_" if level else "") + f"{x}_{y}_{z}.ddgipage"


def validate_page(path, key):
    if path.is_symlink() or not path.is_file():
        raise ValueError(f"Expected regular solar page {path}")
    with path.open("rb") as f:
        raw = f.read(HEADER.size)
        if len(raw) != HEADER.size:
            raise ValueError(f"Truncated solar header {path}")
        fields = HEADER.unpack(raw)
    size = SPACINGS[key[3]]
    if (fields[:5] != (0x44444750, 2, *key[:3])
            or fields[5:9] != (*(v * 7 * size for v in key[:3]), size)
            or fields[9:13] != (8, 8, 8, 512) or fields[-4:-1] != (5324800, 1048576, 0)
            or not fields[-1]
            or path.stat().st_size != HEADER.size + fields[-4] + fields[-3]):
        raise ValueError(f"Incompatible solar page {path}")


def job_folder(root, job):
    folder = root / job["id"]
    if folder.parent != root or folder.resolve().parent != root.resolve() or folder.is_symlink():
        raise ValueError("Invalid district path")
    return folder


def bake_jobs(root, exe, pak, selected, compact_preview=False):
    """Run each GPU job with fresh outputs. Never reuse faces after a failed sweep."""
    plan = json.loads((root / "districts.json").read_text(encoding="ascii"))
    weather = plan_weather(plan)
    jobs = plan["jobs"]
    check_far_budget(jobs)
    if selected and set(selected) - {job["id"] for job in jobs}:
        raise ValueError("Unknown job ID")
    for job in jobs:
        if selected and job["id"] not in selected:
            continue
        folder = job_folder(root, job)
        print(f"Baking {folder.name}", flush=True)
        # A partial rerun must never put storm faces next to daylight irradiance.
        check_bake_weather(folder, weather)
        if weather is not None and not (folder / "weather.txt").exists():
            (folder / "weather.txt").write_text(weather, encoding="ascii")

        def run(tag, frames, pins, *extra):
            env = {k: v for k, v in os.environ.items()
                   if not k.startswith("TOURMALINE_") or k == "TOURMALINE_PIPELINE_CACHE_DIR"}
            common = dict(AA="off", BENCH_HIDDEN=1, RNG_SEED=42, RAY_HULLS=1,
                          CANOPY_FULL=1, CANOPY_BATCH=1, VOLUMETRIC=1)
            if weather is not None:
                common["WEATHER"] = weather
            env.update({"TOURMALINE_"+key: str(v) for key, v in {**common, **pins}.items()})
            with (folder / (tag + ".log")).open("xb") as log:
                subprocess.run([exe, "--pak", pak, "--bench", str(frames), "--disable_control",
                                "--present", "immediate", "--no-dlss", *extra], cwd=exe.parent,
                               env=env, stdout=log, stderr=subprocess.STDOUT, check=True)

        count = len(job["pages"])
        if count:
            rows = "".join("%d %d %d %d\n" % tuple(p) for p in job["pages"])
            if (folder / "pages.txt").read_text(encoding="ascii") != rows:
                raise ValueError(f"Plan and page list disagree in {folder}")
            run("solar", 128 + count * 184,
                dict(DDGI=1, DDGI_BAKE_PLAN=folder / "pages.txt", DDGI_BAKE_SOLAR=folder,
                     CAM_POS=",".join(map(str, job["eye"])), CAM_FWD=".98,-.1,.15",
                     BENCH_OUTPUT="640x360" if compact_preview else "3840x2160", RENDER_SCALE=.75))
            for key in job["pages"]:
                validate_page(folder / page_name(key), key)
        if not job["probes"]:
            continue
        # 48 settling frames for the first face of each probe, then 12 per face.
        faces = len(job["probes"]) * KEYS * 6
        run("capture", 32 + 36 * len(job["probes"]) + 12 * faces,
            dict(PROBE_SWEEP=folder / "sweep.json", TERRAIN_HFSHADOW="full", DDGI=0,
                 SSGI=0, SH9=0, BENCH_OUTPUT="512x512", RENDER_SCALE=1),
            "--without", "motion,ssr,dof")
        if not (folder / f"{faces-1}.rgba32f").is_file():
            raise ValueError(f"Incomplete GPU sweep in {folder}")


def checked_pages(jobs):
    names = set()
    for root, job in jobs:
        folder = job_folder(root, job)
        expected = {page_name(p): p for p in job["pages"]}
        if not expected:
            continue
        actual = (folder / "ddgimanifest").read_text(encoding="ascii").splitlines()
        if (len(expected) != len(job["pages"]) or sorted(actual) != sorted(expected)
                or names.intersection(expected)):
            raise ValueError(f"Missing, extra or duplicate DDGI pages in {folder}")
        for name, key in expected.items():
            validate_page(folder / name, key)
            yield tuple(key), folder / name
        names.update(expected)


def collect_pages(jobs, destination):
    names = []
    for _, path in checked_pages(jobs):
        shutil.copyfile(path, destination / path.name)
        names.append(path.name)
    (destination / "ddgimanifest").write_text("".join(n+"\n" for n in sorted(names)), encoding="ascii")


def audit_pages(jobs):
    """Check actual solar samples, including faces shared by different bake jobs."""
    import numpy as np

    paths = dict(checked_pages(jobs))
    if not paths:
        raise ValueError("No solar DDGI pages to audit")

    def read(key):
        # DDGI pages store x fastest. The final irradiance row per probe
        # carries relocation, and all solar keys share one set of moments.
        data = np.memmap(paths[key], offset=HEADER.size, mode="r", dtype="<f4")
        split = KEYS * 512 * 65 * 4
        return (data[:split].reshape(KEYS, 8, 8, 8, 65, 4),
                data[split:].reshape(8, 8, 8, 256, 2))

    empty = []
    totals = [0] * len(SPACINGS)
    valid = [0] * len(SPACINGS)
    faces = mismatches = 0
    examples = []
    for key in sorted(paths):
        path = paths[key]
        irr, moments = read(key)
        if (not np.isfinite(irr).all() or not np.isfinite(moments).all()
                or (irr[..., :64, :3] < 0).any() or (moments < 0).any()):
            raise ValueError(f"Invalid DDGI samples in {path}")
        mask = irr[..., :64, 3] > 0
        if (mask != mask[:1, ..., :1]).any():
            raise ValueError(f"Inconsistent probe validity in {path}")
        offsets = irr[..., -1, :3]
        if (np.abs(offsets - offsets[:1]) > 1e-4).any():
            raise ValueError(f"Inconsistent solar relocation in {path}")
        count = int(mask[0, ..., 0].sum())
        if not count:
            empty.append(path.name)
        totals[key[3]] += 1
        valid[key[3]] += count
        for axis in range(3):
            adjacent = list(key)
            adjacent[axis] += 1
            other = tuple(adjacent)
            if other not in paths:
                continue
            faces += 1
            nxt, visibility = read(other)
            # Slice the two mapped pages without retaining a world-sized array.
            high, low = [slice(None)] * 3, [slice(None)] * 3
            high[2 - axis], low[2 - axis] = -1, 0
            same_light = np.array_equal(irr[(slice(None), *high)], nxt[(slice(None), *low)])
            same_depth = np.array_equal(moments[tuple(high)], visibility[tuple(low)])
            if not (same_light and same_depth):
                mismatches += 1
                if len(examples) < 10:
                    examples.append(dict(a=path.name, b=paths[other].name,
                                         lightOrOffset=not same_light, visibility=not same_depth))
    return dict(pages=len(paths), pagesByLevel=totals, validProbesByLevel=valid,
                emptyPages=empty, sharedFaces=faces, mismatchedFaces=mismatches, examples=examples)


def check_bake_weather(folder, expected):
    stamp = folder / "weather.txt"
    if stamp.exists():
        if stamp.read_text(encoding="ascii") != expected:
            raise ValueError(f"Weather profile changed after baking {folder}")
    elif expected is not None and (any(folder.glob("*.log")) or any(folder.glob("*.ddgipage"))
                                    or any(folder.glob("*.rgba32f"))):
        raise ValueError(f"Missing weather stamp for baked output in {folder}")


def collection_jobs(roots):
    jobs, sites, pins = [], set(), []
    profiles = set()
    for folder in roots:
        data = json.loads((folder / "districts.json").read_text(encoding="ascii"))
        weather = plan_weather(data)
        profiles.add(weather)
        if len(profiles) > 1:
            raise ValueError("Cannot combine lighting plans with different weather profiles")
        pins.extend(valid_probe(dict(position=p[:3], radius=p[3])) for p in data["pins"])
        for job in data["jobs"]:
            check_bake_weather(job_folder(folder, job), weather)
            for probe in job["probes"]:
                x, y, z, radius = valid_probe(dict(position=probe[:3], radius=probe[3]))
                if (x, y, z) in sites:
                    raise ValueError("Duplicate probe across districts")
                sites.add((x, y, z))
            jobs.append((folder, job))
    if len(pins) > 64 or any(tuple(p[:3]) not in sites for p in pins):
        raise ValueError("Pinned site missing or over budget")
    check_far_budget(job for _, job in jobs)
    return jobs, len(sites)


def collect(root, out, additional=()):
    jobs, count = collection_jobs((root, *additional))
    if (not count and not any(job["pages"] for _, job in jobs)) or out.exists():
        raise ValueError("Expected nonempty plan and fresh output path")
    with tempfile.TemporaryDirectory(dir=out.parent) as tmp:
        staging = Path(tmp) / "joined"
        staging.mkdir()
        collect_pages(jobs, staging)
        if not count:
            staging.rename(out)
            return
        import numpy as np
        from forest_descent import probe_face
        with (staging / "capture.radiance").open("xb") as file:
            file.write(struct.pack("<4sIII", b"RCF2", 128, count, KEYS))
            for parent, job in jobs:
                if not job["probes"]:
                    continue
                folder = job_folder(parent, job)
                sweep = json.loads((folder / "sweep.json").read_text(encoding="ascii"))
                if sweep != dict(positions=[p[:3] for p in job["probes"]], keyCount=KEYS):
                    raise ValueError(f"Sweep no longer matches {folder}")
                for i, p in enumerate(job["probes"]):
                    file.write(struct.pack("<4f", *p))
                    for face in range(60*i, 60*(i+1)):
                        image = np.fromfile(folder / f"{face}.rgba32f", dtype="<f4")
                        file.write(probe_face(image, 128).tobytes())
        staging.rename(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    survey = commands.add_parser("plan")
    survey.add_argument("terrain", type=Path)
    survey.add_argument("--out", type=Path, help="Omit for a cost estimate only")
    survey.add_argument("--pins", type=Path, help="JSON array of position XYZ and radius objects")
    survey.add_argument("--spacing", type=float, default=2048)
    survey.add_argument("--sea-level", type=float, required=True)
    survey.add_argument("--batch", type=int, default=16)
    survey.add_argument("--bounds", type=float, nargs=4, metavar=("XMIN", "ZMIN", "XMAX", "ZMAX"))
    cover = commands.add_parser("coverage", help="Contiguous terrain DDGI without cubemap captures")
    cover.add_argument("terrain", type=Path)
    cover.add_argument("--out", type=Path)
    cover.add_argument("--sea-level", type=float, required=True)
    cover.add_argument("--level", type=int, choices=range(len(SPACINGS)), default=3)
    cover.add_argument("--bounds", type=float, nargs=4, metavar=("XMIN", "ZMIN", "XMAX", "ZMAX"))
    cover.add_argument("--canopy", type=float, default=64)
    cover.add_argument("--margin", type=float, default=24)
    cover.add_argument("--batch", type=int, default=384)
    for sub in (survey, cover):
        sub.add_argument("--weather", choices=WEATHER_PROFILES,
                         help="Pin one profile for both DDGI and cubemaps. Omit for authored weather.")
    bake = commands.add_parser("bake")
    bake.add_argument("--compact-preview", action="store_true",
                      help="Reduce only the offline DDGI host's raster preview to 640x360")
    bake.add_argument("root", type=Path)
    bake.add_argument("--exe", type=Path, required=True)
    bake.add_argument("--pak", type=Path, required=True)
    bake.add_argument("--job", action="append", help="Run selected job IDs only")
    audit = commands.add_parser("audit", help="Check shared probes and solar samples before packing")
    audit.add_argument("root", type=Path)
    audit.add_argument("--also", action="append", type=Path, default=[])
    audit.add_argument("--job", action="append", help="Audit only these completed districts")
    join = commands.add_parser("collect")
    join.add_argument("root", type=Path)
    join.add_argument("output", type=Path)
    join.add_argument("--also", action="append", type=Path, default=[],
                      help="Additional nonoverlapping jobs baked from the same world")
    args = parser.parse_args()
    if args.command == "bake":
        bake_jobs(args.root.resolve(), args.exe.resolve(), args.pak.resolve(), args.job, args.compact_preview)
        return
    if args.command == "audit":
        jobs, _ = collection_jobs((args.root, *args.also))
        if args.job:
            missing = set(args.job).difference(job["id"] for _, job in jobs)
            if missing:
                parser.error(f"Unknown districts: {sorted(missing)}")
            jobs = [(root, job) for root, job in jobs if job["id"] in args.job]
        result = audit_pages(jobs)
        print(json.dumps(result))
        if result["mismatchedFaces"]:
            raise SystemExit(2)
        return
    if args.command == "collect":
        collect(args.root, args.output, args.also)
        return
    if args.command == "coverage":
        data = coverage_plan(Heightfield(args.terrain), args.sea_level, args.level, args.bounds,
                             args.canopy, args.margin, args.batch)
    else:
        pins = json.loads(args.pins.read_text(encoding="utf-8")) if args.pins else []
        data = plan(Heightfield(args.terrain), pins, args.spacing, args.sea_level, args.batch, args.bounds)
    if args.weather:
        data["weather"] = args.weather
    print(json.dumps(dict(jobs=len(data["jobs"]), pins=len(data["pins"]), captures=data["probes"],
                          pages=data["pages"], solarPageBytes=data["pages"] * (6373376 + 120),
                          rawSweepBytes=data["probes"] * 60 * 512**2 * 16)))
    if args.out:
        write_jobs(args.out, data)


if __name__ == "__main__":
    main()
