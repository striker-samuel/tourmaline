# Application-owned world timing

WorldRenderer is a consumer of the pose and render state supplied by the app.
It does not choose fixed vs variable step, an accumulator, interpolation policy,
time scale or catch-up budget. The default viewer remains a convenience host.

## API

- `World::AdvanceAnimations(dt)`: advance animator components and unclaimed legacy
  page clips exactly once per call. Call zero, one or many times before drawing.
  `World::Update(dt)` remains the existing component-only operation.
- `WorldRenderer::SetNextRenderTiming(timing)`: publish absolute shader time,
  shader delta, presentation delta, and an optional explicit GPU particle step
  and seed/tick. Last publication wins. No delta is replayed on a second draw.
- `RenderLayerInto(frame, timing)`: direct-host convenience overload.
- `GameLaunchOptions::manualWorldTiming` / `PakAppConfig::manualWorldTiming`:
  when game extensions are enabled, disable the default viewer timing policy.
  The viewer's camera can be disabled separately with `extraOwnsCamera`.
- Custom `App` subclasses can override `MainLoop`; they own the pump contract
  (input, lifecycle, arena reset, acquisition and presentation).

A manual game can choose e.g. fixed simulation and variable presentation:
```cpp
// GameLaunchOptions options; options.manualWorldTiming = true;
// The game also owns previous/current simulation snapshots.
while (accumulator >= fixedStep) {
    previous = current;
    Simulate(current, fixedStep);
    ctx.world()->AdvanceAnimations(fixedStep);
    accumulator -= fixedStep;
}
PublishInterpolatedTransforms(previous, current, accumulator / fixedStep);
engine::WorldRenderTiming timing{};
timing.shaderTimeSeconds = presentationTime;
timing.shaderDeltaSeconds = presentationDelta;
timing.presentationDeltaSeconds = presentationDelta;
ctx.renderer().SetNextRenderTiming(timing); // no GPU particle step requested
```

The interpolation example is pseudocode: applications own the snapshots and
must publish via the world transform APIs. There is no built-in separate pose
snapshot or renderer interpolation policy yet. Motion-vector history remains
the last rendered pose, not the last simulation tick.

## Timing audit

| Previous consumer | New owner/input |
| --- | --- |
| App UpdateDeltaTime, bench pin, input tape | Default app pump; unchanged |
| WorldRenderer Tick / timeSinceStart | Removed; app supplies absolute shader time |
| FramePSHot delta / FPS | Explicit shader delta / presentation delta |
| World::Update / WorldPage::SampleAnimation inside skinning | App/host AdvanceAnimations, skinning reads pose |
| Exposure adaptation/readback | Presentation delta, accumulated across readbacks |
| World-field camera velocity | Presentation delta; render history |
| Particle burst TTL, mesh tail, sprite and mesh emit/sim | Explicit particle step and app tick/seed |
| Camera movement and benchmark flight | WorldRendererElement, unchanged |
| Frame histogram | Presentation delta (not sim dt) |
| Snapshot timing fields | Explicit shader time/delta; legacy keys retained |
| GPU frame counter, temporal effects, readback cadence, streaming epochs | Render-frame indices, not simulation tick |
| Vulkan EngineGlobals | Separate acquire-derived clock, not changed in this PR |
| Audio, UI, physics | Existing separate subsystem/host timing; not changed |

## Remaining GPU boundary

Particles are still GPU-resident and their emit/sim passes are recorded in the
existing framegraph. An explicit positive step enables those passes; a zero
step can draw the existing particle state without advancing it. The viewer
retains its old 1/30 second clamp in its own policy, not in the renderer.
Burst aging now follows the requested particle step rather than a different
unclamped delta.

This first separation does **not** support queuing multiple particle ticks,
particle stepping without any render submission, per-tick emitter snapshots,
or particle interpolation. Those require a simulation submission interface
with per-step resource synchronization and a separate draw-only pass.
A request overwritten before rendering is not a queued step. The app should
only publish one particle step per render until that interface exists.

## Validation

The world entity tests exercise multiple animation advances without a render
and the one-shot timing mailbox. GPU regression scenarios: legacy knight
animation, pause/repeat render, sprite and mesh particles, capture/replay,
and editor live-view park/resume. Full engine/GPU validation is required.
