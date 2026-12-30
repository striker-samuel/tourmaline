"""Reimport existing island geometry with the same LOD recipe as a full population build.

Run python tools/island_import.py --bin BUILD_DIR path/to/Island.gltf after
a change to mesh processing. Run Cook and Pak separately to publish the result.
"""
import argparse
from pathlib import Path
import subprocess


def import_geometry(tools: Path, source: Path):
    # Keep the close mesh and the island's two extra distant cliff levels.
    # The renderer chooses the level from projected geometric error.
    tools = tools.resolve()
    subprocess.run([tools / "Import", source.resolve(), "--lods", "on", "--meshlets", "on",
                    "--lod-ratios", "0.75,0.5,0.3,0.15,0.065,0.025", "--lod-error", "0.045",
                    "--impostor", "off", "--force"], cwd=tools, check=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", required=True, type=Path, help="Directory containing Import")
    parser.add_argument("source", type=Path, help="Island.gltf from the existing population")
    args = parser.parse_args()
    import_geometry(args.bin, args.source)
