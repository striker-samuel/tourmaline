#!/usr/bin/env python3
# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Compare compiled SPIR-V resource types, including nested BDA records."""

import argparse
import difflib
import json
from pathlib import Path
import re
import subprocess
import sys


def interface(assembly):
    """Use structural IDs assigned in traversal order. Never depend on OpName."""
    types = {k: v.split() for k, v in re.findall(
        r"(%\d+) = (Op(?:Type\w+|Constant\w*|SpecConstant\w*)[^\n]*)", assembly)}
    attributes = {}
    for key, index, value in re.findall(
            r"OpMemberDecorate (%\d+) (\d+) ((?:Offset|MatrixStride|ColMajor|RowMajor|NonWritable|NonReadable).*)",
            assembly):
        attributes.setdefault((key, index), []).append(value)
    decorations = {}
    for key, value in re.findall(
            r"OpDecorate (%\d+) ((?:Binding|DescriptorSet|Block|BufferBlock|ArrayStride|SpecId|NonWritable|NonReadable).*)",
            assembly):
        decorations.setdefault(key, []).append(value)
    roots = []
    for var, ptr, storage in re.findall(
            r"(%\d+) = OpVariable (%\d+) (PushConstant|StorageBuffer|UniformConstant|Uniform)\b",
            assembly):
        # Intern equal structures, regardless of whether the compiler
        # merged identical typedefs. Back edges refer to the nesting depth.
        ids, nodes, stack, structural = {}, [], [], {}

        def visit(key):
            if not key.startswith("%"):
                return key
            if key not in types:
                raise ValueError(f"unresolved interface type or constant {key}")
            if key in ids:
                return ids[key]
            if key in stack:
                return ["ancestor", len(stack) - stack.index(key)]
            stack.append(key)
            op, *args = types[key]
            members = []
            for n, arg in enumerate(args):
                fields = sorted(attributes.get((key, str(n)), ()))
                members.append([fields, visit(arg)])
            stack.pop()
            node = [op, sorted(decorations.get(key, ())), members]
            signature = json.dumps(node)
            if signature not in structural:
                structural[signature] = len(nodes)
                nodes.append(node)
            ids[key] = structural[signature]
            return ids[key]

        visit(ptr)
        roots.append([storage, sorted(decorations.get(var, ())), nodes])
    entries = sorted(re.findall(r'OpEntryPoint (\S+) %\d+ "([^"]+)"', assembly))
    if not entries:
        raise ValueError("no entry point")
    return {"entries": entries, "resources": sorted(roots, key=json.dumps)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--pattern", default="*.spv")
    parser.add_argument("--spirv-dis", default="spirv-dis")
    args = parser.parse_args()

    def files(path):
        if path.is_file():
            return {"module": path}
        result = {f.relative_to(path).as_posix(): f for f in path.glob(args.pattern) if f.is_file()}
        if not result:
            raise ValueError(f"no matching modules in {path}")
        return result

    def inspect(path):
        text = subprocess.check_output([args.spirv_dis, "--raw-id", str(path)], encoding="utf-8")
        return json.dumps(interface(text), indent=2).splitlines()

    try:
        if args.baseline.is_file() != args.candidate.is_file():
            raise ValueError("supply two files or two directories")
        old, new = files(args.baseline), files(args.candidate)
        mismatches = 0
        for key in sorted(old.keys() | new.keys()):
            if key not in old or key not in new:
                print(f"{key} missing from {'candidate' if key in old else 'baseline'}")
                mismatches += 1
                continue
            before, after = inspect(old[key]), inspect(new[key])
            if before != after:
                mismatches += 1
                print("\n".join(difflib.unified_diff(before, after, str(old[key]), str(new[key]), lineterm="")))
        print(f"Compared {len(old.keys() & new.keys())} modules, {mismatches} differences")
        return 2 if mismatches else 0
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(error, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
