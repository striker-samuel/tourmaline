# GPUScene hierarchical (sub-hierarchy) instancing: reference oracle

Device-free ABI + validation + placement-composition oracle for **hierarchical
instancing**. This is a DISTINCT instancer from `Engine/Placement` (point-cloud /
single-surface prototypes, no hierarchy): it reuses a contiguous **node range**
of the hierarchy across many placements.

## Model

A grid (e.g. the 32x32 Bistro grid) inlines 1024 identical cells as contiguous
node ranges. Hierarchical instancing keeps ONE shared range and stores 1024
placements, resolving `worldTransform = placement * localTransform` at render
time (`localTransform` = the node's own transform within the range).

| Record | Meaning |
|---|---|
| `HierarchyInstance` | One placement: `hierarchyStart` + `hierarchyCount` (the shared node range), `transformStart` (per-instance transform entry), `translate`/`rotate`/`scale` (the placement). |

## Placement composition

```
placement = T * Rx * Ry * Rz * S      (rotate in Euler degrees)
world     = placement * localTransform
```

`ComposePlacement` is the reference for the GPU stages, which currently read a
pre-baked per-cell world basis and must instead compose `placement * local`.

## Validation

- Nonempty node span within the hierarchy node count.
- Finite translate/rotate/scale.

## Read-only grid detection

`DetectGrid` (structural, name-independent) finds repeated identical subtrees
via a bottom-up structure hash — used by `TOURMALINE_GRID_DIAG=1` to log the
reduction before any emission is wired. The runtime diagnostic confirmed the
merged World hierarchy has no `parent` links and per-cell mesh handles, so the
cell identity must be authored at the source (`reference -instance`).

## Range publication and GPU composition foundation

The synchronizer validates the page-local to merged-node mapping before
publishing a range. The placeholder is mapped independently, and holes,
noncontiguous nodes, singular roots, and roots that do not match the authored
TRS stay on the existing flat path. Local transforms are computed from double
world matrices. The transform range interner compares all components after
hash lookup and allocates contiguous table slots, so mixed prototypes cannot
accidentally share the first cell's transforms. Topology changes retire old
rows (including dirty tombstones for each flight) before publishing new ones.

The HLSL helper `GpuSceneComposeHierarchyInstance` supplies the common
placement-times-local affine composition, including a split translation.
It is not dispatched or called by the live renderer yet. Transform sharing
alone is not geometry/prototype sharing; each record still names its own
inlined source nodes.

## Remaining production integration

1. ~~DB schema + upload + HLSL (`HierarchyInstance` table)~~ **done**
2. ~~Cluster serialization and authored subtree range recording~~ **done**.
3. ~~WorldSynchronizer: validate and publish placement and transform ranges~~
   **done for topology snapshots**. Runtime hierarchy edits and unsupported
   parent transforms need an ownership policy before the hierarchy can draw.
4. Cooker: persist explicit prototype identity, build shared nodes once,
   account for nested references and preserve fallback ownership.
5. GPU: add node-to-renderable mapping, generational visible-mesh expansion,
   range bounds and per-view culling, BDA/count plumbing, synchronization
   and capacity handling. Wire composition into all indexed, mesh, motion,
   shadow and transparent consumers before suppressing the flat path.
6. Fresh `--instance` cook and Vulkan screenshot comparison against the
   equivalent inline scene (opaque, masked, transparent, shadows, motion,
   rotated/nonuniform placements and multiple prototype/page lifetimes).

The CPU tests are a reference oracle only, not proof of GPU parity.
