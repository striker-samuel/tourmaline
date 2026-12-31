#!/usr/bin/env python3
# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Exchange terrain source tiles with a DCC. See docs/terrain_bridge.md."""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import math
import os
from pathlib import Path
import shutil
import sys
import tempfile
import time

import numpy as np
from PIL import Image

MASKS = ("blend", "attribute_g", "attribute_b", "coverage")
LAYERS = ("height", *MASKS)
MANIFEST = "terrain-bridge.json"


def publish_directory(stage, destination):
    """Retry transient Windows directory locks without replacing an existing target."""
    for attempt in range(6):
        try:
            stage.rename(destination)
            return
        except PermissionError as exc:
            if (getattr(exc, "winerror", None) not in (5, 32) or
                    destination.exists() or attempt == 5):
                raise
            time.sleep(.02 * (attempt + 1))


def digest(data):
    return hashlib.sha256(data).hexdigest()


def layout(source):
    raw = (source / "terrain.meta").read_bytes()
    values = {}
    for line in raw.decode("utf-8").splitlines():
        if line.strip() and not line.lstrip().startswith("#"):
            key, value = line.split("=", 1)
            values[key.strip()] = value.strip()
    if values["packing"] != "rg16" or float(values["hRes"]) != 1024:
        raise ValueError("Expected rg16 source with hRes=1024")
    world = {k: float(values[k]) for k in
             ("baseY", "range", "originX", "originZ", "worldSize", "hTileSize", "gBlock")}
    if not all(map(math.isfinite, world.values())) or world["range"] <= 0:
        raise ValueError("Invalid terrain scale or origin")
    size = world["worldSize"]
    for key in ("hTileSize", "gBlock"):
        pitch = world[key]
        if not (0 < size <= 40000 and pitch > 0):
            raise ValueError("Invalid terrain dimensions")
        count = round(size / pitch)
        if not 1 <= count <= 512 or abs(count * pitch - size) > 0.5:
            raise ValueError(f"Invalid grid for {key}")
    return {"meta_sha256": digest(raw), "world": world}


def grids(world, layers, region):
    # Region coordinates are offsets from the low X/Z corner in metres.
    x, z, size = region or (0, 0, world["worldSize"])
    for prefix, side, key, names in (("h", 1024, "hTileSize", ("height",)),
                                     ("m", 256, "gBlock", MASKS)):
        selected = [name for name in names if name in layers]
        if not selected:
            continue
        pitch = world[key]
        total = round(world["worldSize"] / pitch)
        tx, tz, count = (round(v / pitch) for v in (x, z, size))
        if (min(tx, tz) < 0 or count < 1 or max(tx, tz) + count > total or
                (region and any(abs(v - i * pitch) > 1e-4
                                for v, i in zip(region, (tx, tz, count))))):
            raise ValueError(f"Region must be inside the world and aligned to {key} ({pitch} m)")
        # Fits the 40 km Bistro mask atlas. Larger sources use aligned regions.
        if count * side > 10240:
            raise ValueError("Atlas exceeds 10240 pixels per side. Export a smaller --region")
        yield prefix, side, selected, tx, tz, count


def tiles(prefix, side, tx, tz, count):
    for j in range(count):
        for i in range(count):
            yield (f"{prefix}_{tx+i:02d}_{tz+j:02d}.png",
                   np.s_[j*side:(j+1)*side, i*side:(i+1)*side])


def read_tile(path, side):
    if path.is_symlink():
        raise ValueError(f"Refusing a linked source tile: {path}")
    raw = path.read_bytes()
    with Image.open(io.BytesIO(raw)) as im:
        # Pillow also exposes 16-bit RGBA as RGBA8. Check the IHDR depth directly.
        if (im.format != "PNG" or im.size != (side, side) or im.mode != "RGBA"
                or im.n_frames != 1 or raw[24] != 8):
            raise ValueError(f"{path}: expected {side} square RGBA8 PNG")
        return raw, np.array(im)


def plane(pixels, name):
    if name == "height":
        return pixels[..., 0].astype(np.uint16) * 256 + pixels[..., 1]
    return pixels[..., MASKS.index(name)]


def photoshop_height(values):
    """16-bit grayscale PNG as read and saved by Photoshop CS6 (32,769 levels)."""
    # Below the midpoint odd samples round up. Above it even samples round down.
    # Measured over a full ramp, including the 32768 and 32769 fixed points.
    return np.where(values <= 32768, values + (values & 1), values - (1 - (values & 1)))


def fingerprint(array):
    # Include only sample values, independent of PNG compression or host byte order.
    return digest(array.astype("<u2" if array.itemsize == 2 else "u1", copy=False).tobytes())


def save_manifest(path, data):
    path.write_text(json.dumps(data, indent=2, allow_nan=False) + "\n", encoding="utf-8")


def quantize(metres, world):
    # Work in strips to bound the temporary double-precision arrays.
    height = np.empty(metres.shape, dtype=np.uint16)
    for start in range(0, len(height), 256):
        rows = slice(start, start + 256)
        samples = (metres[rows].astype(np.float64) - world["baseY"]) * (65535 / world["range"])
        if not np.isfinite(samples).all() or samples.min() <= -0.5 or samples.max() >= 65535.5:
            raise ValueError("Non-finite or out-of-range TIFF elevation")
        height[rows] = np.rint(samples)
    return height


def export_maps(source, folder, layers=LAYERS, region=None, flip_z=False, metres=False):
    data = layout(source)
    world = data["world"]
    data.update(version=1, region=region, flip_z=flip_z, metres=metres, layers={}, baseline={})
    if folder.exists():
        raise ValueError("Choose a new exchange folder to avoid overwriting DCC work")
    folder.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=folder.parent) as tmp:
        stage = Path(tmp) / "export"
        stage.mkdir()
        for prefix, side, names, tx, tz, count in grids(world, layers, region):
            width = count * side
            maps = {n: np.empty((width, width), np.uint16 if n == "height" else np.uint8)
                    for n in names}
            for file, rect in tiles(prefix, side, tx, tz, count):
                _, pixels = read_tile(source / file, side)
                data["baseline"][file] = {}
                for name, atlas in maps.items():
                    atlas[rect] = plane(pixels, name)
                    data["baseline"][file][name] = fingerprint(atlas[rect])
            for name, atlas in maps.items():
                suffix = "png"
                if metres and name == "height":
                    values = np.arange(65536, dtype=np.float64)
                    lut = (world["baseY"] + values * (world["range"] / 65535)).astype(np.float32)
                    if not np.array_equal(quantize(lut, world), values):
                        raise ValueError("Float precision insufficient for this terrain. Use PNG")
                    atlas = lut[atlas]
                    suffix = "tif"
                Image.fromarray(atlas[::-1] if flip_z else atlas).save(stage / f"{name}.{suffix}")
                pitch = world["hTileSize" if prefix == "h" else "gBlock"]
                data["layers"][name] = dict(width=width, bits=atlas.itemsize * 8,
                                            metres_per_pixel=pitch / side,
                                            min_x=world["originX"] + tx * pitch,
                                            min_z=world["originZ"] + tz * pitch)
        save_manifest(stage / MANIFEST, data)
        publish_directory(stage, folder)
    return data["layers"]


def read_map(folder, name, width, data):
    height = name == "height"
    flip = data["flip_z"]
    if height and data["metres"]:
        path = folder / "height.tif"
        with Image.open(path) as im:
            if (im.format != "TIFF" or im.mode != "F" or im.size != (width, width)
                    or im.n_frames != 1 or im.tag_v2.get(274, 1) != 1):
                raise ValueError(f"{path}: expected {width} square float32 grayscale TIFF")
            atlas = quantize(np.asarray(im), data["world"])
            return atlas[::-1] if flip else atlas
    path = folder / f"{name}.png"
    bits = 16 if height else 8
    with Image.open(path) as im:
        if (im.format != "PNG" or im.size != (width, width) or im.n_frames != 1 or
                im.mode not in (("I;16", "I") if height else ("L",)) or "transparency" in im.info):
            raise ValueError(f"{path}: expected {width} square grayscale {bits}-bit PNG")
        atlas = np.array(im, dtype=np.uint16 if height else np.uint8)
        return atlas[::-1] if flip else atlas


def publish(source, folder, stage, changed, data, original):
    # All encodes and backups finish before the first replacement. Keep backups
    # outside the watched source tree, including the previous sync baseline.
    manifest = folder / MANIFEST
    backup = Path(tempfile.mkdtemp(prefix="backup-", dir=folder))
    (backup / MANIFEST).write_bytes(original)
    for file, expected in changed.items():
        raw = (source / file).read_bytes()
        if digest(raw) != expected:
            raise ValueError(f"{file} changed during import")
        (backup / file).write_bytes(raw)
    if manifest.read_bytes() != original or layout(source)["meta_sha256"] != data["meta_sha256"]:
        raise ValueError("Manifest or terrain metadata changed during import")
    written = []
    try:
        for file in changed:
            if digest((source / file).read_bytes()) != changed[file]:
                raise ValueError(f"{file} changed during publication")
            os.replace(stage / file, source / file)
            written.append(file)
        # Exchange and source can be on different volumes.
        with tempfile.TemporaryDirectory(dir=folder) as temp:
            pending = Path(temp) / MANIFEST
            save_manifest(pending, data)
            os.replace(pending, manifest)
    except BaseException:
        for file in written:
            shutil.copyfile(backup / file, stage / file)
            os.replace(stage / file, source / file)
        raise
    return str(backup)


def import_maps(source, folder, layers=None, dry_run=False, *, patch_out=None, review=None,
                photoshop=False):
    """Review, publish in place or produce a verified set of replacement tiles.

    The editor only requests patches. Its asset pipeline creates the new
    scene and keeps the open terrain and the exchange baseline untouched.
    """
    if patch_out is not None:
        if dry_run or not review:
            raise ValueError("A tile patch requires a previous dry-run review")
        if patch_out.exists() or patch_out.is_symlink():
            raise ValueError("Patch directory must be new")
        if source.resolve() in patch_out.resolve().parents:
            raise ValueError("Keep the patch outside the source directory")
    elif review is not None:
        raise ValueError("Use --review with --patch-out")
    original = (folder / MANIFEST).read_bytes()
    data = json.loads(original)
    current = layout(source)
    if (data["version"] != 1 or any(data[k] != v for k, v in current.items()) or
            type(data["flip_z"]) is not bool or type(data["metres"]) is not bool):
        raise ValueError("Incompatible bridge or changed terrain.meta. Export again")
    layers = layers or list(data["layers"])
    if not layers or not set(layers) <= set(LAYERS).intersection(data["layers"]):
        raise ValueError("Select layers present in this export")
    changed = {}
    counts = dict.fromkeys(layers, 0)
    check = hashlib.sha256(original)
    # Bind approval to the selected layers, decoded DCC samples and current
    # source tiles. A second edit between review and publication needs review.
    check.update(json.dumps(sorted(layers)).encode("utf-8"))
    if photoshop:
        if data["metres"] or "height" not in layers:
            raise ValueError("Photoshop rounding requires a PNG height map")
        check.update(b"photoshop-cs6-height")
    parent = patch_out.parent if patch_out is not None else (None if dry_run else source)
    with tempfile.TemporaryDirectory(dir=parent) as tmp:
        stage = Path(tmp) / "tiles"
        stage.mkdir()
        for prefix, side, names, tx, tz, count in grids(current["world"], layers, data["region"]):
            maps = {n: read_map(folder, n, count * side, data)
                    for n in names}
            for file, rect in tiles(prefix, side, tx, tz, count):
                baseline = data["baseline"][file]
                raw, pixels = read_tile(source / file, side)
                source_hash = digest(raw)
                check.update(source_hash.encode("ascii"))
                for name, atlas in maps.items():
                    patch = atlas[rect]
                    new = fingerprint(patch)
                    check.update(new.encode("ascii"))
                    if new == baseline[name]:
                        continue  # Preserve independent edits on the source side.
                    old = plane(pixels, name)
                    if fingerprint(old) != baseline[name]:
                        raise ValueError(f"Conflicting source edits in {file} ({name}). Export again")
                    if photoshop and name == "height":
                        # Only restore samples equal to the exact conversion of
                        # this source pixel. An arbitrary one-step delta is an edit.
                        patch = np.where(patch == photoshop_height(old), old, patch)
                        new = fingerprint(patch)
                        if new == baseline[name]:
                            continue
                    counts[name] += int(np.count_nonzero(old != patch))
                    if name == "height":
                        pixels[..., 0] = patch >> 8
                        pixels[..., 1] = patch & 255
                    else:
                        pixels[..., MASKS.index(name)] = patch
                    baseline[name] = new
                    changed[file] = source_hash
                if file in changed and not dry_run:
                    Image.fromarray(pixels).save(stage / file)
                    if not np.array_equal(read_tile(stage / file, side)[1], pixels):
                        raise ValueError(f"Failed to verify {file}")
        backup = None
        if patch_out is not None:
            if check.hexdigest() != review or (folder / MANIFEST).read_bytes() != original:
                raise ValueError("Exchange or terrain changed since review. Review again")
            if not changed:
                raise ValueError("The exchange has no changed tiles")
            publish_directory(stage, patch_out)
        elif changed and not dry_run:
            backup = publish(source, folder, stage, changed, data, original)
    return dict(dry_run=dry_run, changed_pixels=counts, tiles=list(changed), backup=backup,
                review=check.hexdigest())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    for action in ("export", "import"):
        cmd = commands.add_parser(action)
        cmd.add_argument("source", type=Path, help="directory containing terrain.meta")
        cmd.add_argument("folder", type=Path, help="external exchange directory")
        cmd.add_argument("--layers", nargs="+", choices=LAYERS, help="default: all available")
        cmd.add_argument("--report", type=Path, help="write JSON to a new file instead of stdout")
        if action == "export":
            cmd.add_argument("--region", type=float, nargs=3, metavar=("X", "Z", "SIZE"),
                             help="tile-aligned offsets and square size in metres")
            cmd.add_argument("--metres", action="store_true", help="float32 height TIFF in world metres")
            cmd.add_argument("--flip-z", action="store_true", help="top row at high Z")
        else:
            cmd.add_argument("--photoshop", action="store_true",
                             help="preserve unchanged heights rounded by Photoshop CS6")
            cmd.add_argument("--dry-run", action="store_true", help="validate and count changes")
            cmd.add_argument("--patch-out", type=Path, help="emit changed tiles in a new directory without publishing")
            cmd.add_argument("--review", help="review id from the preceding dry run")
    args = parser.parse_args()
    report = args.report.open("x", encoding="utf-8") if args.report else None
    try:
        source, folder = args.source.resolve(), args.folder.resolve()
        if source == folder or source in folder.parents:
            raise ValueError("Keep the exchange folder outside the source directory")
        if args.command == "export":
            result = export_maps(source, folder, args.layers or LAYERS, args.region, args.flip_z, args.metres)
        else:
            result = import_maps(source, folder, args.layers, args.dry_run,
                                 patch_out=args.patch_out, review=args.review, photoshop=args.photoshop)
        print(json.dumps(result, indent=2), file=report)
    except (OSError, ValueError, KeyError, TypeError, OverflowError, Image.DecompressionBombError) as e:
        if report:
            print(json.dumps({"error": str(e)}), file=report)
        parser.exit(1, f"terrain bridge: {e}\n")
    finally:
        if report:
            report.close()


if __name__ == "__main__":
    main()
