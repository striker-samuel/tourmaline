# GPU Scene v5: coarse CPU leaf selection + GPU instance verdict kernel

Stacked on **PR #34** (spatial leaves), which depends on **PR #31**
(mesh/LOD residency). GPUIR's split is preserved: CPU chooses coarse
spatial groups; GPU tests individual instances.

## CPU: PassedInstanceRanges

`SelectPassedInstanceRanges(db, LeafTickets, RelativeFrustum, mode)`
evaluates a *leaf* once, never looping over its member instances. Each
accepted `PassedInstanceRange` contains:

- `members.x`: first persistent LeafMember row
- `members.y`: count
- `members.z`: prefix offset in this view's candidate space
- `leaf.xy`: persistent Leaf slot + generation

The ordered ranges cover candidate space without gaps. The GPU
binary-searches `members.z` to identify each candidate's range.
No CPU per-instance material sorting or visibility test is required.

The CPU frustum is defined in **render-origin-relative coordinates**:
double-precision inward planes and a double world origin. Leaf centers
are reconstructed from DoubleFloat before subtracting the origin.
Each leaf AABB is tested against the six planes using projected extent.
Incomplete/non-finite bounds pass conservatively.

Invalid snapshots, duplicate leaf identities and capacity overflow
produce **no partial candidate set**. The caller retains legacy
rendering until candidate generation is fully valid. Caps are 65,536
leaf ranges and 1,048,576 instance candidates, separate from the
existing meshlet/draw caps.

### Reusing bounds across views

The main camera and shared sun selection use
`WorldSynchronizer::SelectPublishedLeaves`. For publications of 256
tickets or more, `PublishedLeafIndex` waits for two successful checked
selections before building double-precision bounds for runs of 16
tickets in spatial order. A whole run can be skipped only when every
bound is complete and the current frustum rejects the enclosing box.
Otherwise the ordinary leaf test decides. Each view gets new ranges,
prefixes and capacity checks in its original ticket order.

The index tracks the database, registry, leaf and member revisions,
and the ticket span. Reset, rebuild or a changed key discards the
bounds. Small or changing publications, arbitrary ticket spans and
overflow retries retain full validation. No visibility result survives
a camera move. The GPU interface and candidate caps are unchanged.

On the private Highlands island, the median sampled CPU time for
coarse sun selection fell from 0.148 to 0.034 ms on both the flight
and the forest walk. The six sampled shadow candidate counts matched
on every run. The table shows loop timings in milliseconds. Each arm
ran five times per route with the shared pipeline cache enabled.
Repeat columns are medians of the four runs following the first.

| Route | Selection | First p95 | Repeat p50 | Repeat p95 | Repeat p99 |
| --- | --- | ---: | ---: | ---: | ---: |
| Flight | Per leaf | 16.812 | 15.808 | 16.566 | 16.834 |
| Flight | Grouped | 16.299 | 15.617 | 16.425 | 16.775 |
| Walk | Per leaf | 18.939 | 17.933 | 18.864 | 19.570 |
| Walk | Grouped | 18.500 | 17.673 | 18.773 | 19.258 |

These runs used an RTX 5070 Ti, 2880 × 1620 rendered to 3840 × 2160
with linear scaling, the same cooked scene and shaders, solid tree
task/mesh, vertex-shaded grass, 10 warmup and 356 moving frames. GPU
p95 moved by less than 0.1 ms in either direction. The saving is on
the CPU. In six paired captures the largest absolute 8-bit channel
differences were 1 in flight and 5 on foot. In a separate editor run
at 1147 × 860, the median repeat Lit loop p95 went from 9.98 to
9.70 ms. That editor test used task/mesh for both trees and grass.

## GPU: deterministic instance visibility verdict

The standalone `gpu_scene_instance_cull.cs.hlsl` stage produces
one verdict per candidate. Each thread follows these steps.

1. Binary-searches its prefix range.
2. Validates the generational leaf and member interval.
3. Reads the member and validates the referenced instance generation.
4. Validates the shared-mesh slot and generation.
5. Rebases DoubleFloat world translation against the view origin.
6. Tests the conservative instance sphere under an affine basis
   (Frobenius radius supports shear and nonuniform scaling).
7. Writes exactly one fixed-position verdict; incomplete bounds bypass
   rejection, and stale references generate a deterministic invalid
   verdict.

This stage preserves the input ordering. For subsequent work
generation and rasterization, see the
[GPU Scene task/mesh path](gpu_scene_task_mesh_raster.md#runtime-integration).

The per-view GPU buffer contains a high/low origin and six inward
float32 planes. The compute push block contains BDA pointers and
row/range bounds. CPU and GPU must use a compatible relative frame.

## Original integration constraints

The v5 design predated runtime integration. It required compatible
relative camera matrices and instance transforms, CPU and GPU capacity
checks, transfer barriers, and verification against existing rendering
paths. Today the renderer can use the fused cull shader as well as the
standalone stages. CPU leaf selection runs before dispatch.

## Tests

`GpuSceneCandidatesTests` is headless. It covers near/far leaves,
incomplete bounds, signed cell coordinates, prefix offsets, duplicate
and invalid tickets, overflow failure, pass-all validation, same-cell
motion, generational slot reuse and 1e12-unit render origins. Grouped
selections are checked against the full selector across moving views,
invalidations, missing bounds, capacity failures and partial groups.
