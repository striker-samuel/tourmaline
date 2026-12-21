#!/usr/bin/env python3
# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Compile the GPU table starter and verify the HLSL contracts without a GPU."""

import argparse
from pathlib import Path
import re
import subprocess
import tempfile

if __package__:
    from .compare_shader_interfaces import interface
else:
    from compare_shader_interfaces import interface


ROOT = Path(__file__).resolve().parents[1]
STARTER = ROOT / "templates/gpu_table/resolve.cs.hlsl"
FIXTURES = ROOT / "tests/shaders"


def require(condition, message):
    if not condition:
        raise ValueError(message)


def verify(args, temp):
    binary = temp / "table.spv"

    def compile_shader(path, opt="-O3", reject=None, profile="cs_6_7", entry="mainCS"):
        cmd = [args.dxc, "-spirv", "-fspv-target-env=vulkan1.3", "-fvk-use-dx-layout",
               "-HV", "2021", "-T", profile, "-E", entry, opt,
               "-I", str(ROOT / "engine/shaders"), "-Fo", str(binary), str(path)]
        if profile in ("as_6_7", "ms_6_7"):
            cmd.extend(["-fspv-extension=SPV_EXT_mesh_shader",
                        "-fspv-extension=SPV_EXT_descriptor_indexing",
                        "-fspv-extension=SPV_KHR_physical_storage_buffer"])
        if reject:
            result = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                    text=True, errors="replace")
            require(result.returncode != 0 and re.search(reject, result.stdout),
                    f"Expected a type error in {path.name}, got: {result.stdout}")
            return
        subprocess.run(cmd, check=True)
        subprocess.run([args.spirv_val, "--target-env", "vulkan1.3", "--scalar-block-layout",
                        str(binary)], check=True)
        return subprocess.check_output([args.spirv_dis, str(binary)], text=True)

    for opt in ("-Od", "-O3"):
        signatures = []
        for name in ("block", "wave"):
            prefix = compile_shader(ROOT / f"engine/shaders/gpu_scene_work_prefix_{name}.cs.hlsl", opt)
            raw = subprocess.check_output([args.spirv_dis, "--raw-id", str(binary)], text=True)
            signatures.append(interface(raw))
            require(("OpGroupNonUniform" in prefix) == (name == "wave"),
                    f"Unexpected subgroup requirement for {name} work scan")
            if name == "wave":
                groups = set(re.findall(r"OpCapability (GroupNonUniform\w*)", prefix))
                require("GroupNonUniformArithmetic" in groups and "GroupNonUniformBallot" in groups
                        and groups <= {"GroupNonUniform", "GroupNonUniformArithmetic",
                                       "GroupNonUniformBallot"}, f"Unexpected wave capabilities: {groups}")
        require(signatures[0] == signatures[1], "Work scan variants disagree on resource layout")
        algorithms = compile_shader(STARTER.with_name("algorithms.cs.hlsl"), opt)
        require("OpControlBarrier" in algorithms and "OpGroupNonUniform" not in algorithms,
                "Portable algorithms need shared barriers and no subgroup operations")
        asm = compile_shader(STARTER, opt)
        push = re.findall(r'OpName (%\S+) "type\.ConstantBuffer\.Push"', asm)
        require(len(push) == 1, "Missing or ambiguous starter push block")
        offsets = re.findall(rf"OpMemberDecorate {re.escape(push[0])} (\d+) Offset (\d+)", asm)
        require(dict(offsets) == {"0": "0", "1": "8", "2": "16", "3": "24"},
                f"Expected four BDA slots, got {offsets}")
        strides = sorted(int(n) for n in re.findall(r" ArrayStride (\d+)", asm))
        require(strides == [8, 16, 32] and " DescriptorSet " not in asm,
                f"Expected packed requests, packed results and identity rows, got {strides}")

    asm = compile_shader(FIXTURES / "gpu_table_descriptors.cs.hlsl")
    require(asm.count("OpArrayLength") >= 3, "Missing descriptor capacity checks")

    # Nested BDA members differ in which stages actually dereference them.
    compile_shader(ROOT / "engine/shaders/gpu_scene_meshlet.task.hlsl",
                   profile="as_6_7", entry="mainAS")
    for name in ("gpu_scene_meshlet", "gpu_scene_meshlet_motion"):
        compile_shader(ROOT / f"engine/shaders/{name}.mesh.hlsl",
                       profile="ms_6_7", entry="mainMS")

    # Compile real users of both numeric and boolean wave scans. Workgroup
    # size is part of the pass ABI, physical subgroup size is device-selected.
    for name in ("leaf_compact", "task_group_append", "raster_work_drawbuild",
                 "pso_prefix_count", "pso_prefix_scatter", "meshlet_pso_count",
                 "meshlet_pso_scatter", "transparent_compact_scatter", "transparent_scatter"):
        asm = compile_shader(ROOT / f"engine/shaders/gpu_scene_{name}.cs.hlsl")
        require("OpGroupNonUniform" in asm and not re.search(
            r"OpExecutionMode(?:Id)? \S+ SubgroupSize", asm), f"Invalid wave operations in {name}")

    # The fixture has only constant inputs. Fold any local vector temporaries
    # left by DXC, then inspect the value actually stored, independent of IDs.
    compile_shader(FIXTURES / "gpu_table_contract.cs.hlsl")
    folded = temp / "folded.spv"
    subprocess.run([args.spirv_opt, "-O", str(binary), "-o", str(folded)], check=True)
    asm = subprocess.check_output([args.spirv_dis, str(folded)], text=True)
    constants = dict(re.findall(r"(%\S+) = OpConstant %\S+ (\d+)", asm))
    stores = re.findall(r"OpStore %\S+ (%\S+)", asm)
    require(len(stores) == 1 and constants.get(stores[0]) == "65535",
            f"Expected all 16 table checks to fold to true, got {list(map(constants.get, stores))}")
    require("OpLoad" not in asm, "Invalid table access still loads memory")

    # An unrelated payload has exactly the same fields as Item.
    source = STARTER.read_text(encoding="utf-8")
    mismatch = temp / "mismatch.cs.hlsl"
    mismatch.write_text("struct Other { float4 color; };\n" +
                        source.replace("MakeHandle<Item>", "MakeHandle<Other>"), encoding="utf-8")
    compile_shader(mismatch, reject=r"error: .*TryResolve")
    print("Verified group algorithms, table layouts and bounds, handle type rejection and adaptive wave shaders")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for tool in ("dxc", "spirv-dis", "spirv-opt", "spirv-val"):
        parser.add_argument("--" + tool, default=tool)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as temp:
        verify(args, Path(temp))


if __name__ == "__main__":
    main()
