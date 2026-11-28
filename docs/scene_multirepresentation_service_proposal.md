# RFC: Scene multi-representation lifecycle and streaming service

**Status: PROPOSAL + CPU foundation / review and verification required.**
Phase 1 logical keys/work ledger and the bounded multi-reader journal primitive
are implemented as opt-in headers with a registered CPU test. No live renderer
or provider is migrated; no runtime behavior, shader ABI, GPU result, or
performance claim is introduced. Base reviewed: 95a55e72ed15edb510b038cca570ec14ec51f485.
Related: #375 (WorldSerialization), #417 (DDGI baked pages), #418
(experimental shallow HLOD SVOGI), GPUScene visibility and Map streaming
roadmaps. None of those branches is a dependency of this proposal.

## 1. Intent and decision criteria

Tourmaline should have one authoritative World/Scene, with multiple independently
streamed, versioned representations of its content. GPUScene is the efficient
geometry database for raster Main and shadow views, not a universal physical
format for every spatial representation. SDF, RT acceleration, HLOD geometry,
voxel radiance, irradiance probes, terrain, collision and navigation should
consume common identity, lifecycle and demand infrastructure, while owning
their respective native payloads and GPU execution.

An additional representation is a success only if it can be integrated by adding
a provider, a producer/codec if necessary, a demand policy and a specialized
consumer, without creating another scene registry, frame scheduler, asset
identity system or general-purpose render path.

**Core design rule: generic control plane, specialized data plane.**
Do not add a second WorldPartition, a general virtual ray-query service,
a universal voxel/BVH layout, a universal shader-side tagged union, or another
authoritative object graph. No per-object virtual calls in draw/trace hot loops.

### Questions for maintainer review before implementation

- [ ] Is WorldPartition the sole cross-provider admission/dispatch coordinator?
- [ ] Should WorldChannels evolve into representation discovery (recommended),
  or should a thin representation registry extend it without duplicating IDs?
- [ ] Is authoritative source identity the existing world-owned generational
  node/instance identity plus stable cooked content identity, with legacy
  cluster registrations adapted during migration?
- [ ] Is WorldSerialization #375 the durable tile/artifact layer, independent
  of residency and GPU allocation?
- [ ] Can a consumer select independently of Main raster visibility, and can
  the same native payload be shared by multiple consumers when compatible?
- [ ] Do we agree that experimental SVOGI/DDGI bake features are validation
  clients, not the reason to introduce another parallel infrastructure?

## 2. Current source inventory (recheck against integration branch)

| Area | Evidence | What is present / missing |
| --- | --- | --- |
| Persistent geometry | [gpu_scene_world.h](../engine/include/Engine/Renderer/gpu_scene_world.h), [GPUScene database](gpu_scene_database.md), WorldRenderer members | Persistent typed/generational tables, incremental transforms, residency-aware LODs; remaining raster parity and legacy paths |
| Multi-view raster | [cascade submission](../engine/src/Renderer/WorldRendererGpuSceneCascades.inl), RenderView | Independent shadow visibility/work, fused Main+cascade path under gates; do not assume all geometry or views have migrated |
| Spatial lifecycle | [WorldPartition.h](../engine/include/Engine/WorldPartition/WorldPartition.h), [UpdateFrame](../engine/src/WorldPartition/WorldPartition.cpp) | Provider seam, interests, sorted request diagnostics, commit/retire callbacks; actual dispatch still provider-local |
| Tickets and admission | StreamTicketLedger.h, StreamBudgetPool.h in WorldPartition | Ticket cancellation/cooldown and estimated byte reservations; no global dependency-aware arbitration or full physical VRAM ledger |
| Registry | [WorldChannels.h](../engine/include/Engine/WorldPartition/WorldChannels.h) | Per-world logical channel registry with typed lookup; channel attachment/lifetime and request keys still need production integration |
| Sparse field | [WorldFields](../engine/include/Engine/WorldFields), [world partition](world_partition.md) | Native bricks, page tables and coarser fallback; GPU-generated update mode reserved |
| Source ownership | [Map streaming integrator](map_streaming_integrator.md), [epochs](world_tile_streaming_epochs.md) | Direct instance adapter and leases exist; full production resource resolver/async cutover remains open |
| Derived geometry | StaticSdfGpuScene, ray-tracing RHI, [HLOD](gpu_scene_hlod.md) | Existing RT/SDF paths; HLOD reference selector not complete GPU/asset pipeline |
| Persistence | [WorldSerialization contract](gi_assets_tiled_world_contract.md), SMP8 | Indexed per-kind payloads; shared service still a proposal per TODO.md |
| Invalidation | [bake_inputs.h](../engine/include/Engine/GI/bake_inputs.h), GPUScene transform journal | Existing spatial hashes and incremental change tracking; not yet a shared multi-consumer event stream |

A telling example is WorldRenderer's separate SDF scene members for camera
reflections and DDGI coverage. The target is one SDF producer/registry with
multiple demand sources where compatible, not necessarily one shared physical
acceleration structure. Different native layout or working-set requirements
may justify separate physical views with explicit identity.

## 3. Layering and ownership

```text
Authoritative World / Scene / stable asset catalog
                 | source changes (ordered revisions)
                 v
Representation discovery + dependency/invalidation control
                 | typed logical resources, policy interests
                 v
WorldPartition + shared admission/dispatch + ticket lifecycle
                 | work grants / completion / retirement
      +----------+----------+-----------+--------------+
      |          |          |           |              |
   GPUScene     RT         SDF       voxel GI       terrain / GI
   geometry    AS pools   octrees   native bricks   native pages
      |          |          |           |              |
      +----------+----------+-----------+--------------+
                 | specialized GPU bindings, immutable generations
                 v
        RenderGraph / RenderViews / simulation consumers

WorldSerialization <-> SMP8 / loose cache / artifact index
       (independent persistent records; used by provider IO/producers)
```

| Owner | Owns | Explicitly does not own |
| --- | --- | --- |
| World/Scene | Authoritative entities, hierarchy, transforms, authored materials/lights | Per-view visibility, native GPU allocations |
| Representation registry | Descriptors, stable keys, producer identity, dependency edges, publication state | Native payloads, second scheduler |
| WorldPartition | Demand, dedup, admission, scheduling, fairness, lifecycle coordination | Specific trace algorithms or allocator implementations |
| Provider | Decode/build, coverage, native layout, resource leases, dependency declarations, retirement | Independent unbudgeted streaming scheduler |
| GPUScene | Geometry/instance/LOD/material/visibility tables and raster work | All world data, physics, voxel transport |
| WorldSerialization | Persistent manifest, content hashes, indexing and atomic generations | Live camera interests, compute scheduling, GPU fences |
| RHI/RenderGraph | Actual allocation/queue synchronization, execution hazards, fence retirement | Authoring identity and logical demand |

The existing WorldRenderer owner can remain a transitional host; move
representation lifetime to world/session scope incrementally, not by relocating
all renderer state in one change. RenderGraph owns execution ordering;
WorldPartition admits logical work before graph construction, not a second GPU
queue scheduler.

## 4. Illustrative identity and lifecycle contracts (not committed API)

Distinguish durable source/content identity, logical representation identity,
input revision, request ticket and physical generation. They are not
interchangeable. A representation can span multiple source objects or consume
one mesh's shared data across instances. Do not key a world dataset by pak
filename, raw pointers, mutable draw order or GPU buffer address.

```cpp
// Illustrative only; adapt existing WorldId, ChannelId and catalog handles.
struct RepresentationKey {
    WorldId world;
    ChannelId representation; // stable registered dataset/producer identity
    AssetId dataset;          // world/asset-qualified logical payload owner
};
struct ResourceKey {
    RepresentationKey owner;
    Address address;          // typed object/page/2D tile/3D brick/LOD
};
struct WorkToken {
    ResourceKey key;
    uint64_t sourceRevision;  // immutable inputs or dependency fingerprint
    uint64_t ticket;          // unique asynchronous attempt
};
```

Use tagged coordinate schemes, signed floor addressing, independent dimensions,
explicit LOD and provider/schema identity. The same coordinates in distinct
worlds, channels, LODs and domains cannot alias. Native providers may use compact
internal keys; the scheduler must still distinguish them. Asset-shared resources
(e.g. mesh BLAS) require a stable content-keyed cache and explicit world leases,
not duplicate physical allocations for every world placement.

Lifecycle has separate **demand**, **work**, **published availability**, and
**retirement** state. Dirty and ready are not mutually exclusive: a complete
old generation may still serve preview while a replacement builds.

```text
Demand -> queued -> admitted -> IO/decode/generate -> ready-to-publish
       -> published/active -> superseded/retiring -> freed
                    | failed/canceled/stale -> discard candidate, retain old
```

A stale completion cannot resurrect a removed world, reuse a slot, replace a
newer revision or release another request's reservation. Validate ticket,
world/session epoch, input revision and dependency generations at publication.
Different native stages can fail independently; no consumer sees half a page.
A clean generation is distinct from a stale preview generation; final cook
must reject stale/incomplete dependencies.

## 5. Demand and independent policies

Keep a shared immutable per-frame interest list, with typed consumer/channel
selection and conservative domain-specific extent. Existing radius/layer
interests remain a compatibility adapter; do not encode arbitrary new
representations as more bits of a fixed StreamLayer enum. Policies choose
quality, reach, hysteresis, prefetch and allowed staleness independently.

| Representation | Interest | Quality / priority | Fallback |
| --- | --- | --- | --- |
| Main raster | camera RenderViews | projected geometric error, visible demand, velocity lookahead | covering resident LOD |
| Shadow geometry | light views + receiver/caster reach | shadow texel error, conservative off-camera coverage | valid caster proxy/legacy |
| RT | near GI/reflection ray reach | conservative 3D coverage + build cost | alternate backend or explicit invalid |
| SDF | SSR and DDGI trace volumes | coverage, voxel error, trace cost | coarser certified field / SSR or other mode |
| HLOD voxel GI | world-stable clipmap regions | voxel-scale proxy error, radiance refresh age | coarser voxel page, optional baked, sky |
| Baked probes | authored volumes/world pages | region/LOD, dirty age, quality | previous compatible preview / coarser / sky |
| Terrain | view and gameplay domains | height/material error, seams | parent tile |
| Collision / nav | players / AI | correctness and gameplay deadline | explicit unavailable / safe gameplay policy |

Multiple consumers merge demand for the *same compatible resource key*; they
do not each allocate it. Policies may choose different resource keys for
different native LODs. Main visibility is never a prerequisite for shadow or
GI residency. Views may change work selection every frame without changing
authoritative transforms or persistent GI HLOD topology. Avoid camera motion
triggering unnecessary rebuilds of immutable geometry.

## 6. Global scheduling and budget contract

Evolve the existing UpdateFrame seam. Do not add a second frame tick.

1. Drain ordered scene changes and completed tickets; coalesce edits safely.
2. Snapshot interests; providers emit requests and explicit dependencies,
   conservative costs, priority/deadline and work class without dispatching.
3. Resolve by full logical key + requested revision; merge compatible demand.
   Detect missing dependencies and cycles. Dependencies inherit urgency.
4. Grant work globally under IO request/byte, CPU decode, GPU upload,
   generation dispatch/time and physical residency budgets. Priority plus age
   and quotas prevents GI refinement starving essential geometry (or vice versa).
5. Providers perform only admitted work in bounded batches; enqueue CPU/IO
   work or record specialized GPU passes with explicit dependencies.
6. Publish complete candidates at the safe boundary; create per-flight
   specialized binding snapshots and retire superseded storage after fences.

Separate **hard** capacities (allocations, bytes, queue counts) from
**estimated** cost (GPU milliseconds). A time estimate is not a guaranteed
GPU time ceiling. Timestamp completed batches and adapt later grants; never
stall for per-frame readback. Count staging, scratch, old and new generations,
shared physical allocations and deferred retirement. Do not credit GPU bytes
on cancellation until actual ownership is released. Reject unknown cost for
hard finite budgets or reserve a conservative upper bound. Support explicit
emergency fallback and record overflow rather than silently dropping work.

Phase-in: existing providers use legacy admission until migrated; route each
through exactly one path and expose unaccounted legacy bytes. Extend
StreamBudgetPool and StreamTicketLedger, do not replace working mechanisms
without a measured reason. Global scheduler overhead should scale with active
demand and changed resources, not the full world or every scene object.

## 7. Shared change journal and derived dependency graph

Use a bounded multi-consumer journal of ordered change batches:
create/remove, transform (old/new bounds), mesh/topology, material,
light/environment, authored representation definition, asset generation,
world activation. Include stable source identity and revision. Reuse GPUScene
transform-dirty publication and BakeCellGrid hashing; avoid destructive reads
that let one subscriber steal another's changes. Every subscriber has a
cursor; on overrun force an explicit resnapshot/reconciliation, not silent
lost edits. CPU world transforms remain authoritative.

Providers map source changes to dirty logical units; the control layer owns
revision/dependency bookkeeping, not a generic spatial algorithm. Examples:

- Moving a rigid mesh updates raster instance transforms and RT instance
  acceleration data, not immutable mesh BLAS or SDF payloads.
- Voxel occupancy invalidates old/new bounds plus border/mip dependencies;
  sun shadows and transport may extend far beyond the geometry's AABB.
- Sun/sky edits relight voxel radiance and probes without revoxelization.
- Material edit changes only representation inputs that depend on that
  material's changed properties.
- HLOD proxy reimport invalidates its actual derived dependents.
- Unload removes demand/leases; it does not necessarily invalidate the durable
  artifact or evict shared content used elsewhere.

Coalesce per-frame dirty keys, retain dependency-specific hashes, and define
conservative bounded influence or broad invalidation when reach is unknown.
Do not promise exact local-only indirect-light invalidation.

## 8. GPU data and publication

Keep native typed arrays, BDA slabs, bindless tables, atlas page tables and
acceleration structures. A small control-plane publication record may expose
representation kind, schema/version, logical generation, coverage summary and
provider-owned typed binding; it is not a new per-primitive shader lookup.
Consumers resolve their binding once per view/pass/dispatch. Preserve GPUScene
dirty-range publication and existing specialized shader layouts. Any new ABI
gets mirrored C++/HLSL sizes/offsets and versioned consumers.

No descriptor/table references a resource that is not yet complete and
synchronized. Publish on an acquired flight; use existing RenderGraph
hazards and ResourceManager retirement. GPU-produced outputs used in the
same graph require explicit producer/consumer ordering; cross-frame use
requires fence-safe generation lifetime. Avoid globally idling the device.
A coarse fallback must be known to cover the requested domain; missing or
incomplete data cannot masquerade as an empty world.

## 9. Persistence and editor

Implement #375's WorldSerialization contract rather than a GI-specific
pak format. Key persistent records by representation-qualified address,
source/dependency hash, producer algorithm/config version and payload schema.
Provider codecs own native payloads. Save immutable candidate blobs first,
then publish a validated index transaction; retain unchanged payloads.
An editor preview may consume old complete pages while progressive work runs.
Cook/export only accepts current complete hashes, not an arbitrary screenshot
of in-flight state. No synchronous readback per frame.

Editor diagnostics should show representation/channel, active interest
volume, requested vs resident vs dirty vs in-flight units, generation/age,
coverage, actual/estimated bytes, per-stage timings, blocked dependency,
fallback reason and last failure. Controls: independent distance/quality,
budget/priority, pause/resume, invalidate region/all, and explicit cache save.
They operate on the shared service, not separate bespoke subsystem UIs.

## 10. Implementation sequence (separate reviewable PRs)

| Phase | Scope | Exit gate |
| --- | --- | --- |
| 0 | Inventory actual runtime paths, IDs, lifetime, current traces; pin baselines | Owner verifies source inventory; record legacy exceptions |
| 1 | Representation-qualified request keys, channel descriptors, lifecycle/token invariants | Pure CPU tests, no runtime behavior change |
| 2 | Shared non-destructive change journal + dependency tracking | Two independent subscribers; move/remove/reload/overrun tests |
| 3 | Global admission for two existing providers (Scene and Env or WorldFields) | Deterministic cross-provider arbitration, no double dispatch, measured bounded overhead |
| 4 | Immutable publication/retirement and real allocation accounting | Vulkan multi-flight eviction/reload/cancel verification |
| 5 | SDF as concrete derived representation with separate SSR/GI demand | Shared compatible asset leases; coverage and no duplicate build where equivalent |
| 6 | WorldSerialization adapters for two different native formats | Sparse index/loose/pak parity, transaction and invalidation gates |
| 7 | Experimental progressive DDGI bake and HLOD SVOGI providers | Opt-in only; no separate scheduler, no-RT capability and quality/perf tests |
| 8 | Finish legacy migration and remove duplicate paths | Full content parity, stable IDs, no regression, explicit integrator sign-off |

Do not wait for all phases to land before testing a vertical slice. In
particular, do not require production HLOD for the generic service: existing
SDF and field/scene providers prove the contract first. Keep fallback routes
until the relevant production gates pass.

## 11. Acceptance checklist / reviewer verification

### Correctness and architecture

- [ ] One source of scene truth; no provider-private copy treated as authority.
- [ ] Two different representations can independently request the same region
  at different LODs and resolutions; identical compatible requests deduplicate.
- [ ] Off-camera shadow casters and distant GI coverage survive Main culling.
- [ ] Negative coordinates, different worlds, address domains and LODs never alias.
- [ ] Stable source IDs survive unrelated eviction; stale tickets cannot resurrect.
- [ ] Dirty propagation includes old/new bounds, dependency changes, and global
  lighting updates; unaffected pages are not rebuilt unnecessarily.
- [ ] Dependency cycle, missing source, invalid cost, overflow, failed decode,
  cancel, teleport, world switch and shutdown have explicit outcomes.
- [ ] Complete old generation is retained only under documented staleness policy;
  no partially published GPU pages or use-after-free with multiple flights.
- [ ] Adding a third provider requires no shader ABI change to unrelated
  representations and no new global scheduler.
- [ ] A no-RT device never creates ray-query modules solely for voxel/baked mode.
- [ ] Cook rejects stale/incomplete dependencies; cache reuses unchanged content.

### Performance criteria (proposed engineering targets, not results)

Record baselines on the same scene, hardware, build/configuration, camera,
AA/exposure and budgets. Compare median, p95/p99 and worst frames; do not
hide streaming hitches behind average FPS. Suggested initial acceptance
thresholds for maintainer calibration:

| Metric | Proposed gate |
| --- | --- |
| Scheduler CPU overhead | p95 <= 0.25 ms on target desktop workload; no per-instance full-world walk on unchanged frames |
| Unchanged frame | zero representation rebuilds/uploads caused solely by bookkeeping; demand-driven work may continue |
| Local edit | dirty work proportional to changed dependencies, not world population; document unavoidable global cases |
| GPU residency | no unexplained bytes above hard pool budgets; old/new generations and deferred frees included |
| GPU work | no dispatch outside grant caps; report timestamp estimate error and p95/p99 frame tails |
| Duplicate demand | one physical compatible payload/build per content key; distinguish intentional differing layouts |
| Streaming | no blocking IO/readback/device-idle during ordinary movement or editor edits |
| Raster baseline | no material regression on matched Main/shadow workloads; propose <= 5% p95 CPU/GPU regression pending hardware baseline |

Test scenes: small deterministic two-provider fixture, repeated-mesh stress
scene, large streamed outdoor world, off-camera shadow caster, thin-wall
interior, camera teleport, two editor views, rapid transforms, asset reimport,
sun rotation, and no-RT hardware. Run existing world partition, scene tile,
GPUScene, SDF and asset/pak tests plus new contract tests. Follow
[benchmark workflow](perf_harness.md), AGENTS.md and pass_ci_errors.md;
record exact commands, commit, hardware, captures and failures. CPU tests
are not proof of GPU synchronization or production performance.

## 12. Explicit non-goals and merge criteria

No live runtime changes in this initial slice, no forced conversion of all scene data to
GPUScene, no common physical brick size, no generalized per-ray dispatcher,
no replacement of WorldPartition, no simultaneous retirement of Cluster,
no assertion of infinite physical residency and no automatic enablement of
experimental GI. Do not add a framework solely for speculative clients:
require two concrete migrated providers and a third derived representation
to demonstrate generality.

Merge the documentation only after the owner reviews the decisions and
calibrates performance gates. Implementation PRs must independently report
what was built, tested, skipped and GPU-verified. A design approval does
not imply production readiness.

## 13. Initial implementation slice

- `RepresentationWorkLedger.h`: typed representation-qualified object, 2D
  and 3D addresses; compatibility with WorldChannels descriptors; revision,
  ticket and epoch checks using the existing StreamTicketLedger; previous
  publication metadata retained until an accepted replacement.
- `SceneChangeJournal.h`: fixed-capacity ordered multi-reader ring, bounded
  reads, independent cursors, explicit resnapshot status and old/new bounds.
  The owner must treat Append failure as a reconciliation requirement.
- `SceneRepresentationTests`: CTest target covering key separation, stale
  results, cooldown, cancellation, reset, journal wrap and independent readers.

These are metadata primitives, not a new scheduler. WorldPartition will own
the work ledger when a provider migrates; the world/session owner will own the
journal. Provider dependency validation, native payload publication, physical
reservation and retirement remain external. No live scene producer, consumer,
dependency graph or global dispatch is wired in this slice. Build and run:

```sh
cmake --build out/build/tests --target SceneRepresentationTests
ctest --test-dir out/build/tests --output-on-failure -R '^scene_representation_tests$'
```

Full engine/CTest and GPU verification are pending. No tests were executed by
the author in this session.
