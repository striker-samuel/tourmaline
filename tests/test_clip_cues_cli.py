# SPDX-License-Identifier: MIT
"""python tests/test_clip_cues_cli.py <ClipCues>"""
from pathlib import Path
import subprocess
import sys
import tempfile


def run(exe, path):
    def call(op, *args, take="1", fail=False):
        result = subprocess.run([exe, op, path, take, *args], capture_output=True, text=True)
        assert bool(result.returncode) == fail, result
        return result.stdout.split()[1] if not fail else None

    header = b'clip -name "same" -duration 2 -fps 30;\r\n'
    prefix = header + b'cue 0 sound "keep";\r\n' + header
    tail = b'// precise\r\nfuture 0.123456789012345;\r\n'
    path.write_bytes(prefix + tail)
    rev = call("list")
    next_rev = call("add", rev, "1.5", "sound", "hit")
    call("remove", rev, "0", fail=True)
    call("add", next_rev, "3", "effect", "bad", fail=True)
    call("list", take="2", fail=True)
    assert path.read_bytes() == prefix + b'cue 1.5 sound "hit";\r\n' + tail
    rev = call("replace", next_rev, "0", "0.5", "effect", "dust")
    assert path.read_bytes() == prefix + b'cue 0.5 effect "dust";\r\n' + tail
    assert call("list") == rev
    call("remove", rev, "0")
    assert path.read_bytes() == prefix + tail


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        for ext in (".anim", ".touranim"):
            run(sys.argv[1], Path(tmp) / ("walk" + ext))
