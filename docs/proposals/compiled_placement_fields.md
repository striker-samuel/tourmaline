# Compiling GPU placement rules

## Implementation status and integrator checks

The reference interpreter remains the shipping default. Separate opt-in
modules cover [ordinary heightfields](../placement_field_qualification.md)
and [the eight-species island canopy](../placement_canopy_qualification.md).
Those reports include commands, correctness checks and timings. The later
sections describe proposed rollout gates and experiments for broader coverage.

- [PlacementFieldPlan](../../engine/include/Engine/Placement/placement_field_plan.h)
  validates the current instruction set, walks dependencies from acceptIndex,
  reuses temporary slots and reports input requirements. A budget limits
  eligibility. It cannot change a rule's result.
- [PlacementReplay](../../engine/include/Engine/Placement/placement_replay.h)
  owns a copy of the resolved layer and tile. Supply the actual harvested
  domain, halo and mask. Keep source data stable during Capture. Run the
  original SSA and scheduled CPU evaluators on that same snapshot. They
  share primitive arithmetic. Each run returns sorted instances, full IDs
  and canonical little-endian PLR1 bytes. Only the result is encoded.
  The input snapshot is currently in memory.
- Set `TOURMALINE_PLACEMENT_FIELDS` to `baseline`, `schedule`, `direct` or
  `combined` at launch. An explicit setting overrides the runtime's
  `PlacementWorldRuntime::fieldMode` before creation. Restart between modes.
  Baseline retains the production shader. The optional module uses uniform
  flags to defer unneeded terrain inputs and to sample instruction zero
  directly for a single mask with one prototype. It shares the scatter push
  layout. Spline layers stay on the original shader.
- For the canopy, only `combined` selects the specialized shader. It requires
  a single density plane sampled by one mask instruction, the 192 by 192
  lattice, up to eight species and no spacing constraint. It rejects cells
  before sampling terrain height and normal, preserving native yaw, stand
  selection, root grade, tint and optional crown heights. Check for
  `[PlacementFields] canopy GPU retired=` and a matching dispatch count with
  `fallback=0 flags=0xe0 canopy=1`. A missing module or an ineligible
  graph uses the original shader. The GPU test compares every emitted
  instance byte with HEAD after sorting away atomic append order.
- For an eligible ordinary dispatch, capture with `PlacementReplay::Rotation::FieldShader`
  to select the shared bounded yaw calculation on both CPU evaluators.
  Default capture and `EvaluateTile` keep native trigonometry. Match the CPU
  policy to the module that actually ran. Check `[PlacementFields]` at exit
  for dispatch counts, fallbacks and the union of active flags.

Example for an ordinary resolved CPU binding

```cpp
auto snapshot = tour::PlacementReplay::Capture(layer, tile);
if (!snapshot)
    throw std::runtime_error("invalid placement replay input");
auto expected = snapshot->Run();
auto actual = snapshot->Run(tour::PlacementReplay::Backend::Scheduled);
if (actual.bytes != expected.bytes)
    throw std::runtime_error("scheduled placement changed the tile");
```

Build from a configured tree. The first two test executables do not link the
renderer. For a machine without the project build dependencies, the same CPU
sources can be built directly from a checkout with the GLM submodule present.

```sh
c++ -std=c++20 -Iengine/include tests/test_placement_field_plan.cpp -o plan-test
./plan-test
c++ -std=c++20 -fno-fast-math -ffp-contract=off -Iengine/include -Iexternal/glm \
  tests/test_placement_replay.cpp engine/src/Placement/placement_ids.cpp \
  engine/src/Placement/placement_domain.cpp engine/src/Placement/placement_eval.cpp \
  engine/src/Placement/placement_prototype.cpp engine/src/Placement/placement_tile.cpp \
  -o replay-test
./replay-test
```

Build all heightfield shader variants. Run `PlacementGpuTests --strict-replay` from
the build directory. The four modes of the field module must match one
another and both CPU evaluators byte for byte. Negative controls force an
otherwise ineligible flag on a diagnostic rule and require a predictable
change in the downloaded output. This detects a shader ignoring the flags.
The first differing byte is reported relative to a 20-byte PLR1 header
followed by 64-byte rows (full ID, prototype, candidate, position, quaternion
and scale). Overflow rejects the readback.

Portable snapshot files, cross-architecture arithmetic, PLR1 canopy and
override replay, automatic CPU recovery and production overflow handling
remain open. The canopy check uses GPU readbacks and the gameplay trunk
query independently of PLR1.
The pilot does not generate per-graph HLSL. Expand coverage only after
qualifying the added rules and measuring real activation latency.

## What changes for a player?

A camera crossing a tile boundary can trigger thousands of evaluations of the
same rule. The goal is to shorten the time until those tiles are ready and reduce
long frames during traversal or edits. A stationary camera with resident tiles
may see no gain. If terrain harvest, uploads, spacing or drawing dominate, spend
the next optimization there.

The target is [PlacementProgram](../../engine/include/Engine/Placement/placement_ir.h).
It already represents an expression as static single assignment (SSA), with one
value per instruction and one density output, `acceptIndex`. The separate
[ProceduralProgram](../../engine/include/Engine/Graph/procedural_program.h)
already compiles an effects graph at load and evaluates per emitter. Leave it,
visibility and draw ownership alone. Extend the CPU oracle and cook contract
before enabling compiled execution by default. Grid, mesh, point and spline
retain their existing paths.

## Release contract: full CPU replication

**A CPU-only build must reproduce the complete placement result from the same
content and inputs, without a GPU, driver, shader compiler, capture or readback.**
Every shipped rule, noise generator, domain, prototype selector, constraint and
output port needs a CPU implementation first. The CPU reference defines the
world. A device profile may change schedule, storage and throughput only.
No visual tolerance, rare boundary exception or faster benchmark waives this.

This covers persistent placement through post-constraint instances, including
the transforms and attributes consumed by rendering, physics and gameplay.
It does not require the CPU to rasterize pixels or simulate GPU queue timing.
For a fixed revision and requested tile set, candidate decisions, full IDs,
survivors, canonical order and every serialized output bit must agree on every
supported backend. Internal scratch order can vary. A consumer that observes
ordering must receive canonical order.

### What the current tests leave open

- [GPU tests](../../tests/test_placement_gpu.cpp) compare sorted instances and
  tolerate floating transform differences. The [tile contract](../../engine/include/Engine/Placement/placement_tile.h)
  explicitly allows CPU double versus GPU float cell-boundary disagreement.
  Either can change a later query or spacing winner.
- [The heightfield shader](../../engine/shaders/placement_hf_tile.cs.hlsl)
  uses atomic append. Capacity pressure can select different survivors.
  [RenderInstance](../../engine/include/Engine/Placement/placement_point.h)
  carries only low ID bits. Canopy also repurposes customB for appearance.
  Neither field alone is an authoritative identity.
- [QueryCanopy](../../engine/include/Engine/Placement/placement_canopy.h)
  reconstructs collision cylinders. It cannot certify all emitted render
  attributes. Compare payload, rotation and species as well as trunks.

### Portable input and output contract

1. Cook a versioned, pointer-free replay package containing the original IR,
   numeric semantics version, parameters, graph seed, node and generator IDs,
   candidate counts, tile coordinates, origin and units, domain data, prototype
   order and weights, overrides, mask and terrain samples, spline controls,
   halo and constraint volume. Include immutable dependency digests. Resolve
   them to CPU-readable bytes before evaluation. Pin the snapshot through
   completion. For dynamic edits replay the ordered revision log.
2. Expose a proposed headless C++ entry point taking that snapshot and tile
   key and returning a complete result or a typed error. Start from
   `EvaluateTile(..., &ids)` and the scalar evaluator. Keep an independent
   scalar implementation of the original graph so a faulty optimization cannot
   validate itself. A fast SIMD or threaded CPU path must pass the same suite.
   A GPU-derived input such as a spline raster needs a deterministic CPU
   producer from the same source. Reject missing inputs explicitly.
3. Carry the original candidate index and full StableID in a sidecar or recreate
   them losslessly from the frozen key and index. Retain them across compaction,
   constraints, overrides and sorting. Serialize in tile order, then prototype,
   full StableID and candidate index as tie-breaker. Specify integer widths,
   little-endian field encoding, quaternion convention and canonical zero.
   Include position, rotation, scale, custom attributes, all new result ports
   and counts. Never compare struct padding, pointers or append offsets.
4. Save stage digests for domain samples, live field results, acceptance,
   prototype selection, elected cells and final records in diagnostic builds.
   Verify exact bytes against CPU goldens. On a mismatch report the first
   differing candidate, operation, input bits and output bits. A matching
   count or screenshot is insufficient.

### Deterministic math from sampling to emission

Version the numerical contract before enabling specialization. Start with a
portable strict binary32 reference with explicit rounding after each primitive,
round-to-nearest ties-to-even, no implicit contraction or reassociation, defined
subnormal handling and positive zero normalization. Specify domain errors,
nonfinite intermediates, conversion bounds and overflow as deterministic errors
or explicit per-op results. Use unsigned wrapping integer operations for stable
hashes and RNG. Freeze channel IDs, seed mixing and comparison operators.
Do not rely on compiler flags alone.

- Specify interpolation order, lattice floor for negatives, origin conversion,
  edge clamps and halo ownership. Use explicit sample loads and the same
  arithmetic across CPU and GPU. Avoid device-dependent texture filtering.
- Give division, normalization, sqrt, pow, acos, atan2, sine and cosine a
  specified reproducible implementation wherever they affect output. Use
  shared versioned tables or bounded algorithms with exact coefficients and
  evaluation order. A backend unable to meet the contract must use the CPU.
  Include quaternion generation, canopy tint and spline tangents in the audit.
- Use identical arithmetic for cell assignment and squared-distance comparisons.
  Test adjacent representable values on either side of each boundary. An
  alternative integer coordinate grid needs a versioned range, rounding rule,
  wide accumulator proof and explicit world migration. Never add an epsilon
  to settle ties. Keep the existing 8-bit density floor and strict random
  threshold. Quantization alone cannot fix disagreement before the floor.
- Preserve the original spacing snapshot algorithm. Elect by priority then
  smaller candidate index, compare the elected snapshot across the same
  neighborhood using strict distance and identical outside-volume behavior.
  Freeze tile ownership and halo inputs independently of streaming order.

### Publication, fallback and migration

Reserve capacity for the proven output bound or use count, deterministic prefix
scan and stable scatter. If an append overflows, discard the entire unpublished
generation and retry with sufficient storage or regenerate on CPU. Never publish
the first atomic winners. If neither fits, report failure and retain the prior
complete revision. No partial tile may drive physics or persistence.

For strict content select a certified specialized shader, a certified generic
GPU evaluator, or the CPU reference in that order. Unknown devices default to
CPU until qualified. A valid GPU-ineligible rule with CPU support must still run
headlessly. Invalid content fails validation on all paths. The current interpreter
is a legacy comparison path until independently qualified. Invalidate affected
tiles and caches on semantic version changes. Do not mix revisions within one
published result. On a confirmed mismatch quarantine the affected backend and
rebuild from the frozen CPU inputs before republishing.

Keep existing worlds pinned to their original semantics during development.
Produce per-tile before/after diffs for identities, transforms and overrides.
Require an explicit migration when strict arithmetic changes a world. Legacy
results that depended on an unrecorded GPU race cannot be reconstructed from
the seed alone. Preserve a baked snapshot if those exact historical instances
must survive. A snapshot is not proof of procedural replication. Do not label
legacy content fully replicable until it passes the strict contract.

## Where the work goes

[PlacementEvaluateField](../../engine/shaders/placement_field.hlsli) loops over
up to 64 instructions, loads operands through a dynamically indexed local array
and switches on the opcode. A dispatch shares one program. Lanes generally agree
on the opcode, so do not assume divergent switches. Look for instruction overhead,
dynamic indexing, register pressure and scratch traffic in compiled code. An array
in source alone does not establish a spill.

There is a larger opportunity outside the loop. The [heightfield kernel](../../engine/shaders/placement_hf_tile.cs.hlsl)
requests height and normal before acceptance. [The normal helper](../../engine/shaders/placement_domains.hlsli)
uses four more bilinear height evaluations. A rule can tell us which of these
inputs actually affect the result.

| Existing workload | Rule and scale | Earliest safe evaluation |
| --- | --- | --- |
| [Grass](../../samples/05_grass/05_grass.cpp) | One mask, one prototype, 64 x 64 x 16 = 65,536 candidates per tile at default density | Sample XZ mask, decide, fetch height for survivors. Omit normals. |
| [Bistro](../../app/src/BistroTerrain.h) | 320 candidates per tile, suitability times optional water gate times optional inverse wetland mask | Water gate needs height. Otherwise defer height. One prototype needs no slope selection. Measure spacing separately. |
| [Compound meadow fixture](../../tests/test_placement_gpu.cpp) | Altitude, slope, seeded noise, multiplies and remap | Height and normal feed density. Specialization can still remove interpretation. |

For grass with N candidates and K accepted, the source-level height evaluation
count can drop from 5N to K. At 25% acceptance that is 327,680 versus 16,384
per default tile. This is a work estimate. Caching, compiler motion, divergent
survivor lanes and append contention determine actual cost. Terrain uploads
still happen. Use device counters to verify the mechanism.

## Proposed execution plan

1. **Validate the original program.** Use [ValidateProgramForGpu](../../engine/include/Engine/Placement/placement_gpu.h)
   before pruning anything. Preserve capability checks, the 64 instruction cap,
   operand arity and ordering, finite parameters, mask channels and output bounds.
   An invalid dead node must still fail validation. Separate GPU eligibility
   failures from semantic errors. Route valid unsupported shapes to CPU.
2. **Walk backward from the output.** Follow only used operands. Record live ops
   in original order and a map back to source indices. PosY and AltitudeMask read
   height. NormalY and SlopeMask read the normal. Noise2 reads XZ and seed.
   EcotopeMask reads XZ and mask data. Merge requirements through arithmetic.
   Reject unknown semantics for specialization. Keep the original program intact.
3. **Include consumers after density.** Every survivor needs position. Slope
   selection needs a normal when enabled with multiple prototypes. If only
   selection uses it, compute it after acceptance. A normal may be needed without
   center height. Preserve independent decisions for those two inputs.
4. **Select once per layer revision.** In [placement_pass.h](../../engine/include/Engine/Rendergraph/placement_pass.h),
   build the plan alongside successful program upload at creation and refresh.
   At scatter recording check actual domain, flags and resource availability.
   Select a stable program for `ScatterEvalFrame`. Keep raster dispatch on its
   existing program. No per-candidate lookup or CPU readback.
5. **Share the kernel.** Factor input scheduling and field evaluation behind
   small HLSL helpers. Use the existing push layout, parameter buffer, mask
   addressing, stable ID generation, acceptance, transform and bounded append.
   Keep the baseline kernel independently selectable for comparisons.

### First specialization

Match exactly one validated EcotopeMask instruction with output zero, ordinary
heightfield scatter, one prototype and no canopy or spline flags. Use the existing
instruction buffer for the channel. This keeps edits cheap and avoids a new
descriptor or parameter ABI. Conceptual sequence inside the shared shader

```text
id = existingStableID(seed, node, tile, candidateIndex)
xz = existingHeightfieldPick(id, bounds)
d  = PlacementSampleEcoMask(eco, channelFromInstructionZero, xz.x, xz.y)
q  = PlacementQuantizeDensity(d * densityScale)
if !(q >= 1 || PlacementRandom01(id, PLACEMENT_CH_DENSITY) < q)
    return
y = PlacementHfHeight(params, xz.x, xz.y)
emitUsingExistingTransformAndAppend(id, xz, y)
```

Preserve the exact accept expression even for boundary values. For the generic
scheduling experiment pass defined placeholders for inputs proven unused by
every executed instruction. If dead ops remain interpreted, conservatively
analyze all executed ops or upload a separately validated compact stream.
Never use uninitialized values. Keep resource dependencies for all reads.

### If more shapes earn their cost

At cook time, lower a bounded list of frequent shapes to HLSL locals in SSA
order. Reuse shared numeric helpers. Generate from a closed opcode table, with
source-index comments for debugging. Use the existing shader build and validation
path. No runtime source compiler dependency. For the full Bistro rule the
generated expression should retain this grouping

```hlsl
float suitable = PlacementSampleEcoMask(eco, channelG, x, z);
float dry = PlacementSmoothstepF(low, high, y);
float weighted = suitable * dry;
float wet = PlacementSampleEcoMask(eco, channelB, x, z);
return weighted * (1.0f - wet);
```

Load thresholds and channels from matching parameter slots. Use separate shapes
when an optional factor is absent. Share coordinate calculations across mask
channels only after parity tests. Do not reassociate products, replace guarded
math with intrinsics, approximate slope, or fold floating expressions across
targets without evidence of identical decisions. Preserve the edge clamp,
precise interpolation, zero-width remap, degenerate smoothstep, guarded power
and seeded lattice noise from [the CPU evaluator](../../engine/src/Placement/placement_eval.cpp)
and HLSL. A zero mask is not a general early exit for arbitrary graphs.

| Identity | Include | On change |
| --- | --- | --- |
| Shader shape | Domain, scheduling assumptions, ordered ops and used edges, output, parameter slot mapping, baked values, ABI, helper/compiler versions and target flags | Match a cooked entry by hash and full descriptor or use certified fallback |
| Layer contents | Existing revision inputs plus any new semantic inputs, including dynamic values, seeds, masks and dependency versions | Refresh resources and invalidate affected tiles even if shape matches |
| Device pipeline | Existing renderer and shared Vulkan cache identity | Use normal creation, reload and retirement paths |

Do not key a shader by program ID alone. Two layers can share code while retaining
distinct seeds and buffers. Equal live graphs with different dead slots must use
the right parameter mapping. Start with one additional pipeline, cap the pilot at
eight additional shapes per target, and publish build time, bytes and hit rate
before raising it. Rank by measured total scatter time saved across activations.

### Renderer responsibilities on failure and resource retirement

- A valid program with no specialization, a missing module, incompatible layout,
  failed pipeline or disabled feature uses a certified generic GPU path or CPU.
  Invalid inputs fail. Failed uploads cancel or retry the GPU generation.
  Never dispatch an old plan against new data.
- Publish program, parameter mapping and revision together. Retain buffers,
  modules and program storage until the final consuming flight completes. Keep
  transfer-to-compute barriers, tile generation checks, cancellation, LRU and
  pending-slot publication unchanged. Test reload during an in-flight edit.
- Keep spline raster and multiplication before quantization. Canopy has its own
  acceptance, species, scale and custom payload. Explicitly exclude both from
  the pilot. Preserve constraint priorities, independent RNG channels and
  original candidate indices even if evaluation order changes.
- Add a proposed CPU and interpreter overrides and diagnostics for chosen backend,
  shape, revision, fallback reason and counts. Emit once per change. On a
  parity failure disable the shape, invalidate its affected resident tiles and
  regenerate through the CPU reference. Switching future dispatches alone leaves
  bad resident data visible.

## A scalable contract for ports, bindings and registers

Keep authoring independent of a device. A graph declares typed ports and resource
semantics. A compiler reports demand. A target profile decides how to execute
that same graph. All numbers here are starting budgets to test, not hardware
limits or promises about native registers.

| Proposed profile | Live scalar temporary budget | External field slots | Parameter float4 slots | Result scalars | Inline prototype tier | Threads per group |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Compact | 8 | 2 | 4 | 1 | 1 | 64 |
| General | 16 | 4 | 8 | 4 | 4 | 64 |
| Expanded | 32 | 8 | 16 | 8 | 8 | 64 initially, test 128 |

These are admission ceilings for optional compiled paths. Allocate only what a
shape uses. The first implementation exposes one density result, uses the current
parameter ABI and keeps the existing 64-thread dispatch. Larger profiles require
the corresponding language, storage and reference backend support first.

- **Ports.** Use named, typed inputs for world XZ, height, normal, seed and
  candidate ID. Distinguish uniform layer parameters, per-tile resources and
  per-candidate values. Resolve names to numeric indices at compile time. Give
  nodes fixed signatures such as `Noise2At(float2, seed, frequency) -> float`.
  Preserve the existing implicit XZ form. New optional result ports could drive
  prototype weights, scale, yaw, tint and custom data. Define defaults from the
  existing scatter path. Evaluate only the density slice before acceptance,
  schedule survivor outputs afterward and account for shared live values.
- **Bindings.** One external slot identifies a typed field view with transform,
  extent, channel count, edge policy and resource reference. Multiple channels
  of one mask share the view. Keep the existing 64-byte scatter push layout in
  the pilot. For a future ABI, point to a versioned table from a typed parameter
  record. Use buffer device addresses for buffers and existing bindless indices
  for images. No descriptor per graph edge. Validate type, alignment, ranges,
  residency and required slots before recording. Report transitive reads in the
  usage list. The renderer retains the backing resources through the flight fence.
  Check reflected offsets and strides against C++ on every target.
- **Registers.** Count scalar lanes, so a float3 costs three virtual values.
  Compute last uses, release dead lanes, reuse slots and compare legal schedules
  by peak live lanes. For example, consume two masks into a product before
  starting a noise chain. Preserve arithmetic grouping. Recompute cheap pure
  inputs when that shortens lifetimes. Avoid duplicating mask or noise work
  without profiling. Emit straight-line locals. A dynamically indexed register
  array can recreate the original problem. Report hidden helper costs separately.
- **Hardware.** Native registers include address math, hash state, samples and
  emission. A virtual budget cannot force physical allocation. Inspect final
  device code or profiler statistics for registers, scratch traffic, occupancy
  and time. Choose the fastest verified schedule, even if occupancy is lower.
  If testing 128 threads, change candidate indexing, dispatch rounding and tail
  tests together. Keep the spline raster dispatch independent.

### Prototype capacity is a separate axis

[GPU definitions](../../engine/include/Engine/Placement/placement_gpu.h) allow
1,024 downstream bins. The domain upload currently caps procedural weights at
eight and [the shader](../../engine/shaders/placement_domains.hlsli) reads eight.
Use 1, 4 and 8 as code shapes with exact active count, zeroed unused weights
and the existing sum order, random channel, strict comparison and zero-total
behavior. Select by actual layer size before any packing clamp. Never silently
drop prototypes to meet a profile.

For 9 to 32 prototypes, test a versioned table of cumulative weights
accessed after acceptance. Build it in a specified float order and test boundary
draws against a reference linear scan. Compare linear versus first-prefix-greater
binary search. Do not substitute alias sampling if it remaps stable choices.
Audit CPU selection, serialization, editor limits, upload, shader validation,
prototype residency, cull bins, indirect commands, shadows and physics together.
Test 0, 1, 4, 5, 8, 9, 32 and 33 entries, zero weights and ties. Until a
compatible reference path exists, reject unsupported new assets at cook with
a diagnostic. A larger draw buffer cannot make them work.

### Target selection and reproducibility

Cook a portable reference representation alongside optional variants. Start
unknown devices on the CPU reference. Select by supported shader features,
resource limits and a measured device profile. Record vendor, device, driver,
compiler, shader digest and profile revision with tuning results. Invalidate
tuning on a mismatch. Allow explicit profile selection for reproduction.
Keep tuning offline and use the shared pipeline cache at runtime.

Example compiler report for a hypothetical graph

```text
ops=23 liveOps=18 peakScalarTemps=12 externalViews=2 params4=5
outputs=density prototypes=3 groupSize=64
compact=over-budget general=eligible schedule=height-after-accept
```

Try rescheduling first, then a compatible larger variant or CPU.
Report which node and live range exceeded the budget. A graph that needs a new
opcode must have a matching reference evaluator before admission. Do not lower
octaves, discard outputs, change seeds or reduce prototype counts based on GPU.
Any artist-selected quality mode changing placement needs an explicit content
revision and regenerated tiles. Keep the variant list sparse. Avoid multiplying
all profiles by all features and workgroup sizes.

## Discrete buffers, ranges and deferred amplification

**Proposed DSL extension.** A field answers a question at a coordinate. A
`range<T>` enumerates an exact sequence of records. A point cloud can supply
a position, size and stable key per record, survive filtering as a range, and
feed one or more generators later. No implicit interpolation, wrapping or
resampling occurs. Sampling a terrain field at a point remains explicit.

Today [PlacementPointCloudData](../../engine/include/Engine/Placement/placement_domain.h)
owns positions and optional normals for one tile. The
[point shader](../../engine/shaders/placement_point_tile.cs.hlsl) maps each
source index to one candidate. Keep that behavior for legacy assets. Add the
following collection operations above the scalar field IR. The syntax below is
illustrative and does not change the current parser or GPU ABI.

### A point cloud plus a count

```text
record Point {
    key    : id128
    center : float3
    size   : float
    copies : uint
}

const   maxCopies : uint = 8
const   palette   : buffer<Species> = asset("meadow")
runtime cloud     : buffer<Point>
runtime first     : uint
runtime count     : uint

stage select {
    let source = cloud.range(first, count)
    export seeds = source.filter(p => p.size > 0)
}

stage scatter(seeds : range<Point>) {
    export plants = seeds.amplify(
        count = p => p.copies,
        max_per_parent = maxCopies,
        emit = (p, child) => plant(p.center, p.size, palette, child)
    )
}
```

At the host boundary, a typed span is the equivalent of `Point* + count`.
Here `count` is the number of input records, `p.size` is an attribute such
as radius in metres, and `p.copies` determines output cardinality. For a
fixed multiplier use `seeds.repeat(4)` to enumerate four child ordinals per
seed. A point cloud with 1,000 selected records then produces 4,000 candidates
before acceptance. A separate size buffer can be paired with the same slice
using `zip(points, sizes)`. Require matching lengths and source ordering.
For independently reordered streams join by unique key instead.

### Binding lifetime and mutability

| Qualifier | What is fixed | What an edit does |
| --- | --- | --- |
| `const` | Cooked contents and logical length for an asset version | Replace the asset version and invalidate dependent results. Recompile only if a specialized fact changed. |
| `runtime` | Element schema, access contract and declared bounds | Publish a new immutable view with a new revision. Data, active range and count can change without rebuilding the shader. |

Qualify buffer contents and range parameters independently. A constant cloud
can have a runtime selection window. A runtime cloud can feed a fixed slice.
Both are read-only to a consuming dispatch. A producer writes a separate
version, then publishes buffer, logical length, range and revision together.
Never mutate a view still in use. A constant buffer need not be embedded in
the shader. A runtime count must never become an accidental compile-time
constant. Include baked values in the variant key and revisions in result
cache keys. Updating one record dirties its dependent tiles, including old and
new bounds, halos and downstream children. If dependencies are unknown,
invalidate the entire dependent layer.

- **View contract.** Bind a resource identity, schema version, byte offset,
  stride, byte capacity, logical element length, first element, count and
  revision. Use half-open ranges. Validate `first <= length` and
  `count <= length - first` before address arithmetic. Check alignment,
  stride, element footprint and final byte against the allocation with checked
  arithmetic. An empty view at the end is legal and performs no loads.
  Reject out-of-range reads and invalid subviews. Never clamp or wrap them.
- **Lowering.** A slice changes metadata and can share the backing binding.
  A filter can export a stable index list referencing the frozen source.
  Materialize records only when a consumer requires them. Report reads of
  the backing allocation, index list and count. The host retains the referenced
  revision or a materialized copy for ranges that survive across frames.
- **Budgets.** Charge distinct backing views, count/index buffers, scan scratch,
  maximum output records and bytes separately from scalar registers. Resolve
  logical handles to CPU spans or device addresses at execution. Never save a
  raw pointer in IR, asset data or replay packages.

### Deterministic one-to-many execution

1. Freeze the ordered input view. Assign each parent a persistent source key.
   A subrange preserves the original key. For legacy index identity preserve
   the original absolute index and owner tile. Require explicit stable keys for
   reorderable input. Reject duplicate keys within a source namespace.
2. Evaluate a pure unsigned child count per parent. Zero is valid. Validate
   against the declared per-parent maximum. Use checked multiplication for
   fixed repeat and a checked exclusive prefix sum for variable counts.
   Counts `[2, 0, 3]` give offsets `[0, 2, 2]` and five children.
3. Validate total records, bytes, dispatch dimensions and the product of
   nested expansion bounds before emission. Emit parent-major, then by child
   ordinal. GPU producers can drive an indirect dispatch from the validated
   count. Preserve the same logical order across chunks. Group size, atomic
   arrival and allocator offsets must never select winners.
4. Derive child identity from a versioned generator namespace, full parent ID,
   stable output port and local child ordinal. Exclude revision, slice offset,
   prefix sum and dispatch index. Increasing one parent's count preserves all
   existing sibling IDs and unrelated families. Pass the child ID to random
   channels. Carry lineage through compaction and spacing. The current
   `customB` candidate-index reconstruction alone cannot represent this.
5. On resource pressure split into deterministic chunks or run the same graph
   on CPU. Apply cross-chunk constraints to the complete logical population.
   Reject impossible declared bounds or arithmetic overflow with a typed error.
   Preserve the last complete revision. Never publish a truncated family.

**CPU replay is mandatory.** Record the schema, source namespace, revision,
range, keys and canonical input records, or immutable references resolving to
the same bytes. Capture runtime updates at publication boundaries. A GPU-produced
range needs an equivalent CPU producer from replayable inputs. A readback is
useful for diagnosis and cannot be the only way to regenerate a world.

## Inspecting resource usage without scheduling work

The DSL describes data flow. The compiler exposes read-only resource usage
per step. The host can inspect it before recording work, even in a CPU-only
tool. This metadata query requires no GPU readback, queue submission or wait.
There are no DSL commands for barriers, fences, queues or resource retirement.

Proposed host-side interface with logical IDs local to a compiled program

```cpp
enum class UseKind { Read, Write, ReadWrite, Sample, IndirectArguments };
enum class Consumer { Cpu, Compute, Task, Mesh, Fragment, DrawIndirect };

struct ByteRange {
    uint64_t offset;
    uint64_t size;
};

struct ResourceUse {
    uint32_t stepId;
    uint32_t bindingId;
    Consumer consumer;
    UseKind use;
    std::optional<ByteRange> bytes; // absent means the entire bound view
};

std::span<const ResourceUse> CompiledProgram::Uses(uint32_t stepId) const;
```

The program owns the returned metadata. A separate binding table maps each
binding to the resource, view and revision for one execution. Known byte ranges
are relative to that view. Resolve runtime slices against the frozen binding
snapshot. For GPU-produced counts, report the full possible range and the
count buffer as a separate input. Never stall to discover tighter bounds.
An empty range is distinct from an unknown one.

Example for a filter that exports indices into a point cloud. Here the task
payload carries the source index and the mesh shader fetches the point again.

| Step | Consumer | Binding | Use |
| --- | --- | --- | --- |
| Filter | Compute | Cloud slice | Read |
| Filter | Compute | Selected indices | Write |
| Filter | Compute | Draw arguments | Write |
| Draw grass | DrawIndirect | Draw arguments | IndirectArguments |
| Draw grass | Task | Selected indices | Read |
| Draw grass | Task | Cloud slice | Read |
| Draw grass | Mesh | Cloud slice | Read |

Infer usage from typed operations. For handwritten HLSL, use reflected bindings
where possible and require resource declarations for hidden address-table or
bindless accesses. Include every reachable backing resource. Reject unresolved
bindings and writes through read-only views. A runtime-modifiable buffer can
still be read-only for a particular step.

The renderer adapter resolves aliases and translates these records into
[render graph](../../engine/include/Engine/Rendergraph/rendergraph.h)
`AddBufferHint` and `AddImageHint` calls, following the existing
[scatter pass](../../engine/include/Engine/Rendergraph/placement_pass.h).
Keep physical handles, stage/access masks and resolved `PassUsage` in the
renderer. Let the graph and resource owners handle ordering, barriers and
lifetime. Track the whole allocation when the graph cannot distinguish slices.
Workgroup coordination inside handwritten HLSL remains shader-local.

## Manual task and mesh shader step

Let the author explicitly attach a pair of HLSL entry points to a range.
The DSL connects the inputs. The renderer schedules the draw. The author writes the
payload, culling, amplification, mesh topology and vertex attributes. No
automatic stage selection, code generation or general shader abstraction is
required for this step.

Proposed syntax for drawing up to eight blades per selected point

```text
step draw_grass : task_mesh {
    points      = cloud.range(first, count)
    task        = "grass.task.hlsl" :: mainAS
    mesh        = "grass.mesh.hlsl" :: mainMS
    task_groups = (points.count, 1, 1)
    material    = grass
}
```

Here the author chooses one task group per parent. The engine binds the
declared read-only range and view inputs, checks the dispatch dimensions and
skips an empty draw. The task shader reads the parent at the group index
relative to the bound slice. It decides how many mesh groups to launch.
For example, the following is author-written task shader code assuming a
project header defines the payload, range access and visibility helpers.

```hlsl
groupshared GrassPayload payload;

[numthreads(32, 1, 1)]
void mainAS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    if (lane == 0) {
        Point p = LoadPoint(group.x);
        payload.parent = group.x;
        payload.count = Visible(p) ? p.copies : 0u;
    }
    GroupMemoryBarrierWithGroupSync();
    DispatchMesh(payload.count, 1u, 1u, payload);
}
```

Validate the authored eight-child bound before drawing. The mesh entry
receives the same payload layout, loads the parent and uses its local mesh
group index as the child ordinal. It can emit a blade with four vertices
and two triangles. To pack several blades per mesh group, change the HLSL
and dispatch math directly. The graph connection stays the same.

Follow the existing [task](../../engine/shaders/gpu_scene_meshlet.task.hlsl)
and [mesh](../../engine/shaders/gpu_scene_meshlet.mesh.hlsl) entry conventions
and [geometry path](../gpu_scene_geometry_paths.md) capability checks. Validate
payload compatibility, resource declarations, mesh outputs and material/pass
interfaces at pipeline creation. A required unsupported step reports an error
unless the author supplies an explicit alternative. Never silently substitute
another generator.

**CPU replay boundary.** Persistent children, identities, transforms and
gameplay data must have a CPU implementation. Keep those rules upstream or
supply a matching CPU function and exact comparison fixtures for custom
amplification. Arbitrary HLSL cannot be replayed automatically. View culling
and raster-only triangles may stay in the shaders. When another stage needs
the generated records later, explicitly write a buffer in a separate CPU or
compute step. The task payload is local to the draw.

Test zero, one and eight children, a nonzero slice offset, a rejected
over-limit input, an invisible parent and a mismatched payload. Check that
changing the view never changes persistent child IDs or population counts.

## Candidate features and noise experiments

Keep the existing seeded quintic value noise unchanged. New algorithms get
versioned identities, CPU golden vectors and explicit coordinate inputs.
Start with composable operations before adding dedicated opcodes.

| Candidate | Use | First experiment and risk |
| --- | --- | --- |
| fBm, ridged and billow | Break up uniform meadows and rock bands | Expand 2 or 4 octaves at cook time. Specify frequency, gain, seed per octave and normalization. Check expanded instruction count and aliasing. |
| Gradient noise | Directional variation and smooth transitions | Use a fixed gradient table and integer lattice hash. Compare directional artifacts and cost against value noise at equal coverage. |
| Cellular / Worley F1 and F2 minus F1 | Groves, clearings and boundary strips | Specify jitter, distance units, neighbor search bound and tie order. Validate against a wider CPU search, especially near corners. |
| Domain warp | Bend biome boundaries and river margins | Feed two decorrelated fields into explicit XZ ports. Bound displacement, account for mask halos and benchmark extra samples. |
| Periodic noise and anisotropic coordinates | Seamless motifs and wind-aligned vegetation | Wrap lattice coordinates with defined negative modulo. Test both sides of each period and tile seam. |
| Painted curves, signed distances and curvature | Trail exclusion, shoreline bands and ridgelines | Specify sampling footprint, missing data policy, halo width and cache invalidation for neighboring edits. |
| Shared low-frequency fields | Amortize repeated biome calculations across layers | Compare direct evaluation against tile raster plus reads, including memory and rebuilds. Interpolation changes results unless proven equivalent. Treat approximate sampling as a new authored mode. |
| Multi-output scatter and candidate distributions | Correlated species, size, tint and less regular spacing | Separate attribute RNG streams. A different candidate sequence such as blue noise changes identity mapping and needs its own generator version and migration. |

For every noise family document input units, output range, seed mixing, period,
maximum octaves and behavior at large or negative coordinates. Test origin rebasing,
adjacent tile borders and deterministic regeneration in reversed tile order.
Use finite inputs and bound lattice conversions. Compare histograms, directional
spectra, seam error and accepted density at matched scales. Keep numerical parity
tests separate from visual approval. Do not introduce frame time into persistent
placement. Animate wind or tint downstream.

## Validation plan

**Gate zero runs without Vulkan.** Add a CPU-only replay test target with no
renderer initialization. Generate golden packages from reviewed scalar outputs
and hand-checked primitive vectors. Run on x86-64 and ARM64, Debug and Release,
with different compilers, scalar and SIMD, one and many workers, shuffled tile
orders, eviction, save/load and replay after edits. Require identical canonical
bytes and failure codes. Check single-tile and region queries against the same
full-world slice, including neighboring influences. Make golden updates explicit
and reviewed. Never regenerate expected bytes from the backend under test.

Run the same corpus on each GPU backend and each eligible profile. Require
zero mismatches, including fallback transitions and CPU-generated tiles beside
GPU-generated neighbors. Verify replay from a clean CPU-only process without
any derived GPU caches. No GPU may be needed to create test inputs.

Extend [PlacementTests](../../tests/test_placement.cpp) and
[PlacementGpuTests](../../tests/test_placement_gpu.cpp). Add a test-only buffer
indexed by candidate to capture pre-quantization density, quantized value,
accept bit and identity before atomic append. Disable it for timing.

| Gate | Required evidence |
| --- | --- |
| Resource usage | Inspect usage without a device. Check direct and indirect draws, hidden references, aliasing slices, runtime counts and read-only violations. Compare resolved graph hints with expected consumers. Verify that changing a binding revision leaves compiled usage metadata intact. |
| Discrete inputs | Compare full views with adjacent slices, empty and last-element slices, padded strides, bad alignment, invalid lengths, count overflow and mismatched zip inputs. Vary constant and runtime sources independently of the selection window. Verify an in-flight edit preserves the old snapshot. |
| Amplification | Check fixed repeat, zero counts, [2, 0, 3], maximum and over-limit counts, duplicate keys, reordered parents and split dispatches. Require exact CPU/GPU child IDs and canonical bytes, including after edits and capacity retries. |
| Compiler | Table-driven coverage of all 18 existing ops, dead nodes, shared DAGs, non-final outputs, 1/64/65 instructions, invalid forward references, missing channels and nonfinite parameters. Identical descriptors across repeat cooks. Force hash collisions and check full equality. |
| Differential | Run CPU, interpreter and every eligible variant on identical inputs. Start with 1,000 seeded bounded valid graphs on CPU and a stratified 100 on device, 4,096 candidates each, plus every shipped shape. Log actual specialized dispatch counts. Forced variant tests fail if they silently fall back. |
| Decisions | Require exact live field results, quantized density and accept bits against the scalar CPU on all targets. Sweep both sides of k/255, slope cutoffs, zero denominators, degenerate edges, negative coordinates, edge-clamped masks, very large tiles and density scales above one. Investigate every discrepancy before enabling a shape. |
| Instances | Compare canonical bytes including full IDs, candidate indices, transforms, prototype, custom payload, counts and spacing survivors. Require exact order after canonicalization. NearlyEqualF is diagnostic only. |
| Capacity | Exercise 0 where allowed, 1, 63, 64, 65 and group tails. Force overflow and verify guards, counts and zero partial publication. Require identical final CPU bytes after retry or CPU recovery. Force allocation failure and check the typed error and preserved prior revision. |
| Integration | Edit only thresholds, then topology, masks, prototype count and slope settings. Cross tile boundaries, evict, reload and cancel during multiple frames in flight. Inject missing variants, failed uploads and stale completions. Require no stale draws, validation errors or leaked resources. Verify main, depth, shadow and motion captures. |
| Portability | Run reference and specialized tests on at least two GPU architectures before broad enablement. Keep untested profiles on CPU. Repeat after compiler or driver changes. |

Save the smallest failing graph, parameters, tile, seed, candidate, revision,
device, emitted HLSL and first differing intermediate. Classify pre-existing
CPU/GPU discrepancies separately and block affected specializations. Passing
screenshots cannot waive an identity mismatch.

Example after configuring a Release tree with tests and matching shaders

```sh
cmake --build out/build/x64-Release --target PlacementFieldPlanTests PlacementReplayTests
cmake --build out/build/x64-Release --target PlacementTests PlacementGpuTests Benchmark
ctest --test-dir out/build/x64-Release -C Release -R '^placement_(field_plan_|replay_)?tests$' --output-on-failure
ctest --test-dir out/build/x64-Release -C Release -R '^placement_gpu_tests$' --output-on-failure
```

The device suite needs a real Vulkan context and display. Record skips explicitly.
A headless CPU pass alone cannot qualify a variant.

## Benchmark protocol

Measure CPU-only scalar, optimized single-thread and worker-pool replay alongside
the GPU arms. Report core count, ISA, worker count, tiles/s, p95 tile time,
peak memory, input decoding, sorting and upload time for CPU-generated tiles.
Exercise a forced GPU-to-CPU transition mid-route. Include any sidecar, stable
compaction and publication costs in end-to-end results. Compare speedups only
between runs producing identical canonical bytes. Report a nonconforming legacy
baseline separately. Set CPU throughput and memory budgets for the target
server and client before testing. Missing a budget calls for optimization,
never reduced parity.

### Isolate the source of any gain

Run a two-by-two experiment on the same eligible graphs. Keep seed, terrain,
candidate order, acceptance and output buffers fixed. Verify actual shader code
and selected path. An optimizer may already eliminate some work.

| Arm | Evaluator | Terrain sampling |
| --- | --- | --- |
| A | Existing interpreter | Existing order |
| B | Interpreter | Dependency-aware |
| C | Straight-line shader | Existing order |
| D | Straight-line shader | Dependency-aware |

Compare B/A for scheduling, C/A for code generation and D/B for the incremental
value of compiling after scheduling. Report D/A for the combined result. If B
captures the gain, stop there. Test profile and group size changes in a separate
sweep. Keep baseline A unchanged as a historical control. If it fails strict parity,
repeat A through D with the same certified arithmetic and publication path
before making performance decisions.

### Workloads

1. **Kernel isolation.** Reuse the GPU test fixture with real input buffers,
   reset counts outside timed scatter and use GPU timestamps around batches
   large enough to exceed timer resolution. Vary mask coverage 0/25/50/100%,
   clustered versus random acceptance, 1/4/8 prototypes, and 1/8/32/64 live
   instructions with both chains and wide DAGs. Include the compound meadow,
   mask-only and noise-heavy rules. Count real accepts and avoid overflow.
2. **Activation and traversal.** Replay a fixed sequence of tile interests,
   including initial fill, a steady border crossing, teleport beyond capacity,
   return and a mask edit. Hold slot budget and activation tokens constant.
   Record request-to-ready time, pending queue, canceled work and final tile set.
   Include CPU harvest, upload bytes, scatter, spacing and end-to-end frame time.
   Use the grass sample directly and a verified Bistro terrain workload. A
   generic Bistro camera may never activate this layer.
3. **Resident control.** Hold the camera after settlement. Verify zero new
   activations and measure cull, draw and frame cost. Exclude these frames from
   scatter throughput. Include them in a separately labeled full-route result.
4. **Edit and variant stress.** Alternate values on one shape, then alternate
   shapes beyond the variant budget. Track pipeline creations, cache hits,
   fallback counts, memory high-water mark, cooked bytes and time to first
   correct tile. Value-only changes should create zero new shader shapes.
5. **Discrete amplification.** Hold the child total fixed while varying parent
   count, count skew, slice alignment and chunk size. Compare fixed repeat
   with count/scan/emit and materialized inputs with index views. Measure
   scan time, bytes copied, peak live memory, records/s and edit-to-ready
   latency for a one-record patch versus full replacement. Confirm unchanged
   runtime schemas cause zero new shader variants and compare CPU replay bytes.

The scripted traversal and per-candidate capture above are
proposed additions. The [existing harness](../../benchmarks/README.md) provides
fixed-camera replay. Export a verified placement scenario from App, review its
catalog entry and confirm nonzero activations in the intended window. Build
the dedicated Benchmark host with matching cooked data. Example shell template
after setting SCENARIO to that entry and ARM to the build label

```sh
python tools/perf_harness.py list
python tools/perf_harness.py bench --scenario "$SCENARIO" \
  --exe out/build/x64-Release/Benchmark --repeat 5 \
  --env TOURMALINE_BENCH_OUTPUT=3840x2160 \
  --env TOURMALINE_RENDER_SCALE=0.75 --output "out/perf/$ARM"
```

Use matched build defaults for harness comparisons. Its compare command rejects
different environment pins. If using a backend override, analyze explicitly
paired raw captures with the override as the only intended difference. Verify
2880x1620 internal and 3840x2160 output from the log and record the scaler.
The sample executable and scripted fixture need their own runs.

### Measurement discipline and decision rule

- Keep the shared Vulkan pipeline cache enabled and the directory consistent.
  Separate first real use from saved-cache repeats. No dummy work or per-pass
  preload. Measure pipeline creation on the CPU as well as dispatch on the GPU.
- Pin commits, shader flags, assets, device, driver, clocks/power policy, view,
  seeds, frame budget and background load. Alternate arm order across at least
  five paired runs. Repeat noisy results with more independent runs. Archive
  raw timestamps, manifests and logs. Profile counters separately from clean
  runs. Avoid blocking readbacks and validation layers in performance runs.
- Report median per-run average frame time as the harness does. Derive p95/p99
  from raw frame or activation samples separately. Collect at least 1,000 events
  per arm for p99, show sample counts and worst hitches. Bootstrap paired
  differences by run, never treat neighboring frames as independent trials.
  Include absolute milliseconds and 95% intervals. If inconclusive, collect more.
- Compute scatter ns/candidate as summed scatter GPU ns divided by submitted
  candidates. Also report accepted count, GPU ms per activated tile and total
  route time. Do not sum overlapping queue durations into frame time. Reject
  comparisons with different completed work, fallback contamination or overflow.
- **Proposed pilot gate.** Require all correctness checks, at least 10% median
  scatter improvement over A on the target workload and at least 5% lower p95
  activation latency there. Require intervals excluding zero gain. Block rollout
  for over 2% regression in resident median frame time or traversal p99, or a new
  first-use hitch above the agreed frame budget. Set that budget before running.
  Require D to beat B by another 5% in scatter to fund general code generation.
  Treat uncertain regressions as unresolved. Keep wins scoped to tested devices.

Publish one row per workload, arm and device with run count, active variant,
coverage, candidates, accepted, scatter ns/candidate, activation p95, frame
median/p99, first-use ms, registers, scratch bytes, pipeline count, artifact
size and verdict. Link raw results and parity logs. Include unsuccessful cases.

## Delivery roadmap

| PR | Deliverable | Exit decision |
| --- | --- | --- |
| 0 | CPU-only replay package, numeric specification, complete domain and output coverage, canonical bytes and golden CI | Require exact CPU replication first. Qualify generic GPU paths separately. No feature ships without a CPU implementation. |
| 1 | Baseline counters, reproducible activation fixture, deterministic comparison and override | Demonstrate a measurable scatter bottleneck and reproduce A against itself within noise. Otherwise redirect effort. |
| 2 | Validated dependency analysis and deferred height/normal scheduling behind a switch | Compare A/B and pass parity, edit, overflow and lifetime tests. |
| 3 | One prebuilt mask shader, with independent scheduling toggle | Complete A/B/C/D. Ship only the smallest qualifying change. |
| 4 | Bounded cook-time emitter, shape manifest, target reports and fallback diagnostics | Admit frequent Bistro or meadow shapes only with incremental wins and budget evidence. |
| 5 | Typed field ports and second device profile, then versioned noise and multi-output experiments | Require reference support, stable assets, per-profile evidence and visual review per feature. |
| 6 | Optional wider prototype table and shared fields | Proceed only with a real content case, end-to-end capacity audit and explicit migration tests. |
| 7 | Typed constant and runtime buffers, slices and stable filters | Ship CPU replay and range validation first. Verify revision pinning across delayed consumers. |
| 8 | Fixed repeat, then bounded variable amplification | Qualify count, scan, emit and lineage on CPU and GPU before enabling indirect consumption. |

Before changing defaults, attach the benchmark matrix, device allowlist, rollback
exercise and remaining unsupported cases to the implementation PR. Keep the
reference path available for bug reproduction and future hardware.
