# HLSL GPU tables

Copy [resolve.cs.hlsl](../templates/gpu_table/resolve.cs.hlsl) to start a
compute pass. Include [gpu_table.hlsli](../engine/shaders/gpu_table.hlsli)
for a reusable HLSL 2021 interface to the
[host tables](gpu_data_tables.md). The library declares no resources,
bindings, entry points or push constants.

The starter gathers colors from a table of items. A request contains a slot
and its expected generation. A stale reference produces transparent black.
Padding lanes and out-of-range destinations leave memory untouched.

## Bind the starter

Pass four 64-bit buffer device addresses (BDAs) in a 32-byte push block.
Allocate the following buffers and declare each access on the render graph.

| Byte offset | Buffer | Layout | Access |
| --- | --- | --- | --- |
| 0 | `params` | Four uints in order, `itemSlots`, `requestCount`, `resultSlots`, zero | Read |
| 8 | `items` | Up to 65,536 rows of `float4 color` and `uint4 identity`, 32 bytes per row | Read |
| 16 | `requests` | Up to 4,096 pairs of uints, 8 bytes per request | Read |
| 24 | `results` | Up to 4,096 colors, 16 bytes per result | Write |

Dispatch `ceil(requestCount / 64)` groups along X. Supply a result slot per
request for a complete gather. Always supply the parameter address. A zero
count allows an absent table BDA. A nonzero count requires a valid address
covering the declared extent. The shader cannot discover the allocation
size behind a BDA. Use the same acquired flight for all four addresses.

For example, set slot 3 to red with identity `uint4(7, 1, 0, 0)` and set the
three counts to 4, 2 and 2. Requests `(3, 7)` and `(3, 6)` produce red and
transparent black respectively. Supply the published slot count including
tombstones, even when only one item is alive.

## Define the record once per language

| C++ storage in `smvk::table` | HLSL entry type | What the shader can validate |
| --- | --- | --- |
| `Layout::WithIdentity` | `gpu::Row<T>` | Bounds, liveness and generation |
| `Layout::Packed` | `T` | Bounds. The host owns the generation map. |
| `Layout::Indexed` | `T` | Bounds. The producer owns the indices. |

For a BDA use `typedef gpu::Table<Entry, MaxSlots> Buffer;` and bind
`GPU_PTR_READ(Buffer)` or `GPU_PTR_WRITE(Buffer)`. The template argument
is a compile-time ceiling in **records**. The C++ table's numeric template
argument counts **flights**. Never copy a table by value. For descriptors
bind `StructuredBuffer<Entry>` or `RWStructuredBuffer<Entry>` directly.
Descriptor operations also check the range returned by `GetDimensions`.
Supply valid descriptors as required by the pipeline.

For identity rows the host payload must be aligned to 16 bytes and sized
in multiples of 16 bytes. Mirror every field, including padding. Add an
[ABI probe](gpu_struct_layout_tests.md) when adding an engine record.
The [GPU Scene declarations](../engine/shaders/gpu_scene.hlsli) show
all eight payloads with their row aliases and BDA tables.

## Choose an operation

All `Try` functions return a boolean. Failed reads, indices and slices
produce zeroed outputs. Failed stores leave the destination untouched.

| Operation | Use |
| --- | --- |
| `gpu::TryLoad(src, slots, slot, entry)` | Read a packed entry or an entire row including identity. |
| `gpu::TryStore(dst, slots, slot, entry)` | Write a complete entry to a writable table. |
| `gpu::MakeHandle<T>(uint2(slot, generation))` | Decode an external reference at the boundary. Keep the handle typed until use. |
| `gpu::TryResolve(src, slots, handle, value)` | Read a live payload whose generation still matches. |
| `gpu::TryLoadLive(src, slots, slot, value)` | Read a live member of an owned range without an external generation. |
| `gpu::IsLive(row)` and `gpu::Matches(row, generation)` | Validate a row already in registers. A live row has `identity.y == 1` and nonzero generation. |
| `gpu::MakeRow(value, generation)` | Build a synthetic row with cleared reserved words. Generation zero produces a zero tombstone. |
| `gpu::ContainsRange(size, first, count)` | Validate a contiguous span without overflowing an end index. Empty spans may start at the end. |
| `gpu::TryFrameSlice(size, flight, stride, count, slice)` | Select the active prefix of a complete flight in a ring. All dimensions count records. |
| `gpu::TryIndex(size, slice, local, slot)` | Check the entire slice and translate a local index to an absolute slot. |

A ring BDA that already points at the acquired flight uses local indices
directly. If the address points at the start of the entire ring, use the
following pattern inside the shader.

```hlsl
gpu::Slice slice;
uint slot;
if (!gpu::TryFrameSlice(totalSlots, flight, slotsPerFlight, activeCount, slice))
    return;
if (!gpu::TryIndex(totalSlots, slice, tid.x, slot))
    return;
gpu::TryStore(pc.results, totalSlots, slot, color);
```

The publisher owns slot reuse, generation changes and fencing. Avoid
overwriting a published CPU snapshot. Each store needs a unique writer
or separate synchronization. The BDA read/write macros document intent.
Use explicit render-graph dependencies for transitive accesses and separate
barriers for subsequent readers.

## GPU Scene integration

See [adaptive SIMD](adaptive_simd.md) for workgroup selection, stable bin
ranks and temporal mask handling across physical wave widths.

Opaque and transparent work selection resolve instance and mesh handles.
Culling, raster and mesh stages reuse the shared identity checks. Packed
work, geometry and command tables retain their original per-pass capacities.
Direct row reads remain in loops that validate a range once. Some older
push blocks only carry a shader ceiling for certain resources, so their
producers must still validate indices against the actual allocation.

DXC in Vulkan SDK 1.4.357 needs explicit template instantiation for three
types reached only through the nested BDA parameter block shared by the task
and mesh stages.
See [gpu_scene_task_mesh.hlsli](../engine/shaders/gpu_scene_task_mesh.hlsli).
The regression test compiles all three entry points.

## Verify without a GPU

Run from the repository root with a SPIR-V capable DXC and SPIRV-Tools
on PATH. In a Visual Studio developer shell point `--dxc` at the Vulkan SDK
compiler if the Windows Kits compiler comes first.

```powershell
python tools/check_hlsl_gpu_tables.py
python tools/check_gpu_struct_layout.py --cxx cl --dxc dxc --spirv-dis spirv-dis
```

The first command validates the starter at `-Od` and `-O3`, checks the
four offsets and array strides, compiles descriptor, task and mesh shaders,
checks 16 predicates by constant folding and requires a mismatched handle
to fail compilation. The second compares reflected fields and strides
with C++ offsets and sizes. CTest registers `hlsl_gpu_table_tests` and
`gpu_struct_layout_tests` when the corresponding tools are available.
Rendering and performance require separate runs on a GPU.
