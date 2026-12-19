# Application-owned world timing

The app owns simulation frequency, render frequency, interpolation policy,
time scale, catch-up, and step identity. WorldRenderer consumes a published
world pose and explicit presentation inputs; it never advances animation or
dispatches particle emission/integration while building a render frame.

## APIs

- `World::AdvanceAnimations(dt)` advances animator components and unclaimed
  legacy page clips. `World::Update(dt)` remains the component-only operation.
- `WorldRenderer::SubmitParticleStep(dt, tick, camera)` consumes the emitter
  rows currently set on the renderer and submits sprite/mesh emit + integration
  on the graphics queue without a framebuffer, acquire, present or RenderFrame.
  Every successful positive step completes before returning. Zero is a no-op;
  invalid/negative delta is rejected. It does not clamp the step or derive a seed
  from render frame count.
- `RenderPoseSnapshot::Capture(hierarchy, handles, tick)` captures immutable
  double-precision local TRS values for selected nodes or skeletal joints.
  `PublishInterpolated(targetHierarchy, targetHandles, previous, current, alpha)`
  explicitly publishes translation/scale lerp and quaternion slerp to the
  app's separate render hierarchy through generation-checked journal setters.
  Target mapping, topology, asset lifetime, births/deaths and discontinuities
  are application-owned. It is not a deep copy of World or its GPU resources.
  Reject non-TRS, stale or duplicate handles; exact endpoints use original matrix.
- `WorldRenderTiming` carries absolute shader time, shader delta, presentation
  delta and particle interpolation alpha. No simulation step can be requested
  by a render timing publication. Deltas are consumed once; absolute shader
  time and interpolation are retained for repeat draws.
- `GameLaunchOptions::manualWorldTiming` / `PakAppConfig::manualWorldTiming`
  opt out of the default viewer animation and particle scheduling. Camera
  controls are separately disabled with `extraOwnsCamera`. Custom App subclasses
  can override MainLoop and own the platform/frame lifecycle.

## Example (application policy pseudocode)

```cpp
// GameLaunchOptions options; options.manualWorldTiming = true;
// Load/bind a separate presentation World; map its nodes/pages to simulation.
while (accumulator >= step) {
    previous = current;
    SimulateGameplay(step);
    simulationWorld.AdvanceAnimations(step);
    renderer.SetExternalParticleEmitters(BuildEmitterRows(simulationWorld));
    if (!renderer.SubmitParticleStep(step, ++tick, simulationCamera))
        HandleSimulationFailure();
    current = CapturePose(simulationWorld, tick);
    accumulator -= step;
}
const double alpha = accumulator / step;
PublishPoseToPresentationWorld(previous, current, alpha);
tour::WorldRenderTiming timing{};
timing.shaderTimeSeconds = presentationTime;
timing.shaderDeltaSeconds = presentationDelta;
timing.presentationDeltaSeconds = presentationDelta;
timing.particleInterpolationAlpha = float(alpha);
renderer.RenderLayerInto(frame, timing);
```

Call the explicit particle step between frames on the graphics owner
thread, with other queue producers quiescent. It waits for local uploads
and GPU retirement. Callers can read back the completed step immediately.

The automatic viewer tick clamps the step to 1/30 s and uses alpha=1.
Once the pools are initialized it queues each tick on graphics and returns
after submission. The command buffer captures emitter bytes, updates slot
zero after previous draws and integrates before later draws. The simulation
shaders use device addresses and push constants so they need no flight
descriptor set. This ordering also covers multiple ticks between draws and
ticks followed by a skipped draw. Pool creation still waits for initialization
uploads. Resizing retires previous readers before replacing the buffers.

The particle pool stores previous tick state in each slot, initializes history
on spawn, captures before integration, and interpolates in the draw shaders.
Mesh culling uses the same interpolated pose as drawing. Death is immediate
and a recycled slot starts with its new spawn pose; ambient wrapping resets
position history to avoid streaking across the volume. The existing stable
emitter-slot convention still applies; this is not an emitter identity redesign.
Motion-vector history remains previous **render**, not previous simulation tick.

## Timing audit

| Consumer | Owner/input |
| --- | --- |
| App UpdateDeltaTime, bench pin, input tape | Default app pump |
| WorldRenderer Tick / timeSinceStart | Removed; absolute shader time supplied by host |
| FramePSHot delta / FPS | Explicit shader delta / presentation delta |
| Animator / legacy page clips | App AdvanceAnimations, never render |
| Exposure adaptation | Presentation delta |
| Streaming velocity | Presentation delta, previous render camera |
| Sprite and mesh emit/sim, burst TTL, mesh tail | Explicit SubmitParticleStep |
| Sprite and mesh interpolation | Explicit alpha, prior simulation pose |
| Camera/benchmark flight | WorldRendererElement |
| GPU frame counter, histories, readbacks, streaming epochs | Render frame identity |
| Vulkan acquire-derived EngineGlobals, audio, physics, UI | Existing separate subsystem clocks |

## Integrator validation (required before merge)

Build all engine, App, Benchmark, Editor, and sample targets with the existing
CMake/CI configuration. Recompile every shader variant and run all CTest/CPU
suites, particularly world entity, particles, GPU struct layouts, scene
mutation and rendergraph contracts. Run text-integrity checks. Confirm 96-byte
sprite and 144-byte mesh particle strides, unchanged 80-byte sprite draw and
208-byte mesh cull push ABI, and unchanged mesh VS push offset 192/size 32.

GPU validation with Vulkan synchronization validation enabled:

1. **Independent ticks:** initialize a deterministic single-emitter fixture.
   Step exactly 60 times at 1/60 without any framebuffer acquire/present.
   Read back live pool, carry, free-list count and positions. Compare with the
   same 60 tick inputs but rendering once, twice or zero times between ticks.
   Render count must not alter simulated state; compare semantic live particle
   records sorted by identity/attributes (atomic free-list ordering may differ).
   No missing or duplicated ticks. Record exact tick IDs and dt.
2. **Pause & interpolation:** after two known ticks, render alpha 0, .25, .5,
   .75 and 1 with the same shader time. Position, life/size and rotation must
   match endpoint/intermediate values; quaternion stays normalized. Mesh cull
   and draw must agree at frustum edges. Repeat render at constant alpha,
   verify particle pool and animator cursor readbacks unchanged. Test
   emitter birth, death, recycled slots and ambient wrapping (no old-slot
   ghost or volume-spanning trail).
3. **Emitter changes:** change emitter rows between multiple ticks before one
   render; verify the earlier step consumed its own parameters. Stop emission,
   advance beyond max lifetime, confirm all slots return to free list. Stress
   emitter cap, one-shot bursts, mesh prototype admission, invalid dt and zero
   dt. No NaNs/out-of-bounds/duplicate free slots.
4. **Pose:** exercise the CPU snapshot test, translation at large world
   coordinates, parent-child transforms, rotation +/- quaternion hemisphere,
   non-uniform scale, skeletal joints, stale handles and topology replacement.
   Assert simulation hierarchy is unchanged while presentation values change;
   check GPU journal publication and motion-vector history across repeat draws.
5. **Compatibility:** legacy knight clip and animator demo, editor play/park/
   resume, Asteroids bursts, sprite dust/rain, mesh debris, multiple viewports,
   resize, swapchain recreate, hot-reload, teardown and snapshot replay.
   Capture at alpha=1 and compare to base using the repo's capture tools;
   investigate differences rather than blindly updating golden hashes.
6. **Synchronization:** run with validation layers and synchronization
   validation; zero Vulkan errors/warnings attributable to these changes.
   Stress async graphics/compute passes, upload overlap, repeated no-render
   ticks and resize. Verify no queue mutex deadlock or resource use after free.
7. **Performance:** compare baseline and new branch using the same
   benchmarks/perf_harness scenarios and deterministic seeds; include particle
   heavy and particle-disabled scenes. Report CPU/GPU ms and p95 frame time,
   including 120 Hz simulation / 60 Hz rendering. Require particle-disabled
   scenarios within noise and explicitly quantify blocking path cost.
   Do not merge if default interactive particle regressions are unacceptable;
   optimize submission synchronization before switching the production path.

Suggested review artifacts: CI log, validation-layer log, pool readback diff,
alpha contact sheet, capture/replay comparison, benchmark CSV. The source
changes were made remotely without a local GPU/build; these are acceptance
criteria, not claimed passing results.
