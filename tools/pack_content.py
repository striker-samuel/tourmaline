#!/usr/bin/env python3
# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

"""Create one portable App archive from a release build and a cooked content store."""

import argparse
import mmap
from pathlib import Path
import tempfile
import zipfile

if __package__:
    from .pak_browser import load_tapp, parse_pak, tapp_pak_path
else:
    from pak_browser import load_tapp, parse_pak, tapp_pak_path


def cooked_files(store):
    root = (store / "paks").resolve(strict=True)
    files = {}
    for path in sorted(root.rglob("*")):
        relative = path.relative_to(root)
        if any(part.startswith(".") for part in relative.parts):
            continue
        if path.name == "engine-shaders.pak" or not path.is_file():
            continue
        if path.suffix.lower() not in (".pak", ".tapp") and path.name != "THIRD_PARTY_NOTICES.md":
            continue
        if root not in path.resolve().parents:
            raise ValueError(f"{path} points outside the cooked store")
        files[path] = Path("content/paks") / relative
    if not any(path.suffix.lower() == ".pak" for path in files):
        raise ValueError(f"No cooked scene paks under {root}")
    for path in files:
        if path.suffix.lower() == ".tapp":
            manifest = load_tapp(str(path))
            if not manifest.valid:
                raise ValueError(f"{path}: {manifest.error}")
            for name in manifest.paks:
                if tapp_pak_path(manifest, name) not in files:
                    raise ValueError(f"{path}: missing packaged member {name}")
    return files


def runtime_files(app):
    build = app.parent
    files = {app: Path(app.name), build / "engine-shaders.pak": Path("engine-shaders.pak")}
    for folder in ("fonts", "luts"):
        for path in (build / "content" / folder).rglob("*"):
            if path.is_file():
                files[path] = path.relative_to(build)
    # Never sweep a development directory for executables or plugins.
    for name in ("SDL3.dll", "embree4.dll", "ktx.dll", "tbb12.dll", "tbbmalloc.dll",
                 "OptickCore.dll", "dxcompiler.dll", "dxil.dll", "NvLowLatencyVk.dll",
                 "nvngx_dlss.dll", "nvngx_dlss.license.txt", "sl.common.dll", "sl.dlss.dll", "sl.interposer.dll",
                 "GFSDK_Aftermath_Lib.x64.dll"):
        if (build / name).is_file():
            files[build / name] = Path(name)
    for path in build.glob("libSDL3.so*"):
        if path.is_file():
            files[path] = Path(path.name)
    for name in ("LICENSE.md", "LICENSE-MIT-2026.txt", "THIRD_PARTY_NOTICES.md"):
        files[Path(__file__).resolve().parents[1] / name] = Path(name)
    return files


def pack(app, store):
    files = {**runtime_files(app), **cooked_files(store)}
    output = app.parent / "Tourmaline.zip"
    # Cooked pages are already compressed. Stream them through ZIP64, validate
    # their SMPA directories without loading multi-GB packages into Python RAM,
    # and publish only a complete archive. No persistent second staging tree.
    with tempfile.TemporaryDirectory(dir=app.parent) as tmp:
        pending = Path(tmp) / output.name
        with zipfile.ZipFile(pending, "w", allowZip64=True) as archive:
            for path, dest in files.items():
                if path.suffix.lower() == ".pak":
                    with path.open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as data:
                        pak = parse_pak(str(path), data)
                        if not pak.valid or not pak.crc_ok:
                            raise ValueError(f"{path}: {pak.error or 'TOC CRC mismatch'}")
                        # Slice a view rather than copying entire pages for each CRC.
                        with memoryview(data) as pages:
                            pak.data = pages
                            errors = pak.verify_all()
                            if errors:
                                raise ValueError(f"{path}: {errors[0]}")
                archive.write(path, dest.as_posix())
        pending.replace(output)
    return output


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--app", type=Path, required=True)
    parser.add_argument("--content-dir", type=Path, required=True)
    args = parser.parse_args()
    try:
        print(f"Packed {pack(args.app.resolve(), args.content_dir)}")
    except (ValueError, OSError) as exc:
        parser.error(str(exc))
