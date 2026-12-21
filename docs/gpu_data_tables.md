# Typed GPU records and tables

**Proposal and implementation status.** Adopt one C++20 record contract and
one table template for CPU-authored storage buffers. The branch implements
the transition for GPU Scene, resolved materials, Forward+ lights and probes,
decals, texture metadata and the experimental descriptor publisher. Their
shader indexing, buffer usages and synchronization remain compatible.

See [HLSL GPU tables](hlsl_gpu_tables.md) for the corresponding shader
templates, handle checks and a complete compute pass.

## Why this change

The former packed table kept an aligned CPU row with a four-word identity,
then allocated and populated a temporary array on every dirty run. The
indexed material table also kept a handle for each world index. Two buffer
publishers calculated page growth and remembered initialization separately.
A shader could still move the identity trailer without the layout test
observing it.

The common unit is the **record stored at a shader index**. A table owns
one contiguous array in that representation. A generational table exposes
typed handles. An externally indexed table takes indices from its owner.
A transient list can use the same checked byte conversion directly. This
keeps frame sorting, bindless remapping, upload tickets and render-graph
hazards with the systems that understand them.

## Choose a representation

| Producer | C++ interface in `smvk::table` | Shader indexing and lifetime |
| --- | --- | --- |
| Mesh, LOD, submesh, instance, hierarchy instance and transform, leaf and leaf member | `Table<T, N, Layout::WithIdentity>` (default) | `Row<T>[]` with generation and alive bits. One contiguous device address per table per flight. |
| CPU handles for light, probe, decal and texture records | `Table<T, N, Layout::Packed>` | `T[]` with CPU-only generation and alive words. Handles identify storage slots. |
| Resolved materials | `Table<MaterialValues, N, Layout::Indexed>` and `FrameSlice` | `mats[worldMaterialId]`. CPU source pools and the fixed material ring retain ownership. |
| Sorted Forward+ light list and probe tail | One `FrameSlice<ForwardPlusLight, FP_MAX_LIGHTS, N>` | Direct lights start at zero. Append probes at the light count after sorting and shadow selection. |
| Frame decals | `FrameSlice<ForwardPlusDecal, FP_MAX_DECALS, N>` | World-order selection and active count delimit the valid prefix. |
| Streamer texture metadata | `GpuData<TextureMeta>` via `TextureMetadata::DataLayout` | An epoch replaces the packed image. Bindless slots determine positions. |
| Experimental storage descriptor | `DescriptorStoragePublisher<T, N, Kind>` | Offers a buffer handle and allocation revision. The caller owns descriptor writes and binding. Defaults to packed. |

`N` counts independently fenced copies, from 1 through 32. In the renderer
it is `smvk::limits::MaxFramesInFlight`. The GPU Scene aliases, `RawTable`
and `IndexedRawTable` now select the same implementation. Existing source
includes and byte writers remain usable. Rebuild C++ consumers together
because the CPU containers changed. No pak recook or shader data conversion
is required for this change.

## Contract for a new record

1. Define the record and its shader counterpart in the owning subsystem.
   Keep the RHI independent of engine types. `GpuRecord` checks standard
   layout, trivial copying and a whole number of four-byte words. It rejects
   top-level pointers, arrays, unions and cv-qualified records. It cannot
   inspect members recursively. Use fixed-width fields, initialize every
   byte used by equality, and keep host pointers and host booleans out.
2. Assert field offsets and array stride. With identity, `T` has 16-byte
   alignment and a size divisible by 16. The GPU entry is the payload
   followed by `uint4(generation, alive, 0, 0)`. Packed and indexed tables
   use `sizeof(T)` directly, including 8-byte texture metadata. Mark
   payloads and declare their row aliases for
   [SPIR-V verification](gpu_struct_layout_tests.md).
3. Pick one identity owner and one publisher per journal. The scene and
   the RHI must agree on which flight is acquired. Declare the backing
   buffer dependencies at the consuming pass, including indirect reads
   through buffer device addresses (BDAs).

`Value` names the logical payload, `Entry` the physical record,
`DataLayout::Stride` its byte width and `Format` the chosen layout.
`Data()` and `Size()` expose a borrowed array. Do not retain it across
mutation or reenter the table from a writer.

### Stable external indices

```cpp
using Rows = smvk::table::Table<tour::MaterialValues, 2, smvk::table::Layout::Indexed>;
using Slice = smvk::table::FrameSlice<Rows::Entry, 4096, Rows::Flights>;

// The caller supplies the rows, an acquired flight and a byte writer.
// In production use renderer::limits::MaxMaterials as the capacity.
template <typename Write>
bool Upload(Rows& rows, uint32_t flight, bool newBuffer, Write&& write) {
    return rows.PublishRows(flight, newBuffer,
        [&](size_t first, const Rows::Entry* data, size_t count) {
            return Slice::Write(flight, first, data, count, write);
        });
}
```

`EnsureSize` grows with default rows. `Set` compares the complete object
representation and touches only a changed slot. `ClearTail` restores
`T{}` in slots beyond the current logical count while retaining storage.
`Sync(pointer, count)` combines those operations for snapshot producers.
`Sync(nullptr, 0)` clears the old tail. `Reset` forgets the entire
table, so the owner must invalidate old snapshots on every flight.

`PublishRows` supplies row units. `Publish` retains the byte interface.
`GpuData<T>::Write` and `FrameSlice::Write` validate a typed pointer,
range and multiplication before passing byte offset, borrowed record
pointer and byte count to the writer. Zero count succeeds without calling
the writer. `FrameSlice::Offset` is for an already acquired flight. Use
`BytesPerFlight` for allocation and the same offset for BDA reads.

### Generations, dirty ranges and buffer lifetime

- `Insert` and `InsertContiguous` return typed generation handles. Validate
  both the slot and generation on lookup. Erasing writes `T{}` and clears
  liveness. A generation at its maximum permanently retires the slot.
  Packed CPU identities stay in a separate array. Packed shader consumers
  must already know which slots are meaningful.
- Each mutation increments the revision and schedules the slot once per
  flight. Sorting `d` dirty indices costs `O(d log d)` and contiguous runs
  borrow directly from canonical storage. There is no per-run packing
  allocation. The persistent vectors can allocate when they grow.
- `TableMirror<Source, Buffer>` owns a move-only buffer per flight. A page
  holds `max(1, floor(65536 / sizeof(Entry)))` rows. Page rounding applies
  to capacity. A one-row edit writes one row. Growth replaces the buffer,
  increments the allocation revision and requests a complete snapshot.
  The existing RHI holder defers retirement of the previous allocation.
- An empty or failed publication exposes no binding for that flight.
  The caller may retry. A rejected run leaves all dirty indices pending.
  The mirror forces a full retry, including when a fresh allocation failed
  to initialize a clean table. Other flights retain their accepted counts.
  The GPU Scene uploader withholds the entire address set after a failure.
- Publish before recording consumers and flush uploads as required by the
  host. Writer success means synchronous acceptance. The ordinary RHI
  upload function returns void and cannot report asynchronous completion.
  Materials retain their ticket polling and full replay on incomplete work.

## Boundaries and rollout

CPU-authored storage tables are the scope of this migration. GPU-written
counters, indirect commands, push constants, image descriptors and streaming
heaps retain their lifetimes and barriers. Using journals for constantly
reordered frame lists would duplicate live data and complicate ordering.
A future structure-of-arrays implementation needs a shader consumer and a
multi-stream commit rule that acknowledges a dirty slot only after every
stream succeeds. This implementation publishes one physical stream per
table. There is no new runtime switch or per-frame type registry.

The change can be reverted as a unit with a C++ rebuild. Compare captures
with the same scene, camera, frame, seed, cache, output and render scale.
Measure unchanged repeats before attributing a small pixel delta to the
migration. No performance gain is assumed from removing the temporary arrays.

## Verification

From an initialized developer shell, configure a Release Ninja build with
`BUILD_TESTING=ON`. The following commands cover the primary gates.

```powershell
cmake --build out/build/x64-Release --target App GpuDataTableTests SmvkRawTableTests SmvkIndexedRawTableTests SmvkDescriptorTableTests SmvkUploadTicketTests GpuSceneDatabaseTests GpuSceneWorldTests ArchitectureTests
ctest --test-dir out/build/x64-Release --output-on-failure -R "^(gpu_data_table|smvk_.*table|smvk_upload_ticket|gpu_scene_(database|world)|gpu_struct_layout|architecture)_tests$"
python -m unittest discover -s tools/tests -p "test_gpu_struct_layout.py" -v
python -m unittest discover -s tests -p "test_text_integrity.py" -v
```

Check that the reflection test was registered. It requires DXC and
`spirv-dis`. The native tests exercise generation reuse, row adjacency,
multiple flights, empty snapshots, range overflow, exact tail offsets,
pointer identity, failed partial writes and replay. See the
[capture manual](agent_cli_tools.md#tourcapture-reproducible-screenshot-regression)
and [GPU Scene validation](gpu_scene_validation.md) for GPU checks.

### Transition results

The Windows Release comparison used commit `4aafe5d5` as the reference,
a GeForce RTX 5070 Ti (617.42), the same shared pipeline cache and the
SponzaV2 package. The compiled engine shader packages had identical SHA-256
digests. The layout check covered all eight scene payloads, all eight
identity-bearing rows and their shared `DoubleFloat3` type.

For pixel comparisons, `tourcapture.py` captured frame 36 of 48 with the
startup camera locked, seed `1832250844613140190`, AA and auto-exposure
off, `--no-dlss` and 2880x1620 rendering scaled bilinearly to 3840x2160.
`pixel_compare.py --stride 1 --threshold 0` checked all 8,294,400 pixels.

| Comparison | Changed pixels | Largest absolute channel change |
| --- | ---: | ---: |
| Reference vs repeat of the same executable | 6,832 | 2/255 |
| Reference vs migrated renderer | 6,638 | 2/255 |
| Reference vs migrated renderer, SSR and SSGI disabled on both | 0 | 0 |

The first two runs show small variation with screen-space effects enabled.
These results cover one scene and viewpoint. They establish no timing gain.

A separate 135-frame run used `TOURMALINE_GPU_SCENE_VALIDATE=1` and
`TOURMALINE_GPU_SCENE_TASK_MESH=0`. Both builds initially reported 22
culling disagreements. Correcting the CPU reference's plane reach and
perspective work selection brought the comparison to zero mismatches on
447 candidates, 68 compacted instances, 68 submesh records and 68 records
consumed by the indirect dispatch. The shaders were unchanged.
