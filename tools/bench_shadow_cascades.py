#!/usr/bin/env python3
# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Phase-1 shadow-cascade benchmark: sweep TOURMALINE_CASCADE_MAX_DISTANCE x
TOURMALINE_SHADOW_LODBUDGET and report per-cascade casters, submitted triangles
and the selected-LOD distribution, plus the total shadow PCF raster time.

Run from the repo root; the App executable + pak are resolved relative to it.

  python tools/bench_shadow_cascades.py --pak sponza_grid32.pak \
      --distances 200,400,800,1150 --budgets 2,4,8,16,32
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
APP = REPO / "out" / "build" / "x64-Release" / "App.exe"
CONTENT = REPO / "out" / "build" / "x64-Release" / "content" / "paks"

RE_PCF = re.compile(r"shadow GPU pcf raster\s+([0-9.]+)\s*ms")
RE_FRAME = re.compile(r"avg frame\s+([0-9.]+)\s*ms")
RE_SPLITS = re.compile(r"splits near=([0-9.]+) c0=([0-9.]+) c1=([0-9.]+) c2=([0-9.]+) far=([0-9.]+)")
RE_CASCADE = re.compile(
    r"cascade(\d+) casters=(\d+) tris=(\d+) lod:(.*)")
RE_LOD = re.compile(r"(\d+):(\d+)")


def run_config(distance, budget, pak, bench, camera, fwd):
    env = dict(__import__("os").environ)
    env["TOURMALINE_CAPTURE"] = "-1"
    env["TOURMALINE_AUTO_EXPOSURE"] = "0"
    env["TOURMALINE_SHADOW_CASTERS_DIAG"] = "1"
    env["TOURMALINE_CASCADE_MAX_DISTANCE"] = str(distance)
    env["TOURMALINE_SHADOW_LODBUDGET"] = str(budget)
    if camera:
        env["TOURMALINE_CAM_POS"] = camera
    if fwd:
        env["TOURMALINE_CAM_FWD"] = fwd
    cmd = [
        str(APP), "--pak", str(CONTENT / pak), "--scene", "scene",
        "--disable_control", "--bench", str(bench), "--present", "immediate",
    ]
    proc = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=600)
    return proc.stdout + proc.stderr


def parse(out):
    result = {"pcf_ms": None, "frame_ms": None, "splits": None, "cascades": {}}
    for line in out.splitlines():
        m = RE_PCF.search(line)
        if m:
            result["pcf_ms"] = float(m.group(1))
        m = RE_FRAME.search(line)
        if m:
            result["frame_ms"] = float(m.group(1))
        m = RE_SPLITS.search(line)
        if m and result["splits"] is None:
            result["splits"] = tuple(float(x) for x in m.groups())
        m = RE_CASCADE.search(line)
        if m:
            ci = int(m.group(1))
            lod = {}
            for lm in RE_LOD.finditer(m.group(4)):
                lod[int(lm.group(1))] = int(lm.group(2))
            # keep the LAST diagnostic print (steady state)
            result["cascades"][ci] = {
                "casters": int(m.group(2)),
                "tris": int(m.group(3)),
                "lod": lod,
            }
    return result


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--pak", default="sponza_grid32.pak")
    p.add_argument("--distances", default="200,400,800,1150")
    p.add_argument("--budgets", default="2,4,8,16,32")
    p.add_argument("--bench", type=int, default=130)
    p.add_argument("--camera", default="0,300,-600")
    p.add_argument("--fwd", default="0,-0.443,0.897")
    args = p.parse_args(argv)

    distances = [int(x) for x in args.distances.split(",")]
    budgets = [float(x) for x in args.budgets.split(",")]

    print(f"# pak={args.pak} bench={args.bench}")
    print("# dist  budget  pcf_ms  frame_ms  | per-cascade casters/tris(lod)")
    rows = []
    for d in distances:
        for b in budgets:
            out = run_config(d, b, args.pak, args.bench, args.camera, args.fwd)
            r = parse(out)
            casc = r["cascades"]
            total_cast = sum(c["casters"] for c in casc.values())
            total_tris = sum(c["tris"] for c in casc.values())
            detail = " ".join(
                f"c{ci}:{c['casters']}/{c['tris']//1000}k[{'/'.join(f'{l}:{n}' for l, n in sorted(c['lod'].items()))}]"
                for ci, c in sorted(casc.items())
            )
            print(f"{d:5d}  {b:6g}  {r['pcf_ms'] or -1:7.2f}  {r['frame_ms'] or -1:8.2f}  | "
                  f"cast={total_cast} tris={total_tris//1000}k | {detail}")
            rows.append((d, b, r["pcf_ms"], r["frame_ms"], total_cast, total_tris))
            sys.stdout.flush()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
