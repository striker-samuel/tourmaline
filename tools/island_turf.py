"""Cook high-resolution meadow turf from registered ground library inputs.

    python tools/island_turf.py LIBRARY DETAIL_DIRECTORY [--weave STUDY]

LIBRARY has ground/turf plus sources/{rocky_terrain_02,forest_ground_04}.
An optional square colour study covers one metre. The finished map spans
two metres and retains the original normal, roughness, height and AO layout.
"""
import argparse
from pathlib import Path

import cv2
import numpy as np

import island_materials as mats


def build(library, detail, weave=None):
    ground, sources = library/"ground", library/"sources"
    key, tint = mats.LAYERS[0]
    if not (ground/"turf").is_dir():
        raise ValueError("Expected measured ground/turf scans")

    def read(name, rgb=False):
        path = sources/key/(name+".png")
        src = cv2.imread(str(path), cv2.IMREAD_COLOR if rgb else cv2.IMREAD_GRAYSCALE)
        if src is None or src.shape[:2] != (1024, 1024):
            raise ValueError(f"Expected a 1024 square map at {path}")
        return src[..., ::-1] if rgb else src

    base = np.rint(read("Diffuse", True)*tint).clip(0, 249).astype("u1")
    xy = read("nor_gl", True)[..., :2].copy()
    xy[..., 1] = 255-xy[..., 1]
    maps = (base, xy, read("Rough"), read("AO"), read("Displacement"))
    color, normal, rough, cavity, height = mats.mix_floor(
        sources, ground, maps, False, turf_size=2048, weave=weave)
    stamps = []
    for path in sorted((ground/"turf/stones").glob("Aset_rock_granite_*.npz")):
        with np.load(path, allow_pickle=False) as scan:
            stamps.append(mats.stone_stamp(scan["vertices"], scan["indices"]))
    if stamps:
        color, normal, height, rough, cavity = mats.gravel_caps(
            stamps, color, normal, height, rough, cavity, bed="pasture")
    detail.mkdir(exist_ok=True, parents=True)
    file = detail/(key+".npz")
    np.savez(file, color=np.dstack((color, rough)), relief=np.dstack((normal, height, cavity)))
    return file


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("library", type=Path)
    parser.add_argument("detail", type=Path)
    parser.add_argument("--weave", type=Path, help="One-metre colour study, at least 1024 square")
    args = parser.parse_args()
    print(build(args.library, args.detail, args.weave))
