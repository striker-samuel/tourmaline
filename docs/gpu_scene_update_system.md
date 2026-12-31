# GPU Scene Update System — Implementation & Operations

This is the consolidated reference for Tourmaline's **GPU-driven scene update
pipeline** — the fused multi-view visibility cutover and the memory-bounded
world-partition streaming that feeds it. It documents what is *implemented and
GPU-validated*, not the design goals (see `gpuir_and_gpu_scene.md` and
`gpu_scene_update_design_distillation.md` for the north-star design, and
`gpu_scene_visibility_hierarchy_proposal.md` for the RFC #372 rationale).

---

## 1. Overview

The system has three layers:

1. **Flat leaf visibility** — the CPU publishes a *dense* leaf view of the
   scene database; the GPU classifies every leaf against a set of view
   frustums and emits a fused per-instance verdict stream.
2. **Fused work expansion** — the fused verdict stream drives the existing
   compact → work-select → work-scan → raster chain, replacing the per-view
   CPU coarse selector and cull.
3. **World streaming** — a camera-driven page streamer keeps a
   *memory-bounded* resident set of tiles; geometry residency is gated on the
   static vertex arena, not just a mesh count.

Set `TOURMALINE_GPU_SCENE_VISIBILITY=1` to run the classifier alongside
ordinary culling. `TOURMALINE_GPU_SCENE_VISIBILITY_PROD=1` enables the
classifier automatically and requests fused Main and directional cascades.
The renderer keeps ordinary culling available if preparation fails.
[Hierarchical instances](gpu_scene_scene_prototype.md) use their own
expansion and per-view culling path.

---

## 2. Fused multi-view visibility

### Pipeline stages (dispatch order)

| Stage | Shader | Input | Output |
|---|---|---|---|
| classify | `gpu_scene_leaf_classify.cs.hlsl` | dense leaves + packed views | per-leaf view mask |
| compact | `gpu_scene_leaf_compact.cs.hlsl` | leaf masks + counters | active-leaf work queue |
| fused cull | `gpu_scene_fused_cull.cs.hlsl` | work queue + leaf members + instances | fused verdicts |
| expand | `gpu_scene_fused_expand.cs.hlsl` | fused verdicts (view bit + shadow filter) | dense instance-cull verdicts |
| compact | `gpu_scene_compact_{count,prefix,scatter}` | dense verdicts | compacted visible set |
| work select | `gpu_scene_work_select.cs.hlsl` | compacted set + meshes/lods/submeshes | work choices + counts |
| work scan | `gpu_scene_work_prefix_{block,groups,add}` | work counts | parallel prefix (offsets) |
| work scatter | `gpu_scene_work_scatter.cs.hlsl` | choices + offsets | packed `SceneSubmeshWork` |
| raster | `gpu_scene_raster_work_drawbuild.cs.hlsl` | work + indexed geometry | indexed indirect draws |

### Fused verdict stream

One `GpuFusedVerdict` per visible instance: `x = slot, y = generation,
z = per-view mask (bit v = visible in view v), w = flags (bit 0 = CastShadow)`.
This replaces the five independent per-cascade cull passes that read each
instance five times (the "5x verdict-write amplification" the RFC calls out).

### Correctness contracts

- **Fail-open on incomplete bounds**: an instance/mesh with unknown or
  non-finite bounds is treated as visible, never culled (`gpu_scene_fused_cull`
  and the CPU `ReferenceInstanceVisible` mirror each other).
- **Ownership**: only an exact generation match (owner mask + instance
  generation) may emit work — a recycled or legacy-owned slot emits nothing.
- **Fused cull reads each leaf's instances once** and validates generation +
  ownership + CastShadow once, folding per-view visibility into the verdict.

---

## 3. Production cutover

### Main draw

The fused verdict stream drives expand → compact → work → scan → raster, and
the resulting indirect commands become the Main draw source
(`GpuSceneVisibilityProd` pass). The CPU raster path is skipped when the fused
path owns it. The flip is guarded by:

- `PrepareFusedVerdicts` **fails closed** when `instanceCount > 1,048,576`
  (`MaxPassedInstanceCandidates`), so an oversubscribed scene falls back to
  the CPU path instead of overflowing the fused buffers.
- The canonical owner mask (`CanonicalRasterOwnership::BuildGenerationMask`)
  admits only static-opaque-compatible sources; legacy (skinned/layered/
  masked/transparent) sources stay on the legacy path.

### Shadow cascades

Each cascade's expand reads the *same* fused verdicts with its own view bit and
a `CastShadow` filter, then runs its own expand → compact → work → scan →
raster chain (`WorldRendererGpuSceneCascades.inl`). The **three-stage parallel
scan** (`PrepareParallelWorkPrefix`) is required — the single work-prefix pass
caused a `VK_ERROR_DEVICE_LOST` under shadow cascades.

### Owner mask

`docs/gpu_scene_canonical_ownership.md` describes the per-source ownership
table. The fused path uploads the same per-slot generation mask the CPU path
uses; a recycled or legacy-owned slot emits no GPU work.

---

## 4. World streaming (partition → GPU scene)

`ScenePageStreamer` manages districts in a partitioned world. The entry
scene stays pinned. A district enters when its bounding box touches the
camera radius, with a bias against loading behind the viewer. It leaves
the scene beyond 1.25 times that radius, regardless of view direction.
The render thread removes its nodes and draw records immediately.

### Streaming cooked districts

A district reads its directly referenced mesh primitives and their
cooked LOD siblings from the shared pool. Import-local group numbers can
repeat across sources. The primitive URI identifies a chain. The pinned
entry owns the shared lighting registry. A published entry strips the
terminal content digest when matching its baked lighting prefix.

For a partitioned pak, set a positive `TOURMALINE_MAP_STREAMING_RADIUS`
in metres to override the scene provider's interest radius. Without a
positive override the provider keeps its own radius. Map streaming has
a separate 512 m default. With `TOURMALINE_HITCH_LOG` enabled, look for
`[Districts]` rows with frame, radius, loaded counts and staged bytes.
Replay both directions and check the worst frame as well as p95. A
short burst of page arrivals can be invisible in the percentile.

Static instances within a page can share the same mesh location. Their
transforms, materials and culling decisions remain independent. The
GPU scene leaves one eighth of each populated table as append space
where possible. A new page lifetime cannot alias an earlier occupant's
meshlet ranges. A warm return can use the existing registration. When
a table fills, the renderer registers the active set again and retires
the old allocation through the frame fences.

### Returning to a district

The streamer keeps up to eight inactive pages in order of retirement.
`SetStandbyLimit(0)` disables retention. The limit also bounds the
number of extra CPU page objects. Each includes about 6.8 MiB of inline
storage in x64 Release, plus its variable tables. Inactive pages still
occupy their original vertex and index ranges, image slots and streamed
texture working set. Pages owning even one image outside that accounting
skip standby. They include pages with full unstreamed uploads and
cross-package images loaded outside the streamer. Inactive pages hold
no active scene slot. A return reuses
the page before trimming the oldest entries, so a one-page cache handles
a trip from A to B and back. A hit still pays for merging nodes and
rebuilding the derived caches once per changed batch.

The streamer reports `SceneStandby`, `StandbyCount`, `StandbyHits` and
`StandbyEvictions`. Only a fully activated district can enter standby.
A camera turn cancels unfinished work outside the current interest.
`RequestReset()` also clears standby and cancels outstanding requests.
Each request owns a slot until the worker acknowledges cancellation and
any submitted prefix retires. A new request for the same scene has a
separate slot, so an old completion cannot release its reservation.
Pages pinned by a separate asset owner follow `World::ReleasePage`.
This policy applies only to immutable districts. Direct Map instances
use the [separate tile and fence protocol](map_streaming_integrator.md).

### Admission and pressure

- Mesh and hierarchy slots must fit even on a hit. Streamed rows can
  reuse vacated locations without moving the survivors. Each registration
  receives a fresh GPU scene identity.
- Cold loads use dedicated CPU decoders. They need no GPU pool shards.
  The render thread tracks pending vertex counts and index bytes directly
  from the manifest. Each gate combines arena usage with the matching
  pending total. Geometry defaults to 85% of each arena. The host can
  supply a vertex limit.
- A cold request that needs the space takes priority over standby.
  Pressure releases one oldest page per tick. Ordinary capacity trims
  and an explicit reset can release several. Release still follows
  GPU timeline retirement. The next admission uses actual arena usage.
- The texture streamer counts resident mip bytes, reserves space for
  demanded upgrades and reports physical allocation failures. A page
  keeps its registrations in standby. Actual destruction unregisters
  images and waits for decodes borrowing their source bytes before
  dropping those bytes or image holders.

`RetirementFuzzTests --bench-pages` adds an optional in-memory Vulkan
benchmark. It alternates two 48,000-vertex districts with zero and one
standby page, measuring request through upload completion. It reports
the first request separately, including the enqueue tick, peak pending
tick, publication and final upload drain. It checks the hit count. These are service
latencies, independent of the renderer's frame time.

### District uploads and frame submission

The December 2026 overlap reproducer demonstrated that an all-producer
flush could drain a district worker's unpublished copy. The district
path now has one GPU owner. The synchronous entry loader remains separate.

1. `DistrictIndex` builds an immutable XZ grid of 128 m cells over the
   world manifest. Multiple cells can refer to one district. Queries
   deduplicate candidates before testing the exact 3D bounds and view
   direction. A district spanning over 256 cells goes in a separate list.
   Very wide queries scan the rows directly. Eviction walks active pages.
2. The render thread ranks by facing, closest AABB distance and scene ID.
   A 2 by 2 cell region has a preferred decoder. A less busy worker takes
   the request when that decoder is occupied. Each of four bins has three
   bounded, single-producer/single-consumer slots, one in each direction
   per outstanding request. Workers choose priority locally and sleep on
   an atomic notification between requests.
3. CPU workers parse scenes and materials, pack proxies, fetch dependency
   bytes and decode KTX, including BC7 transcode. Geometry borrows spans
   from the pinned package. A decoder yields after finishing the image
   crossing 8 MiB of decoded data. Only the CPU image batch goes back to
   the worker for another group. GPU handles remain with the owner.
4. `Tick` reranks decoded work using current interest. The owner carves
   heaps, records explicit ranges, creates images, resolves material slots
   and publishes the district after its last submission. One 8 MiB allowance
   covers all districts per tick. Geometry may split inside a row. A texture
   that exceeds the budget runs alone on a fresh tick. Texture debits are
   conservative before residency fitting. `LastUploadBytes()` reports the
   budget consumed, capped at `SetUploadBudgetBytes()`, not physical bytes
   on the bus. The allowance does not include subsequent mip upgrades.
5. On cancellation the owner drops unsubmitted work and retains the private
   page through both transfer and graphics acquire completion. Polling the
   two timeline values does not stall the camera. Shutdown drains unfinished
   transfers before releasing the pages.

Run `RetirementFuzzTests --probe-page-overlap` for the worker pause, flush,
reset, priority, compressed image continuation and GPU readback checks.
`--bench-district-ranges` records 272 MiB as 34 separate 8 MiB slices
and verifies every byte. These measure recording calls and flushes,
independent of frame pacing.

A single-scene package has no deferred districts. Terrain height pages,
world masks, procedural coverage and texture mip streaming use separate
paths. For example, `tools/island_population.py` emits the island as a
single `-resident` reference. This keeps the exterior visible beyond the
camera's district radius. The importer splits a source above 4,096 mesh
definitions and groups all instances of each mesh together. An island
with 200,000 placements can therefore still fit in one scene. Removing
`-resident` from that source would move the entire island into one
district. Local streaming would require grouping placements by world
position while keeping shared prototypes and distant coverage available.

### Bulk uploads

Each producer has two independent, lazily allocated staging rings for
device-local buffer tables. The compact ring takes a whole table up to
and including 16 MiB. Align the start of each destination run to 16 bytes
when sizing the table. The other ring has a 512 MiB default **limit**.
By default its backing grows to fit in powers of two, clamped to the
configured limit. A table four bytes over the boundary starts at 32 MiB.
A second overlapping batch can double the backing if both allocations
fit within the limit. This keeps the CPU copying while the GPU reads
the earlier batch. Subsequent tables reuse that high-water allocation.
Empty tables allocate nothing. Host-mappable targets use direct writes.

If a compact table would wrap while the GPU is still reading the ring,
the producer can put that whole table into unused space at the end of
its existing large ring. The space must fit every aligned copy and have
no outstanding reads or open batch. This never allocates or grows a
large ring for a small request. When neither ring has space, normal
range synchronization protects the compact bytes.

The uploader reserves a contiguous range once per chunk. It gathers
scattered source bytes directly into staging in table order. Adjacent
destinations share a copy region, even for rows shorter than 16 bytes.
A gap or a change of destination order starts a new region. Empty rows
are skipped. Up to 64 regions fit in a command, with the same barrier
and submit per chunk. Wrapping starts another chunk. A table using more
than half the ring targets 64 MiB per submission to let the GPU release
the prefix before the next wrap. A single row always stays intact. The
producer never fills gaps between destinations or reads across source rows.

Both allocations are staging memory. They are separate from the resident
geometry and texture pools and from the 32 MiB frame and upload-ticket
ring. The 16 and 512 MiB limits are per producer, so a busy producer can
hold up to 528 MiB of bulk rings. Set `TOURMALINE_MEM_BULK_RING_MB` to
change the large limit. A limit at or below 16 MiB uses just one ring of
that size. Set `TOURMALINE_MEM_BULK_INITIAL_MB` to choose a minimum
backing for the first large request. Matching it to the large limit
selects a fixed large ring, still allocated lazily. Values above the
large limit clamp to that limit. The compact tier remains independent.
An individual copy larger than the limit can still require
a temporary allocation outside the rings. Tables with many entries split
at chunk boundaries.

When growing, the producer tracks the last transfer reading each old
backing. The next large request or explicit upload drain reclaims
finished backings. Until then they count against the large limit. If the replacement would exceed
that limit the producer waits for the oldest necessary read. A wrap
only checks in-flight ranges from its own ring. The transfer timeline
and graphics dependencies remain shared. Independent allocation does
not imply independent execution on the GPU. Large texture replacements
can borrow existing large staging space without forcing growth.

`RetirementFuzzTests --bench-rings` measures CPU recording and total
time through an explicit upload drain. Readback and byte comparison are
outside both timers. It exercises split tables and single copies on each
side of the boundary, then repeats 1, 64, 8 and 32 MiB copies ten times.
Report first use and growth separately from warmed copies. The default
test holds a transfer on a timeline semaphore on dedicated transfer
queues with sufficient headroom. It verifies that the CPU can record
both tiers and grow the large backing before releasing the semaphore.

`RetirementFuzzTests --bench-tables` submits two 5,730-entry tables
per iteration. It times recording and completion separately, then
compares all returned bytes, including sentinel values in the gaps.
The sources arrive in reverse order. The default test also exercises
interleaved contiguous pairs and gaps across command boundaries.

`RetirementFuzzTests --bench-bursts` measures back-to-back tables with
one drain per burst. Compare the default with
`TOURMALINE_MEM_BULK_INITIAL_MB=512` on the same build. The sequence
alternates 32 and 1 MiB eight times, sends eight 64 MiB tables, then
a single eight-entry 512 MiB table. It reports the active backing,
time to record and time through completion. Each burst is read back
in full outside the measurement. Set `TOURMALINE_TEXSTREAM_TRACE=1`
in a separate diagnostic run to see per-producer ring allocations.

#### Transfer measurements, 29 December 2026

Ninja Release, RTX 5070 Ti, shared pipeline cache. Five launches of
each policy alternated in the same executable. Each row gives the
median time in ms from recording through the drain. Repeats use the
median of the per-launch medians. These bursts run in order, so only
the first row starts with both bulk rings empty.

| Burst | Growing first / repeat | Fixed first / repeat | Growing large backing |
| --- | ---: | ---: | ---: |
| 8 × (32 + 1 MiB) | 22.20 / 11.00 | 52.35 / 11.02 | 64 MiB |
| 8 × 64 MiB | 32.11 / 21.91 | 21.67 / 22.02 | 128 MiB |
| 1 × 512 MiB | 60.64 / 22.10 | 21.89 / 22.03 | 512 MiB |

Growth saves memory on smaller requests and shifts some initial cost
to the first wider burst. A producer that immediately needs the whole
ring may prefer a fixed backing. Compare on representative workloads
before changing the default. These timings include a blocking wait
for measurement and do not predict frame time.

In a separate five-launch comparison of two 5,730-row tables, grouping
packed positions reduced median CPU recording from 5.72 to 0.79 ms and
time through completion from 9.96 to 0.99 ms. With gaps between the same
positions, recording fell from 5.59 to 1.02 ms but completion still took
9.02 ms, down from 9.81 ms. Each launch measured ten repeats after the
first iteration. Keeping destination ranges contiguous matters even after
the CPU work is batched.

---

## 5. Degenerate mesh tolerance

The importer can remove every face of a primitive, leaving a zero-vertex
geometry blob (e.g. `map_docks_part0.geometry#mesh.0/prim.0`). Previously this
failed the whole cluster load. Now:

- The deserializer passes a zero-vertex mesh through (only *insane* extents
  stay fatal).
- `UploadStaticGeometry` emits a **valid empty mesh** (no carved ranges, no
  surface) for a zero-vertex source instead of rolling the batch back.

A degenerate primitive therefore produces an empty handle that draws nothing,
rather than failing the load.

---

## 6. Configurable memory limits

App, Benchmark and games using the shared pak host accept startup flags in
MiB. Both `--flag N` and `--flag=N` work. Set these before creating any
renderer. For example, a larger GPU can use the following settings.

```text
App --pak world.pak --geometry-budget-mb 3072 --texture-budget-mb 2048
```

| Startup flag | Default MiB | Allocation |
|---|---:|---|
| `--geometry-budget-mb` | 1536 | Three static mesh buffers, 512 MiB each by default. Accepts 3–6144 MiB. |
| `--texture-budget-mb` | 1024 | Fixed Vulkan pool for streamed images, allocated on first use. Accepts 1–65536 MiB within hardware capacity. |

The 8 GiB VRAM target leaves 4 GiB for render targets, GPU scene data,
non-streamed images, terrain, other renderer allocations and driver overhead.
The remaining 1.5 GiB is planned headroom for the desktop and other applications.
This is a sizing target. High resolutions, many views or optional features
can exceed it. The system RAM target is independently 8 GiB. Virtual CPU
arena reservations commit on demand. Pak images, streaming staging buffers
and game data also use host memory.

Static geometry uses equal-sized position and shading buffers and assigns
the remaining third, including the alignment remainder, to indices. A
scene's pinned meshes must fit each buffer. The legacy 6 GiB preset is
`--geometry-budget-mb 6144`. Demand-loaded LOD promotions have a separate
ceiling of one third of the aggregate budget. The page streamer leaves
15% free by default for in-flight carves.

The texture streamer targets 7/8 of its pool for mip data (896 MiB by
default). Replacement images, deferred frees, alignment and fragmentation
share the physical pool. Initial uploads divide available space across
the incoming batch. Normal demand and camera warmup both select a
partial mip upgrade when needed. A pool too small for minimum tails can
cause a texture load failure. The streaming switch set to off bypasses
this budget. A single streamed image must fit a pool block (512 MiB at
the default setting).

An explicit CLI budget wins over the environment. The two legacy
per-buffer overrides take precedence over the aggregate environment
setting. These environment settings also apply to the editor.

| Variable | Unit | Meaning |
|---|---|---|
| `TOURMALINE_MEM_GEOMETRY_MB` | MiB | combined static geometry budget |
| `TOURMALINE_MEM_TEXTURE_MB` | MiB | streamed image pool including pending frees |
| `TOURMALINE_MEM_STATIC_VERTEX_MB` | MiB | static vertex arena allocation (pos + shading streams). Binding constraint: 16 B/vertex (shading). |
| `TOURMALINE_MEM_STATIC_INDEX_MB` | MiB | static index arena allocation (4 B/index). |
| `TOURMALINE_MEM_STATIC_LIGHTMAP_MB` | MiB | optional lightmap stream arena (deprecated; usually 0). |
| `TOURMALINE_GEOMETRY_BUDGET_MB` | MiB | **resident geometry budget** (vertices) for the streamer; `0` = auto (85% of the vertex arena). Converted `MiB × 1024² / 16` → vertices. |
| `TOURMALINE_MAP_STREAMING_RADIUS` | metres | Map interest radius (default 512). Positive values also override the district radius. |
| `TOURMALINE_COARSE_ONLY` | flag | load only the entry scene's coarse LOD; no fine pages stream in. |

The memory arenas are read **at allocation time** from
`tour::config::Runtime()` (`Core/Memory/alloc_config.h`), which the
`TOURMALINE_MEM_*` overrides feed.

---

## 7. Validation

### Parity methodology

`TOURMALINE_GPU_SCENE_VISIBILITY=1` enables the fused pipeline with a CPU
reference oracle (`ReferenceVisibility` in `gpu_visibility_frame_ref.h`). The
runtime readback compares leaf masks and fused verdicts slot-by-slot;
`maskMismatch=0 verdictMismatch=0` means bit-exact parity with the CPU path.

### Gates

- `GpuSceneLeafClassifyTests` — 100 checks pinning the flat classifier's
  no-false-negative contract.
- `WorldSceneInstanceTests` — 65 checks on the direct hierarchy-instantiation
  path.
- `ArchitectureTests` — 12/12 struct-layout ABI checks.
- `test_text_integrity.py` — documentation/comment integrity.

### Results

| Scene | Result |
|---|---|
| `sponza_grid32` | fused path bit-identical (0/2.07M pixels differ) vs CPU; 216 leaves, `maskMismatch=0 verdictMismatch=0`. |
| `docks / ROOT_part0` (121k nodes, 60.5k meshes) | loads after the degenerate-mesh fix; `leaves=101 active=63 maskMismatch=0 verdictMismatch=0`; 669,212 tris drawn (was 32 before the fix). |
| `island_fixed` (197 scenes, 8.7 GB) | streams with heap-capacity admission; gate trips at `used + in-flight ≥ budget` with **0 failed pages** (was a hard `pak load failed … heap cap` abort). |

### Perf (indicative, uncapped `--bench`)

- Docks `ROOT_part0`: fused 29 ms vs non-fused 54 ms (~1.9× faster).
- Island coarse ~7 ms; island streaming ~10 ms.
