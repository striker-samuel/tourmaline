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
2. Cook identical inputs twice; GLF1 payload bytes match. Inspect SMPA using
   pak_browser.py --cli-dump and --cli-validate. Confirm one payload per
   valid cooked scene, separate from #meshplan. SMPA paks without a valid
   GLF1 payload use the runtime-topology fallback; SMP9-or-older paks require
   recooking under the current magic policy.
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


## Authored HLOD substitution (follow-up implementation slice)

Spatial partitioning is not an artistic substitution boundary. The artist
marks a scene DAG root, and the .tour recipe owns the activation distance,
hysteresis, small-object size filters and fusion policy. Nested marked
roots can be processed bottom-up; spatial leaves remain independent
acceleration data. The existing screen-space-error HLOD oracle is not
the authority for authored groups.

### Native recipe record

Example (UUID or numeric target uses the existing logical-target resolver):

    setHlodRecipe -n 42 -type "string" -v "1 1 150 10 0.125 0.25 1";

The quoted fields are schema version, enabled, activation metres, exit
hysteresis metres, minimum original world AABB volume in m^3, minimum
maximum projected AABB area in m^2, and fuse-compatible-surfaces flag.
Zero disables each size test. When both tests are enabled, omit only
when both are strictly below the threshold; a large thin wall survives.
Per-object protection overrides omission (the reference input supports
this; editor flag wiring is still needed). The .tour document parser and
writer round-trip this typed record and strict replay resolves it into
generation-qualified WorldPage staging metadata. It is not yet a live
editor inspector flag, and editor load/save command conversion needs
explicit integration to retain the record in ordinary editing workflows.

### Non-destructive geometry fusion

gpu_scene_hlod_fusion.h provides a CPU reference that consumes eligible
subtree members, their coarsest available retained MeshData, a
root-from-mesh transform, original world AABB, and an externally resolved
material/render-state batch ID. It chooses the highest available LOD
index, omits only authored small objects, merges compatible surfaces
respecting baseVertex/firstIndex, corrects mirrored winding and tangent
handedness, clears stale lightmap charts, and preserves originals.
Invalid geometry fails the complete substitute. Ineligible objects
stay independent and must never be suppressed. The result explicitly
separates replaced, omitted and independent source node IDs. This is
surface batching, not geometric Boolean union or mesh simplification;
full-vertex welding, simplification and meshlet regeneration should
reuse the existing mesh optimizer. No runtime ownership is changed.

### Integration remaining

- Add checkbox/typed fields in editor inspector, undo/redo and
  CmdToTour/TourToCmd round-trip, node deletion/reuse, referenced-scene
  merge, save/load and stable UUID targeting. Carry protection flag
  through same authoring paths. Do not silently drop recipe on re-save.
- Gather each marked static root's eligible descendants after hierarchy
  and LOD resolution, using the existing retained geometry and mesh
  family metadata. Require opaque compatible surfaces, triangle lists,
  no skin/deformation or mutable visibility. Explicitly track independent
  dynamic/blended nodes. Integrate with the existing static-merge
  infrastructure without destructive deletion or double-draw.
- Generate root-local material blocks, run compatible full-vertex
  remap/simplify and meshlet build, assign stable generated asset IDs,
  serialize root/coverage/proxy references in PAK, and fingerprint
  source geometry, material, transforms, LODs, protection and recipe.
  Do not attach generated proxy nodes to the ordinary draw route.
- Implement per-view authored distance to original aggregate bounds,
  hysteresis and atomic source/proxy ownership. Select parent or its
  children (including nested recipes) as a complete cut. Missing proxy
  means originals, not missing geometry; streaming must retain a covering
  representation. Keep Main PVS separate from shadows/RT and invalidate
  certificates unless permanent occluders survive every representation.
- No live GPU adoption, actual cooker proxy emission, editor inspector,
  or PAK substitution wiring is included in this follow-up. The new
  reference implementation and native document/replay staging are the
  integrator's building blocks.

### HLOD acceptance criteria

1. Editor checkbox and all recipe values survive save/reopen, rename,
   reimport UUID remapping, undo/redo, and nested/reference editing.
   Malformed/NaN/negative values and invalid hysteresis fail explicitly.
2. Fixture: static subtree with mixed materials, several source LODs,
   mirrored/nonuniform transforms, large thin wall, tiny props, protected
   object, dynamic/skinned/blended mesh. Coarsest LOD chosen per eligible
   source, expected omissions only, correct surface ranges/UV seams,
   compatible material blocks, unchanged original scene. Check nonzero
   proxy triangles and meshlet coverage, repeat cook byte determinism.
3. Distance sweep at activation and exit thresholds: exactly one
   representation per eligible member, independent meshes always routed,
   no oscillation inside hysteresis, correct nested root ownership.
   Stream out proxy and children separately, stale generation, scene
   reload, material change and teleport: no holes or stale ownership.
4. Pixel/snapshot comparisons below activation must match originals;
   above activation compare against the authored approximation budget,
   not exact pixel equality. No missing protected geometry, wrong
   material, mirrored normals, broken shadows or PVS false negatives.
5. Five-repeat baseline with HLOD disabled versus enabled at identical
   camera distances: record leaf/member visits, draws, meshlets,
   triangles, frame times, memory, package bytes and cook time. Require
   actual reduction in far geometry/draw work and no unexplained
   near-view regression. Integrator owns test execution and merge.
