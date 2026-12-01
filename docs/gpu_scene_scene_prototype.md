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

## Remaining production integration

1. ~~DB schema + upload + HLSL (`HierarchyInstance` table)~~ **done**
2. Cluster serialization: persist `WorldPage::hierarchyInstances` through the
   cook/load (a scene-blob section).
3. `ApplySceneReferences`: fill `hierarchyCount` once the subtree lands, and
   (later) stop inlining — build the shared range once.
4. `WorldSynchronizer`: emit one `HierarchyInstance` per cell.
5. GPU: compose `world = placement * local` at the five transform sites
   (`instance_cull`, `work_select`, `raster.vert`, `meshlet.task`, `meshlet.mesh`).

The CPU tests are a reference oracle only, not proof of GPU parity.
