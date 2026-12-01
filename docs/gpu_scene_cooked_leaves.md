# Cooked spatial leaves and conservative leaf visibility (first cut)

## Motivation
Runtime LeafRegistry builds fixed 64 m XZ cells and publishes generation-bearing
members. The cooker already computes static LOD-family-union world bounds.
Use that existing pass to bake adaptive, deterministic groups and an optional
visibility relation. Keep WorldPartition's 256/64 m streaming addresses intact.

## Implemented
- Count-bounded XZ median splits (128 static nodes per leaf), deterministic
  dense node ordinals and full 3D aggregate bounds. No mesh/LOD geometry duplication.
- Separate scene-owned GLF1 Plan payload, keyed by scene TOC path; explicit
  little-endian sizes, bounded parser, exact static-BVH hash and node count.
  Old/invalid/missing payloads continue to use existing runtime topology.
- Sparse, sorted PVS exclusion pairs; absent means visible. Reference proof
  accepts only explicitly certified two-sided permanent opaque rectangles.
  Both endpoints must lie strictly on opposite sides, and the wall must
  contain the full lateral projection of both boxes with numeric slack.
  This proves all segments hit; ray sampling alone never proves invisibility.
- Camera outside all source boxes, unknown identity, overlaps with a
  potentially-visible source, and budget exhaustion fail open. No shadow or
  reflection rejection. PVS budget: 1024 leaves and 64 certified walls.
- Header-only reference tests and PAK writer/reader wiring. WorldPage retains
  the decoded immutable artifact for a subsequent adoption cut.

## Deliberate limitations / integration sequence
This PR does not change rendering ownership, and normal PAK cooking emits an
all-visible relation: there is no certified occluder extraction from scene
geometry yet. The rectangle proof is implemented and unit-testable, not an
assertion that arbitrary mesh AABBs are solid. No speedup is claimed.
The static BVH hash validates node/transform/base AABB identity but does NOT
validate material, triangle, LOD, displacement or occluder residency identity.
Before hard rejection, extend the fingerprint to include all of those and
prove the opaque wall remains covered at every eligible LOD. Reject alpha,
deformation, material overrides and destructible/streamed-out walls.
For a first production integration, adopt baked memberships by mapping dense
node ordinals through the scene instance mapping into live generational IDs.
Keep dynamic/unknown rows in the existing registry overlay. Scene reparent,
transform, material/geometry changes, page unload/reload and generation reuse
must invalidate the relevant bake; no stale slot may inherit exclusions.
Use per-flight dense leaf mapping and Main-only PVS mask before the existing
classify/compact/fused chain and transparent bin. Never apply camera PVS to
shadow cascades. Use an opt-in switch and retain the runtime fallback.
Camera-region coverage beyond member bounds, spatial quality/SAH tuning,
occluder certificate extraction, world/scene-instance remapping and production
GPU mask wiring are follow-up integration work, not implemented in this PR.
No default switch is changed.

## Integrator validation gates
1. Build Pak, Benchmark and GpuSceneLeafBakeTests; run ctest -R
   'gpu_scene_leaf_bake_tests|gpu_scene_leaf_tests|gpu_scene_leaf_classify_tests'
   plus asset serialization and text-integrity tests. All must pass.
2. Cook identical inputs twice; GLF1 payload bytes match. Inspect SMP8 using
   pak_browser.py --cli-dump and --cli-validate. Confirm one payload per
   valid cooked scene, separate from #meshplan. Old paks load unchanged.
   Exercise multi-scene, empty, missing, corrupted and truncated payloads.
   Verify every eligible static dense node occurs exactly once and every
   member's complete LOD bounds lie within its leaf.
3. Proof tests: opaque wall, partial wall/opening, edge touching, unknown
   source, nonfinite bounds, large/negative coordinates, overlap, no walls,
   over-budget, changed geometry and missing residency. No false negatives.
4. Production cutover (not satisfied by this PR): explicit activation log,
   cooked leaf count, membership adoption count, PVS eligible/rejected counts,
   fallback reason and bytes. Assert exact generation-safe ownership under
   streaming, teleport, dynamic relocation, and stale/corrupt bake.
5. Replay bistro-grid32, sponza_grid32, outdoor island and interior/doorway
   camera tapes using the repository snapshot/perf harness. Compare same
   build, pak, camera, shaders, device, resolution, warmup and frame budget.
   No missing draws, shadow casters or visible pixels attributable to PVS;
   opaque/masked parity and transparent order/cull oracle mismatch = 0.
   Force all-visible fallback to establish baseline. Require actual nonzero
   certified PVS rejection on an authored opaque two-room fixture.
6. Measure five repeats: median frame time, leaf classify/cull, transparent
   chain, GPU work counts, CPU synchronization, cook time and payload bytes.
   Suggested gate for enabling by default: >=10% median visibility-stage
   improvement in a representative dense scene, <=2% median frame-time
   regression in open terrain, and explicit review of memory/cook budget.
   Report actual results, not estimates; do not merge an enabled production
   switch until parity and engagement are demonstrated.
