# Virtual texture pages for a surface cache

This experiment implements the page addressing and lifetime portion of
[the hybrid VT proposal](hybrid_world_tiles_virtual_texturing_proposal.md).
It runs in headless tests. The shader has a standalone compute consumer.
No renderer pass, material, pak reader or world provider uses it yet.

A surface cache needs a stable answer when a requested chart is absent,
late or invalid. A wrong layer can transfer light between unrelated
surfaces. Establish address, publication and retirement rules before adding
radiance writes. Keep the existing mip streamer for ordinary materials.
World cells can contribute interest, but a page belongs to its texture.

## Storage and sampling

Use one immutable texture revision per cache. The owner gives each new
incarnation a unique nonzero 64-bit revision, including after reload.
The page ID is the sum of all preceding mip page counts plus the row-major
index at this mip. Dimensions halve with floor and clamp to one. Each axis
must start in [1, 65536]. Stop at the first level fitting in 128 by 128.
This pins one fallback layer. Far-field minification beyond that level
needs a separate filtered tail before use in general materials.

For a 513 by 257 image the grids are 5 by 3, 2 by 1 and 1 by 1. The bottom
right page at mip zero is (4, 2). Halving those coordinates gives (2, 1),
outside the next grid. Both implementations reproject the original clamped
UV into each actual mip. UV 1 selects the last page, preserving the edge
footprint. The caller supplies an integer mip. Feedback requests that mip
even when sampling falls back. Higher accuracy demand can be combined with
CPU prefetch by OR-ing bits before planning.

Use Layout::Decode to select the source mip. Layout::Extract copies from a
tightly packed, uncompressed mip into a separate 130 by 130 buffer. A
one-texel gutter on each side supplies the adjacent source texel, including
corners. Clamp only at the image boundary. Use one array layer per slot,
one physical mip, a linear clamp sampler and no anisotropy. Each layer
is independently writable and filter taps cannot cross layers. The host
must check array layer and format limits. Compressed blocks, repeated UVs,
trilinear filtering and seams between independent surface charts need their
own production paths.

| Storage | Size |
| --- | ---: |
| RGBA16F layer | 135,200 bytes |
| 256 layers including root | 34,611,200 bytes |
| 16,384 square virtual image, 21,845 pages | 87,380 bytes per table |
| Feedback for the same image | 2,732 bytes per frame |

These are payload sizes. Also charge memory alignment, table copies, staging,
readback, CPU bookkeeping and retired resources. A full page adds 3.15%
gutter texels. Partial pages use a complete layer. The planner allocates
once at creation and uses a heap of eligible slots per batch. For P pages,
L layers, D set bits and B selected replacements, planning takes
O(P/32 + L + D + B log L). Snapshot copies P entries and scans L slots.
This dense design trades bandwidth for simple, bounded lookup.

## Integration contract

1. Create a cache on the render thread. Pass a zeroed feedback array of
   Layout::FeedbackWords() words to Plan with completed fence zero and at
   least one ticket of output space. Upload the root to layer zero first.
   Keep the existing fallback bound until Snapshot succeeds.
2. Finish each ticket exactly once after its writer has stopped. Success
   requires completed data and a visibility dependency for future sampling.
   On cancellation or failure, wait for any submitted write before reporting
   failure. A stale completion is rejected. Ticket checks cannot stop a
   physical write already queued against recycled storage.
3. Snapshot into a fresh frame table of PageCount() uint32 entries with a
   strictly increasing graphics timeline value that covers every reader of
   that table. Preserve its bytes until that value completes. UINT32_MAX
   means absent. Never bind a table from a different image or revision.
4. Bind the matching extent, array, table and per-frame feedback. Zero the
   feedback buffer on creation and before each reuse, order the clear before
   shader atomics and order shader writes before readback. Read only completed
   feedback. Bit i in word w requests page 32*w+i. Discard old revisions.
5. Call Plan once per batch with the last completed value on that graphics
   timeline and a ticket count capped by available staging, upload and work
   budgets. Continue sending current demand. Misses include ongoing writes.
   Requested resident pages are protected, then free slots and least recently
   requested layers are used. Eviction removes a mapping from future tables.
   A layer with outstanding readers waits for their last fence. Retry deferred
   misses in later batches. Feedback gives priority to coarser requested mips
   then higher IDs. Persistent oversubscription can starve fine detail.
6. On reload, retire the entire old cache, array and table buffers together
   after draining writers and readers. A new revision cannot reuse that
   storage early. A mutable surface producer will need chart and lighting
   invalidation, neighbor gutter refresh and copy-on-write updates.

## Evidence required before renderer adoption

Run the headless gates in a configured test tree.

~~~sh
cmake --build out/build/tests --target VirtualTextureTests
ctest --test-dir out/build/tests -R '^virtual_texture(_shader)?_tests$' --output-on-failure
~~~

The CPU test compares bilinear samples to full mips and simulates failures,
eviction and delayed readers. The shader test compiles a consumer with DXC.
Neither validates Vulkan execution. The next integration should pass all
of the following checks before enabling a surface radiance producer.

- Dispatch the compute fixture once (8 by 8) against the 513 by 257 image.
  Compare all 64 results and the exact feedback mask with CPU lookup for root
  only, intermediate residency and full residency. For float test data in
  [0,1], derive tolerance from device subtexel precision and target format.
- Run validation layers with three overlapping frames, delayed uploads,
  canceled requests, pool exhaustion, teleports and reloads. Require zero
  validation errors, mismatched page identities and writes to live layers.
  When the working set fits and uploads succeed, require all requested pages
  to become resident and subsequent identical feedback to issue no uploads.
- Compare repeated materials, unique paint and a mixed scene against mip
  streaming. Repeat a fixed pan, spin and teleport path at 3840 by 2160
  output and 2880 by 1620 internal. Keep the shared pipeline cache enabled.
  Report first and repeat runs separately, actual scaler, p95 CPU/GPU time,
  peak bytes including staging, IO and upload bytes, hit rate, feedback age
  and frames to full detail. Reject budget overruns or visible seams.
  Set scene-specific time and memory budgets before collecting results.
- Retain the normal material path until equal-quality captures and measured
  memory or traffic savings justify opting in. Require independent review
  of the Vulkan synchronization and surface invalidation rules.
