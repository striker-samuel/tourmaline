# RFC for a particle effect editor and reusable prefab emitters

**Status** — Proposed for discussion. This document introduces no runtime changes.
New names and limits below are design choices for review.

## 1. Decision requested

Make an effect a reusable, cookable graph. Place it by attaching a binding to a
scene node. Use a referenced `.tour` when the emitter, its parent geometry and
other components should travel together. Keep the existing brush workflow usable
without requiring conversion.

The acceptance scene is a pair of torches. Both share flames and sparks. The
artist halves the spark rate on just the left torch, moves the right one and
changes the shared flame tint. After a cold packaged launch the tint is common,
the rate difference remains and each flame originates at its own wick.

## 2. Current behavior and integration points

- The [source graph](../../engine/include/Engine/Particles/source_graph.h)
  evaluates typed points, height filters and emitter sinks on CPU. Rate is a
  total per sink. Billboard and mesh rows share the evaluation budget.
- The [brush](../../editor/src/editor_surface_brush.cpp) evaluates with capacity
  11 and submits two external emitter lists. The [graph workflow](../particle_source_graph.md)
  stores topology in editor settings. A live result does not guarantee packaged playback.
- [Prefab sessions](../editor_multiworld_prefab.md) already separate worlds,
  history and source saves. Extend their transform-only editing and propagation
  to particle bindings. The [shape pipeline](../shape_assets.md) provides a
  precedent for source registration, recipe discovery and typed content keys.

## 3. Goals and release boundary

| Goal | Observable result |
|---|---|
| P1 Create and iterate | Build a looping effect from a blank project, preview it and undo every authored gesture. |
| P2 Reuse | Share a graph across references while independently varying exposed values and source bindings. |
| P3 Ship | A clean cook resolves every dependency. The application plays both render modes without editor state. |
| P4 Control cost | Authors can identify missing providers, exhausted slots and stale reloads by instance and sink. |

V1 covers continuous and burst emission, simple lifetime envelopes, painted
points, origin, terrain and placement inputs, billboards and mesh instances.
Defer arbitrary shader graphs, particle collisions, ribbons, sub-emitters and
exact GPU rewind. Simulation stays in world space after spawn.

## 4. Authoring workflow and controls

1. **Assets > New > Particle Effect** creates a unique source under project
   content, registers it and opens an origin-to-billboard graph. Dragging it
   into a viewport creates a node and binding in one undoable command.
2. **Particle Editor** shows a searchable node palette, typed canvas,
   selection inspector, timeline and isolated preview. Reject incompatible
   drops inline. Allow fan-in to emitter sources. Duplicate a selection with
   fresh IDs and internal links. Deleting a node lists affected exposures.
3. Edit rate, burst times and counts, duration, looping, source radius, speed,
   lifetime, start/end size, linear RGB and render mode. Show a prototype
   picker for meshes. Expose a scalar or color by stable parameter ID with
   a label, default and bounds. Renaming a label preserves overrides.
4. **Preview** offers play, pause, single tick, restart, seed lock, grid,
   bounds and source normals. Seeking resets and advances fixed ticks with
   a cancellable progress display. The selected sink shows points accepted,
   rows requested/granted, estimated live particles and diagnostics.
5. **Convert brush graph** copies topology and versioned attributes, converts
   selected strokes to local points or explicit surface bindings and reports
   unresolved selectors. Require a destination and show a diff before saving.
   Leave the original settings intact. Disable duplicate brush playback for
   the converted selection in the preview session.

## 5. Asset types and serialization

| Owner | Proposed contract | Lifetime |
|---|---|---|
| `.tourfx` source | Versioned UTF-8 effect with stable node, link, input and parameter IDs | Shared project asset |
| `.tour` binding | Effect key, enabled, autoplay, seed, provider mappings and typed parameter overrides | One per owning node |
| Referenced `.tour` | Node hierarchy, binding and optional local point anchors | Prefab definition |
| `ParticleEffectKey` / `PakAssetKind::ParticleEffect` | Validated graph order, parameter layout, point blocks and stable dependency keys | Cooked package |
| Preview session | Camera, selection, tick, solo flags, transient rows and GPU state | Never serialized to runtime content |

Example proposed source, with omitted attributes taking schema defaults.

```json
{
  "version": 1,
  "durationSeconds": 2,
  "loop": true,
  "nodes": [
    {"id": 1, "type": "particle.source.origin"},
    {"id": 2, "type": "particle.emitter", "rate": 24, "lifetime": 1}
  ],
  "links": [{"id": 3, "from": [1, "points"], "to": [2, "sources"]}],
  "parameters": [{"id": 4, "name": "Sparks", "target": [2, "rate"],
                  "type": "float", "min": 0, "max": 120, "default": 24}]
}
```

The exposed default must equal its target value. Write both in one transaction.
Sort records by ID, preserve link order explicitly where sampling depends on
it and never recycle removed IDs within a document. Keep canvas layout in
editor metadata. Read legacy v1/v2 brush attributes through the existing
decoder. Unknown future versions open read-only with the original bytes intact.

## 6. Prefab ownership, overrides and undo

Resolve graph defaults, then the source binding, then overrides from inner
to outer references. Address edits by reference chain, stable source node ID,
effect identity and parameter ID. Keep explicit values even when equal to the
current default. A missing or retyped target becomes a visible orphan with
remap and discard actions. Block publishing unresolved overrides.

**Edit Effect** writes only the graph. **Edit Prefab** writes the source
binding. **Override Here** writes the parent command stream. Revert removes
one layer and immediately resolves the next. Applying a value to the source
requires a preview of affected instances and a writable source. Clear the
parent override only after successful source save. Preserve other overrides.

Coalesce a drag into one command on the owning history. Escape restores the
pre-drag value. Check source fingerprints before atomic replacement. Keep
both documents dirty on conflict if both have pending edits. Closing a preview
removes its temporary changes without undoing newer parent edits.

## 7. Interfaces and execution model

Proposed C++ contracts, with result types carrying structured diagnostics.

```cpp
Result<EffectPlan> CompileEffect(const EffectDoc&, const DependencyIndex&);
Result<EffectInstance> BindEffect(const EffectPlan&, const Binding&, InstanceKey);
FrameRows EvaluateEffects(InstanceSpan, TickRange, SourceProvider&, RowBudget);
void SubmitEffects(WorldRenderer&, const FrameRows&);
void ReleaseEffect(InstanceKey, StopMode);
```

- Compile validates topology, resolves named plugs and assigns a stable
  evaluation order. Cache the immutable plan by asset revision. Bind resolves
  instance-local overrides and anchors. Keep independent clocks and spawn carry.
- Origin emits at the transformed node. Transform local points once and normals
  by inverse transpose, then normalize. Resolve terrain and placement against
  the correct world revision. Missing data suspends that input and reports its
  key. Never reuse points from an earlier world.
- Advance at 60 ticks/s using application time. Fire a burst once in the
  half-open tick interval containing it, including time zero on each loop.
  Divide counts across retained points by quotient and stable remainder.
  Continuous rates sum to the sink total. Derive seeds from instance, sink,
  point and loop. Restart clears carry, pending bursts and live preview particles.
- One world-level collector combines brush, application and scene requests.
  Reserve existing renderer-owned slots first. Allocate by stable instance
  and sink order, downsample deterministically and report starvation.
  Resolve mesh keys to registered prototype bins at submission. Submit both
  external lists once per frame, including empty lists. Keep slot generations
  so a new owner cannot inherit fractional carry. Drain stops new emission
  while existing particles expire. Hard reset clears only the owner's state.

## 8. Cooking, reload and failure handling

Add recipe discovery, source identity tracking, catalog emission, package
inspection and registry lookup together. Walk dependencies from every binding
through referenced scenes, mesh prototypes and providers. Bake static points
in local space. Require a registered runtime provider or explicit point bake
for editor-only inputs. Reject missing dependencies before package publication.
Version the new scene binding section and gate incompatible readers. Existing
scenes without bindings resolve to zero effects.

Compile changes off the render path. Swap a complete revision at a frame
boundary and retire old buffers after in-flight work completes. Preserve
unchanged instances, restart incompatible sinks and label the last good
preview stale on failure. A cold load failure disables the affected binding
with a diagnostic. Never substitute the default brush graph on failed cook.

## 9. Validation and diagnostics

| Check | Required behavior |
|---|---|
| Duplicate IDs, dangling ports, cycle, no sink or unconnected sink | Reject compile and select the offending link or node. |
| Non-finite values, negative rate/speed/radius/size, lifetime or duration ≤ 0 | Reject edit and cook with field and units. |
| Burst outside [0, duration), nonintegral or negative count, overflow | Reject before allocating or dispatching. |
| Missing mesh, invalid anchor, wrong parameter type or out-of-range override | Report source, instance path and ID. Block cook. |
| Valid empty source or exhausted runtime budget | Emit zero for omitted rows, show counters and recover when capacity returns. |

Use the same validator in the editor and cooker. Bound counts before allocation.
Display estimated steady population as rate × lifetime plus overlapping bursts.
Report actual GPU counters separately when available.

## 10. Acceptance criteria and evidence

| Gate | Fixture and action | Pass condition |
|---|---|---|
| P1 · CPU | Round-trip the example twice, rename Sparks, duplicate and undo | Canonical bytes stabilize, ID 4 survives rename and undo restores the graph. |
| P1 · Timeline | At 60 Hz play two 2 s loops with one burst of 7 at zero and rate 24 | 14 burst requests and 96 continuous spawns before capacity limits. Pause adds none. |
| P2 · Editor | Reference two torches, override one rate to 12, change shared tint, reload and revert | Both inherit tint, rates are 12 and 24, then both 24. Parent history stays independent. |
| P2 · Conflict | Remove exposed ID 4 externally during a dirty edit | Save detects conflict. Reload exposes the orphan and never redirects it by label. |
| P3 · Package | Cook billboard and mesh sinks, hide source tree and launch | Both draw from package keys. Missing prototype fails cook with its owning sink. |
| P3 · GPU | Move a wick, drain and restart it while its sibling runs | Old particles stay in world space, drain expires after lifetime, restart leaves sibling intact. |
| P4 · Stress | Feed 100 points to one 24/s sink with 4 slots, then unload repeatedly | Same four samples for a fixed input, summed rate 24/s, no stale rows or growing allocations after 100 cycles. |

Extend [particle tests](../../tests/test_particles.cpp) for CPU contracts and
add parser, command and package fixtures. Attach a clean cook log, package
inventory, fixed-seed captures and row counters to implementation PRs. Compare
logical spawn requests exactly and GPU images with a documented tolerance.

## 11. Delivery plan and rollback

1. **Data** — Land readers, validator, conversion fixtures and graph round trips.
2. **Editing** — Add the editor, binding commands and two-world override tests.
3. **Runtime** — Connect cook, registry, collector and both rendering paths.
4. **Release** — Pass all gates on clean content and profile CPU evaluation,
   GPU simulation and memory against the same scene with effects disabled.

Keep playback opt-in until the package and isolation gates pass. Disabling it
must preserve authored bindings and the existing brush path. Retain source
backups through migration and recook with the matching reader on rollback.

## 12. Review questions

- Is a separate `.tourfx` source preferable to embedding reusable graphs in
  an existing graph asset family?
- Should a starved sink receive a reserved minimum before distributing the
  remaining slots? The initial policy favors stable ordering for reproducible tests.
