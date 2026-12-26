#!/usr/bin/env python3
"""Compare the HEAD scatter shader with four placement field arms on one device."""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import random
from statistics import mean, median
import subprocess

from benchmark_environment import sample_environment


ARMS = ("head", "baseline", "schedule", "direct", "combined")


def parse_samples(text):
    """Reject missing timestamps and partial or contaminated work."""
    samples = {"FIELD_GPU": [], "FIELD_CPU": []}
    work = None
    for line in text.splitlines():
        if line.startswith("FIELD_WORK "):
            if work is not None:
                raise ValueError("duplicate workload")
            work = tuple(map(int, line.split()[1:]))
        if line.startswith(("FIELD_GPU ", "FIELD_CPU ")):
            key, number, *values = line.split()
            rows = samples[key]
            row = list(map(float, values))
            width = len(ARMS) if key == "FIELD_GPU" else 2
            if (int(number) != len(rows) or len(row) != width or
                    any(not math.isfinite(x) or x <= 0 for x in row)):
                raise ValueError(f"invalid sample {line}")
            rows.append(row)
    if (not work or len(work) != 3 or work[2] <= 0 or not 0 < work[1] <= work[0] or
            len(samples["FIELD_GPU"]) != 201 or len(samples["FIELD_CPU"]) != 10 or
            "PASS gpu.field-benchmark" not in text):
        raise ValueError("incomplete or unverified run")
    return work, samples["FIELD_GPU"], samples["FIELD_CPU"]


def gain(a, b):
    # Resample whole paired runs. In-flight neighbors are correlated.
    rng = random.Random(453)
    pairs = list(zip(a, b, strict=True))

    def speedup(batch):
        x, y = zip(*batch)
        return 100 * (1 - median(y) / median(x))

    boot = sorted(speedup(rng.choices(pairs, k=len(pairs))) for _ in range(5000))
    return {"percent": speedup(pairs), "bootstrap95": [boot[125], boot[4874]]}


def summarize(runs):
    work, _, _ = runs[0]
    if any(w != work for w, _, _ in runs):
        raise ValueError("completed work changed between runs")
    result = {"candidates": work[0], "accepted": work[1], "dispatches_per_batch": work[2],
              "runs": len(runs)}
    for kind, column, labels in (("scatter", 1, ARMS), ("cpu_replay", 2, ("reference", "scheduled"))):
        means = {}
        for i, label in enumerate(labels):
            series = [[row[i] for row in r[column]] for r in runs]
            first = [s[0] for s in series] if column == 1 else []
            measured = [s[1:] if first else s for s in series]
            means[label] = [mean(s) for s in measured]
            flat = sorted(x for s in measured for x in s)
            ms = median(means[label])
            entry = {"run_means_ms": means[label], "median_ms": ms, "samples": len(flat),
                     "ns_per_candidate": ms * 1e6 / work[0], "worst_ms": max(flat)}
            if first:
                entry["first_batch_ms_per_dispatch"] = first
                for p in (95, 99):
                    entry[f"p{p}_ms"] = flat[math.ceil(len(flat) * p / 100) - 1]
            for ref in labels[:1] + (("baseline", "schedule") if label == "combined" else ()):
                if ref != label:
                    entry["gain_vs_" + ref] = gain(means[ref], means[label])
            result.setdefault(kind, {})[label] = entry
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", required=True, type=Path)
    parser.add_argument("--head-build", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--island", type=Path, help="Also test the ForestDescent launch tile using this local pak")
    parser.add_argument("--repeat", type=int, default=5)
    args = parser.parse_args()
    if args.repeat < 5:
        parser.error("at least five paired runs are needed for 1,000 batches")
    exe = args.exe.resolve()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    # A failed retry must never look successful because of an earlier result.
    if any(out.iterdir()):
        parser.error("use an empty output directory for each benchmark series")
    name = "content/shaders/placement_hf_tile.cs.hlsl.spv"
    head = (args.head_build / name).resolve()
    default = exe.parent / name
    fields = default.with_name("placement_hf_fields.cs.hlsl.spv")
    report = {"sha256": {str(p): hashlib.sha256(p.read_bytes()).hexdigest()
                         for p in (exe, head, default, fields)}, "checks": []}
    env = {k: v for k, v in os.environ.items()
           if not k.startswith("TOURMALINE_") or k == "TOURMALINE_PIPELINE_CACHE_DIR"}
    report["cache"] = env.get("TOURMALINE_PIPELINE_CACHE_DIR", "default")

    def check_clean():
        check = sample_environment()
        report["checks"].append(check)
        if check["status"] != "clean":
            raise RuntimeError(check["reasons"])

    groups = {"sparse": [], "dense": [], "small": []}
    if args.island:
        groups["island"] = []
        with args.island.open("rb") as stream:
            report["sha256"][str(args.island.resolve())] = hashlib.file_digest(stream, "sha256").hexdigest()
    check_clean()
    for i in range(args.repeat):
        for case in (groups if i % 2 == 0 else reversed(groups)):
            log = out / f"{case}-{i+1:02}.log"
            # Keep diagnostics separate. Buffered stdout and the driver's
            # stderr can otherwise interleave halfway through a sample.
            with log.open("wb") as stream, log.with_suffix(".stderr").open("wb") as diagnostics:
                command = [exe, "--bench-fields", head, case]
                if case == "island":
                    command.append(args.island.resolve())
                subprocess.run(command, cwd=exe.parent,
                               stdout=stream, stderr=diagnostics, env=env,
                               check=True, timeout=120)
            groups[case].append(parse_samples(log.read_text(encoding="utf-8", errors="replace")))
            check_clean()
            print(log.name, "verified", flush=True)
    report["workloads"] = {name: summarize(group) for name, group in groups.items()}
    for name, result in report["workloads"].items():
        print(name, "scatter median microseconds per tile",
              {k: round(v["median_ms"] * 1000, 3) for k, v in result["scatter"].items()})
    (out / "result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
