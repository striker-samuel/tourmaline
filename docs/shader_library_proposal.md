# Shader library extensions

## Decision and scope

Deliver four independently reviewable changes on top of the
[GPU table](hlsl_gpu_tables.md) and [adaptive SIMD](adaptive_simd.md) libraries.
Keep the engine's HLSL 2021 toolchain, Vulkan binding numbers, draw IDs,
record formats and render-graph ownership. The library must work with existing
passes. Adding a helper must never add a device requirement to an unrelated pass.

[DevSH's overview of Nabla](https://www.devsh.eu/nabla) and its
[public project description](https://github.com/Devsh-Graphics-Programming/Nabla)
identify useful goals for shared host/device tests, reflection and generic
algorithms. This is an independent Tourmaline design. It uses no Nabla
source, dependency or compatibility layer.

## 1. Share scalar decisions across host and device

Count and scatter must accept exactly the same draws. Drift produces
unwritten indirect commands or lost geometry. Put the pure integer rules
in [gpu_rules.hlsli](../engine/shaders/gpu_rules.hlsli). C++ tests compile
the same definitions and compare them with independent serial expectations.
Keep pointers, barriers and I/O in their native language. Move table identity,
span validation, indexed and meshlet classification, and overflow-safe
command addressing first. Preserve the existing invalid index and overflow
diagnostics. Reject stale generations and any address outside the allocation.

**Acceptance** — Exhaust classification combinations, generation and
unsigned boundary cases. Compile both shader consumers of each rule.
Require the same binary interface as the parent.

## 2. Make reflection a binding check

The shader catalog already extracts metadata. Turn that information into
a check against the actual engine layout. Reject unsupported sets, missing
bindings, incompatible descriptor classes, shapes, counts, access and stage
visibility, and invalid push ranges. Cover runtime arrays and the optional
ray-query binding. Provide a separate comparison for nested physical
buffer interfaces. Descriptor reflection cannot prove BDA allocation sizes,
resource lifetime or render-graph hazards. Those remain pass contracts.

**Acceptance** — Validate compiled engine modules, then inject deliberate
mismatches and check targeted diagnostics. Compare offsets, strides, array
lengths and scalar types independently of compiler-assigned IDs and names.

### Binding implementation and checks

[EngineBindingSlots](../engine/include/Engine/RHI/shader_bindings.h) is
the common source for Vulkan layout creation and module admission.
[ReflectShaderInterface](../engine/src/Renderer/spirv_reflection.cpp)
checks instruction framing and builds a temporary declaration view for
SPIRV-Reflect. The pinned usage walker fails on nested physical pointer
access chains in several lit variants. The view retains globals, types,
decorations, entries and function signatures, omitting executable bodies.
Only original bytes go to Vulkan. Semantic validation still uses
`spirv-val` on the original shader. Reflection cannot verify runtime
descriptor contents, allocation sizes or synchronization.

The module loader checks all declarations once, including aliased samplers,
storage-image array views and read-only buffers. A module uses one entry
point. Pipeline creation checks the requested entry, stage and availability
of the optional ray-query slot. CTest runs `shader_binding_policy` with
invalid fixtures and `engine_shader_bindings` with the declared engine list.
Compare two compiled files or two shader directories with

```powershell
python tools/compare_shader_interfaces.py before after --pattern "gpu_scene*.spv"
```

The comparison uses `spirv-dis` and ignores debug names and raw result IDs.
It follows push and descriptor type graphs, including BDA pointees,
array sizes, strides, scalar types, member offsets and matrix layout.
Exit codes are 0 for equal, 2 for different and 1 for failed inspection.

## 3. Add reusable parallel primitives

Support a bounded workgroup sort with stable payloads, reduction, inclusive
and exclusive scans, and lower and upper bounds over sorted input. Operators
and comparison policies should specialize at compile time. Keep scratch
explicit and bounded. Preserve the multi-dispatch orchestration of large
arrays. Use the existing GPU Scene production prefix path as a consumer.

**Acceptance** — Exercise duplicates, absent keys, empty and partial inputs,
non-power-of-two logical lengths and payload order. Compile real consumers
and a reusable example. Check the optimized SPIR-V and compare with CPU
oracles. No claim of device parity follows from compilation alone.

### Algorithms and contracts

[The shared header](../engine/shaders/gpu_algorithms.hlsli) uses a caller-owned
scratch policy with `Load(i)` and `Store(i, value)`. Give each group one
array of at least `width` elements. The C++ test policy adds `Sync()` with
a C++20 barrier. In HLSL all lanes call the same operation with the same
positive physical width and logical count, including lanes past the valid
input. Use initialized dummy values for those lanes. The last barrier in
each operation permits immediate reuse of scratch.

| Function | Contract | Work per group |
| --- | --- | --- |
| `GroupScan` | Ordered, associative combine and two-sided identity. Returns inclusive, exclusive and total. | O(width log width) |
| `GroupReduce` | Same operator, any physical width. All lanes receive the total. | O(width) combines |
| `GroupStableSort` | Power-of-two physical width, strict weak ordering. Key, payload and original slot travel together. Only the first count outputs are valid. | O(width log² width) |
| `LowerBound`, `UpperBound` | Sorted source with `Load(i)`. May return count. | O(log count) per query |

Logical count is in [0, width] for group operations. Floating-point addition
can round differently under reassociation. Define an ordering for NaNs
before using floating-point keys. These functions do not synchronize
different workgroups.

[The example](../templates/gpu_table/algorithms.cs.hlsl) sorts independent
runs of up to 64 rows, finds equal ranges and computes payload totals.
Production uses the scan for work prefixes, the reduction for visible
instance counts, and upper bound for both task and meshlet expansion.
The latter excludes the terminal prefix after checking the total.
Sort remains available to callers with bounded, independent runs.

Run `python tools/check_hlsl_gpu_tables.py` for DXC and SPIR-V checks.
The [native tests](../tests/simd/test_algorithms.cpp) run the same templates
with one thread per lane and compare them against standard searches, stable
sort and serial composition of affine transforms.

## 4. Select implementations from capabilities

Expose device capabilities through RHI data types and keep algorithm policy
on the engine side. Base eligibility on queried operations, stages and
limits. Use a portable implementation where possible, reject unsupported
workloads explicitly and report the decision. Retain the CPU width dispatch
and independent hardware checks for each target.

**Acceptance** — Model missing features, partial waves, low limits and
normal devices without a GPU. Compile the backend query and shader variants.
Exercise the production selection path and verify that the fallback shader
does not require the missing feature.

### Production policy

Vulkan copies compute limits, subgroup operations, stage support and the
default and supported range of widths from the selected physical device.
The [RHI snapshot](../engine/include/Engine/RHI/compute_capabilities.h)
is reset at device teardown. The engine's
[work scan policy](../engine/include/Engine/Renderer/algorithm_profile.h)
selects the first stage of GPU Scene's three-dispatch work prefix. The
group and add stages stay identical. All three renderer loading sites use
the same selection. The first request logs the choice and its reason.

| Condition in priority order | Outcome |
| --- | --- |
| Fewer than 256 invocations, X limit below 256 or less than 1024 shared bytes | Leave the parallel chain unavailable. Existing readiness checks handle the missing programs. |
| Missing compute subgroup support, basic, ballot or arithmetic operations | Shared scan |
| Fewer than 1032 shared bytes or default width outside 32, 64 and 128 | Shared scan |
| Remaining devices | Wave scan. If loading that module fails, try the shared scan. |

The width cutoff is an initial heuristic to keep full waves per group at
eight or fewer. No pipeline requests a fixed subgroup size. The model
applies specifically to this work prefix. Other passes retain their own
requirements. CPU SIMD dispatch continues to select among available CPU
instruction sets independently.

The [wave implementation](../engine/shaders/gpu_wave_prefix.hlsli)
reserves one contiguous input interval per active wave using a shared
counter. A lane reads and writes by its assigned index. Wave arrival order
therefore changes which physical thread handles each element and leaves
the logical order intact. Each wave stores its total at its first logical
slot and zeroes the rest. The minimum power-of-two divisor of all active
populations divides every starting slot. Adding preceding totals at that
stride covers every earlier wave, including for a partial or mixed group.
The stride can fall to one. The final logical lane publishes the block
sum. Inactive rows contribute zero. Scratch costs 256 words plus two
control words. The shared implementation uses only the 256 words.

### Reproduce the headless checks

From the repository root with C++20, DXC and SPIRV-Tools available, run

```powershell
cmake -S tests/simd -B out/simd -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build out/simd --parallel 1
ctest --test-dir out/simd --output-on-failure
python tools/check_hlsl_gpu_tables.py
python -m unittest discover -s tools/tests -p "test_shader_interfaces.py" -v
```

With a full engine build, build `ShaderBindingTests` and run the
`shader_binding_policy` and `engine_shader_bindings` CTest cases.
The HLSL check compares both scan interfaces, rejects any subgroup
dependency in the shared scan and checks required wave capabilities.
The [device model tests](../tests/simd/test_algorithm_profile.cpp)
cover limited devices, missing operations, full and irregular waves,
shuffled arrival order, empty tails and unsigned wraparound. Hardware
execution and performance measurements are separate rollout gates.

## Rollout and measurement

Each change has its own commit. Revert in reverse order when dependencies
overlap. The original GPU-table checkout remains the control for the already
scheduled experiment. Measure this branch separately after the GPU pause.
Use identical cooked assets, camera paths, frame counts and shared pipeline
cache settings for each build. Compare Bistro and the confirmed Island scene.
Record the device, selected path and extents. Check output and indirect
counts before comparing CPU time, resident memory, upload bytes and frame
time. Report first-use and repeated timings separately.
