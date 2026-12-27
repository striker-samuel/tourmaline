# GPU Scene v4 — spatial leaf database

Follows PR #31 (persistent mesh/LOD residency). This stacked PR
implements the GPUIR idea that a **coarse spatial leaf references a
range of persistent instance IDs**, independent of material-sorted
per-view draw records. No CPU or GPU visibility traversal is enabled.

## Spatial ownership

- Leaf width: **64 metres** in XZ, matching Tourmaline's documented
  WorldPartition subcell resolution. Each instance is *owned by* the
  leaf containing its absolute translation (floor semantics for
  negative coordinates). An object's full bounding sphere is included
  in its leaf AABB even when it crosses tile boundaries.
- Each Leaf has a persistent generational row in `Database.leaves`.
- `Leaf.range` contains an actually contiguous span in
  `Database.leafMembers`: `x = first row`, `y = count`, and `z bit 0`
  indicates bounds complete enough for **future** group culling.
- Each LeafMember records an instance `(slot, generation)`; a future
  consumer must validate both the LeafMember row and the referenced
  Instance row generations. No frame-local GfxDraw index is used.
- When the membership length changes, the registry allocates a fresh
  contiguous range and retires old rows via generation-stamped
  tombstones. A stable leaf handle survives membership changes.
- Membership order is deterministic, sorted by instance slot/generation.
  Leaves are ordered by signed `(cellX, cellZ)`.

## Incremental updates

The WorldSynchronizer consumes the SceneRegistry's changed/retired
instance journal after reconcile or transform recalculation:

1. Retire old instance membership using exact generational handles.
2. Upsert changed/created instance identities into the appropriate cell.
3. Recompute only touched old/new leaf bounds and member ranges.
4. A mesh/LOD/residency revision invalidates *leaf safety*, without
   changing membership or its ranges.
5. Publish Leaf + LeafMember table dirty rows using the existing
   per-frame-in-flight Uploader.

Camera movement alone produces zero scene membership changes and
zero leaf-table uploads. Instances moving within a cell do not rewrite
their membership rows. Cell crossing updates two leaves, not every
instance in the world.

### Bulk edits and per-flight updates

During topology reconciliation each drawable world node receives the
generational instance handle resolved from its source key. The binding
is rebuilt whenever the topology changes, including node retirement,
slot reuse and changes to movable blocks. A transform edit reads the
current global matrix through that binding, preserving the high/low
translation. The scene journal deduplicates entries until consumed.
Block moves refit their chunks without changing membership.

Before synchronization, `recalculateGlobalTransforms` can compose a
wide hierarchy level in parallel. This requires at least 32,768 live
entries in strictly increasing slot order. All must belong to that
level and every parent must be at a lower level. This excludes duplicate
marks, retired slots and chains collected at the depth limit. Other lists
retain their original evaluation order. Up to eight parts write independent
global matrices. The caller waits for the entire level, publishes the
journal in its original order, then advances to the next level. Revision
counts and the handling of changes to local float matrices stay the same.

Each ordinary instance slot records its generation, cell index and offset
within the cell. Changing cells moves the last member into the vacated
position and repairs its offset. Several moves can happen before the next
publication. A cell enters the dirty list once. Flush restores sorted
member order, repairs offsets and publishes in signed cell order. Empty
cells release their indices only after successful publication. A recent
destination lookup checks the full cell key and rejects empty slots.

For 1,024 or more dirty cells, flush can split preparation into up to
eight parts with at least 512 cells each. Each instance slot belongs to
one cell, so workers sort disjoint member lists, repair their offsets
and compute conservative bounds against a read-only database. The caller
reserves up to 512 KiB of frame scratch and reuses it across batches of
8,192 cells. Small batches run inline without scratch. The caller joins
the workers before allocating or publishing rows in signed cell order.
On failure the failed cell and all later cells stay queued, even if
their bounds were already computed. A retry recomputes those bounds.

When a flight has at least 256 dirty rows covering at least one eighth of
a table, the publisher reads that flight's dirty bits to find consecutive
runs. Sparse updates still sort the journal. Both paths write exactly the
dirty ranges and leave the entire pending set intact after a failed write.

### Reusing member ranges

When many trees cross cell boundaries together, thousands of leaves can
change length in one frame. A table initially recycles single rows on a
stack. On the first contiguous allocation with enough free rows to try
reuse, it switches both allocation paths to lowest-slot first fit. Each
64-slot word has a free bitmap. A binary tree records the longest free
prefix, suffix and interior run under each node. A request can therefore
find a run that crosses word boundaries or reject a fragmented pool
without sorting a copy of every free slot for every leaf.

Releasing a slot changes its bitmap immediately. Consecutive releases
in one word share a single tree update when a different word is touched
or an allocation begins. Growing the index rebuilds the tree from the
current bitmaps, including any pending changes. A request for even one
row sees all preceding releases.

This index is CPU-only. Each table grows it on demand through the highest
returned slot, rounded to a power of two in words. The range replacement
order, handle generations, wire layout and per-flight dirty journals stay
the same. Callers must use the returned handles, as individual slot
numbers depend on the allocation history.

## Conservative-bounds policy

A leaf is `LeafFlagBoundsComplete` only when ALL its instances
reference a live, generation-matching Mesh with
`MeshFlagCompleteBounds` (full cooked LOD bounds), and their
transformed local spheres are finite. To accommodate arbitrary affine
shear, radius scale is bounded with the Frobenius norm of the 3×3
basis; the result is conservative, though looser than a spectral-norm
bound. Half-extents are rounded outward, and the center is transported
via DoubleFloat. No GPU shader currently tests or trusts these bounds.
Future GPU rejection must still use consistent origin-relative
arithmetic and include its own roundoff policy.

Invalid/non-finite/out-of-range cell positions go to a non-cullable
sentinel leaf. Unknown mesh bounds never lead to dropped instance IDs.

## Deliberately deferred

- No WorldPartition streaming policy change or global CPU BVH removal.
- No CPU coarse frustum traversal or `PassedInstanceRanges` yet.
  `WorldSynchronizer::LeafTickets(db)` exposes the published
  membership range and safety state as a basis for that next step.
- No instance visibility, GPU LOD transitions, meshlet expansion,
  draw batching or rasterization changes.
- Submesh material/pipeline IDs from PR #31 are still provisional.
- CPU Scene.globalTransform is float32; DoubleFloat transport cannot
  recover precision it lost. Upgrade CPU transforms before enabling
  genuine large-world GPU culling.
- GPU-scene table read barriers / shader descriptor publication are
  required when a GPU consumer is eventually added.

## Tests

The headless `GpuSceneLeafTests` target validates: 64m negative
floor semantics, stable leaf identity, contiguous member rows,
slot-reuse generation checks, motion within and across cells,
no-op dirty publication, incomplete-bounds bypass, large-world
positions, sheared transforms, and mesh deletion.
