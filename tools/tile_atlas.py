# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Pack UV-bounded material tiles or sprites into aligned KTX2 texture sheets.

Usage: python tools/tile_atlas.py tiles.json output_dir
See docs/tile_atlas.md. Pillow is only required by the offline packer.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import subprocess
import tempfile

import texture_tileset


def uv(rect, u, v, *, turns=0, flip_u=False, flip_v=False):
    """Return glTF UVs. Reflect in local space, then rotate in quarter turns."""
    if not (0 <= u <= 1 and 0 <= v <= 1):
        raise ValueError("split repeating geometry at tile boundaries first")
    if flip_u:
        u = 1 - u
    if flip_v:
        v = 1 - v
    for _ in range(turns % 4):
        u, v = 1 - v, u
    x, y, w, h = rect
    return x + u * w, y + v * h


def _positive(value):
    if type(value) is not int or value < 1:
        raise ValueError(f"expected a positive integer, got {value!r}")
    return value


def layout(recipe):
    from PIL import Image

    recipe = Path(recipe)
    plan = json.loads(recipe.read_text(encoding="utf-8-sig"))
    cols = _positive(plan["columns"])
    w, h = map(_positive, plan["size"])
    margin = _positive(plan["gutter"])
    layers, tiles = plan["layers"], plan["tiles"]
    if not layers or not tiles or cols > len(tiles):
        raise ValueError("empty grid, empty layers or too many columns")
    rows = (len(tiles) + cols - 1) // cols
    cw, ch = w + 2 * margin, h + 2 * margin
    width, height = cw * cols, ch * rows
    if max(width, height) > 16384:
        raise ValueError("atlas exceeds 16384 texels")
    result = {"size": [width, height], "gutter": margin, "layers": {}, "tiles": {}}
    for i, tile in enumerate(tiles):
        name = tile["name"]
        if not name or name in result["tiles"] or set(tile["files"]) != set(layers):
            raise ValueError(f"incomplete or duplicate tile {name!r}")
        x, y = i % cols * cw + margin, i // cols * ch + margin
        result["tiles"][name] = {
            "pixels": [x, y, w, h],
            "uv": [x / width, y / height, w / width, h / height],
        }
    sheets = {}
    for key, layer in layers.items():
        name = layer["file"]
        if not name.lower().endswith(".ktx2") or any(c in name for c in "/\\:"):
            raise ValueError("layer file must be a KTX2 basename")
        if any(name.casefold() == other.casefold() for other in sheets):
            raise ValueError("duplicate output")
        scale = _positive(layer.get("divisor", 1))
        if w % scale or h % scale or margin % scale:
            raise ValueError("layer divisor must divide size and gutter exactly")
        if scale != 1 and layer.get("filter") != "linear-data":
            raise ValueError("box filtering is for linear data only")
        pad = margin // scale
        atlas = None
        for tile in tiles:
            src = recipe.parent / tile["files"][key]
            with Image.open(src) as im:
                if im.size != (w, h) or im.mode not in ("L", "RGB", "RGBA"):
                    raise ValueError(f"{src} must match tile size and use L, RGB or RGBA")
                if atlas is None:
                    atlas = Image.new(im.mode, (width // scale, height // scale))
                elif im.mode != atlas.mode:
                    raise ValueError(f"mixed pixel formats in {key}")
                if scale > 1:
                    im = im.reduce(scale)
                x, y, _, _ = result["tiles"][tile["name"]]["pixels"]
                # Extrude all four edge strips and four corners separately.
                for a, b, dx, dw in _spans(im.width, pad):
                    for c, d, dy, dh in _spans(im.height, pad):
                        part = im.crop((a, c, b, d))
                        if part.size != (dw, dh):
                            part = part.resize((dw, dh), Image.Resampling.NEAREST)
                        atlas.paste(part, (x // scale + dx, y // scale + dy))
        sheets[name] = atlas
        # Mip footprints beyond this can reach another tile. No runtime LOD clamp.
        level = 0
        while 2 ** (level + 1) <= pad and not any(
            t % (2 ** (level + 1)) for t in (cw // scale, ch // scale, pad)
        ):
            level += 1
        result["layers"][key] = {
            "file": name, "size": list(atlas.size), "gutter": pad,
            "lastAlignedGutterMip": level,
            "transfer": "linear" if layer.get("filter") == "linear-data" else "srgb",
        }
    return result, sheets


def pack(recipe, output):
    recipe, output = Path(recipe), Path(output)
    result, sheets = layout(recipe)
    output.mkdir(parents=True, exist_ok=True)
    result["tileset"] = output.resolve().name + ".tileset"
    with tempfile.TemporaryDirectory(dir=output) as temp:
        images = []
        for layer in result["layers"].values():
            # Only publish KTX2. The offline encoder needs a temporary raster input.
            source = Path(temp) / "sheet.png"
            sheets[layer["file"]].convert("RGBA").save(source)
            target = Path(temp) / layer["file"]
            extra = []
            if layer["lastAlignedGutterMip"]:
                extra = ["--generate-mipmap", "--mipmap-filter", "box", "--levels",
                         str(1 + layer["lastAlignedGutterMip"])]
            fmt = "R8G8B8A8_SRGB" if layer["transfer"] == "srgb" else "R8G8B8A8_UNORM"
            subprocess.run(["ktx", "create", "--format", fmt, "--zstd", "5",
                            "--assign-tf", layer["transfer"], *extra, source, target], check=True)
            images.append(target)
        texture_tileset.pack(images, output / result["tileset"])
    (output / (recipe.stem + ".atlas.json")).write_text(
        json.dumps(result, indent=2) + "\n", encoding="utf-8"
    )
    return result


def _spans(length, pad):
    return [(0, 1, -pad, pad), (0, length, 0, length), (length - 1, length, length, pad)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("recipe", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        result = pack(args.recipe, args.output)
    except (ValueError, KeyError, TypeError, OSError, subprocess.CalledProcessError) as exc:
        parser.error(str(exc))
    print(f'{len(result["tiles"])} tiles, {len(result["layers"])} layers, '
          f'{result["size"][0]} x {result["size"][1]}')


if __name__ == "__main__":
    main()
