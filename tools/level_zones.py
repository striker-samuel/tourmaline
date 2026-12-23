"""MessagePack level maps. Run once to migrate an existing JSON map."""
import argparse
from pathlib import Path

import msgpack


def read_zones(path):
    data = msgpack.unpackb(path.read_bytes(), raw=False)
    if not isinstance(data, dict):
        raise ValueError(f"Expected a level map in {path}")
    return data


def write_zones(path, data):
    if not isinstance(data, dict):
        raise ValueError("Expected a level map")
    path.write_bytes(msgpack.packb(data, use_bin_type=True))


if __name__ == "__main__":
    import json

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    source = parser.parse_args().source
    target = source.with_suffix(".msgpack")
    if target.exists():
        parser.error(f"{target} already exists")
    write_zones(target, json.loads(source.read_text(encoding="utf-8")))
