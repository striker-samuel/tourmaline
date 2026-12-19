# Persistent surface compression

The first implementation of [the surface field proposal](https://github.com/striker-samuel/tourmaline/pull/339)
renders a horizontal, opaque patch over a world. Each contact depresses its
geometry in metres. The field persists through camera cuts, off-screen updates
and clean frames. The patch has its own mesh and does not change the terrain
heightfield, collision, navmesh or ray-tracing acceleration structures.

## Game code

Call `CreateSurfaceCompression` once after attaching the world. Supply the world
index of an opaque DefaultLit material from the StandardLit shader family.
The renderer needs GPU Scene raster programs and the Forward+ prepass. Place
the base surface high enough above other geometry to accommodate the full
depression. The outside rim stays at the undeformed height.

```cpp
tour::SurfaceCompressionDesc snow;
snow.origin = {-2.0, 0.1, -2.0}; // minimum X, rest Y, minimum Z
snow.width = 4.0f;
snow.maxDepth = 0.08f;
snow.texels = 256;
snow.material = snowMaterialIndex;
auto* patch = renderer.CreateSurfaceCompression(snow);
if (patch) {
    // Left heel at (0, 0) in XZ, walking toward -Z.
    if (!patch->StampFootprint({0, 0}, {0, -1}, true, 0.28f, 0.04f))
        reportRejectedFootprint();
}
```

The world owns the pointer until channel removal or world destruction.
Creation returns null for an invalid descriptor, an unsupported material or
a duplicate channel. GPU resources are allocated on first use. Check the
renderer log for allocation or shader failures. The registry name is
`surface.compression`. Its sample count follows the world's resolution profile
unless `resolution` selects Full, Half or Quarter. Each sample represents the
centre of a cell. The resolved side must be at least two samples, the requested
side at most 1024. The renderer rejects origins too large to represent the
half-cell rim or full depression in float coordinates.

Serialize calls on the frame thread before rendering. `Stamp(xz, radius, depth)`
takes metres. `StampFootprint` places up to 16 contacts atomically. It normalizes
the XZ direction and mirrors the arch for the other foot. A full queue rejects
new work and increments `Rejected()`. The queue holds 64 contacts. Disjoint and
zero-depth contacts succeed without consuming capacity. `Reset()` discards queued
contacts and starts a fresh epoch. Contacts after reset apply over zero.

## Rendering and lifetime

- The graphics queue runs `SurfaceCompress` on initialization, reset and contact
  frames. A texel takes the maximum of its previous depth and each contact's
  depth times `saturate(1 - distance² / radius²)`. Depth is clamped at enqueue.
  Repeated steps cannot dig past the maximum. No stamp history is replayed.
- Two persistent R32F storage buffers hold the current and previous grid. A
  submitted update retires only its frozen queue prefix. The CPU submission
  receipt tracks successful queue submission. Render graph buffer dependencies
  order the GPU reads and writes. Views recording the same framebuffer share
  the update. The field lives while a renderer retains its GPU storage.
  Removing the channel, losing the last renderer or restarting loses the marks.
- A 256² patch uses 512 KiB for the two grids, 1,585,176 bytes for the 32-bit
  index buffer and up to 1 KiB of contacts per used flight. The regular grid
  has 132,098 triangles. Resolution affects raster cost even on idle frames.
- Prepass, G-buffer, opaque shading, planar capture, raster shadows and motion
  use the same displaced vertices. The caster revision invalidates cached
  directional depth. Local and EVSM shadow passes disable preservation on
  changes. An accepted write can trigger a refresh even when the maximum
  leaves the stored depths unchanged.
- Motion projects previous geometry on continuous updates. First visibility,
  missed versions, cuts and resets suppress invalid velocities. A clean patch
  can use camera reconstruction. Culling uses bounds expanded by maximum depth
  and never suppresses the writer.

## Reproduce the checks

Build the Ninja Release `Benchmark` and `WorldChannelsTests` targets. The
following camera uses the Sponza_10 cook. Set `$project` to its absolute
`.tapp` path and run from the Release build directory in a fresh shell.

```powershell
$env:TOURMALINE_CAM_POS = "7,1.53,-3.15"
$env:TOURMALINE_CAM_FWD = "-0.815,-0.58,0"
$env:TOURMALINE_AUTO_EXPOSURE = "0"
$env:TOURMALINE_AA = "off"
$env:TOURMALINE_DDGI = "1"
$env:TOURMALINE_RNG_SEED = "42"
$env:TOURMALINE_BENCH_OUTPUT = "3840x2160"
$env:TOURMALINE_RENDER_SCALE = "0.75"
$env:TOURMALINE_FOOTPRINTS = "walk"
.\Benchmark.exe --project $project --bench 180 --disable_control --present immediate
```

Run matched cases with `0` (disabled), `flat` (geometry only) and `walk` (eight
alternating prints on frames 2 through 58). The fixture chooses an existing
opaque material and anchors a four-metre patch once relative to the starting
camera. It writes no scene data. Use `--bench-passes` separately to inspect
the writer, depth, motion and shadow costs. Add `--bench_turn=180` to cross the
visibility boundary. The first ten frames are warmup.

Use `audit` for correctness only. It blocks for GPU readback of frames 13–24.
Expect zero mismatched texels, a centre peak of 0.12475586 m after frame 14,
no change on the weaker contact at frame 18 and zero after reset at frame 22.
The diagnostic prints cascade reuse alongside the oracle. A static camera and
`TOURMALINE_MOTION_DUMP` can isolate velocity on the contact and reset frames.

## Initial Sponza_10 measurements

The Release benchmark used an RTX 5070 Ti (driver 617.42), GPU Scene task/mesh
for the scene, indexed draws for the patch, live DDGI, PCF, immediate present
and bilinear tonemap scaling from 2880×1620 to 3840×2160. The camera above
looks down at a patch covering most of the image. Each row gives the median
of three 180-frame runs after a priming run. The p95 and p99 columns are
medians of per-run loop percentiles. CPU excludes waiting.

| Case | CPU ms | GPU ms | Mean frame ms | p95 ms | p99 ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Disabled | 0.481 | 5.107 | 5.429 | 6.077 | 6.336 |
| Flat | 0.459 | 5.711 | 6.134 | 6.853 | 7.114 |
| Walk | 0.448 | 5.704 | 6.148 | 6.825 | 7.084 |

Most of the cost is present with the flat surface. The 0.014 ms difference
between flat and walk is smaller than the run-to-run spread. In a separate
pass trace, the six measured footfalls had median GPU durations of 0.0033 ms
for the writer, 0.0733 ms for depth and 0.0378 ms for the motion override.
Cascade build and four raster passes took 0.0545 and 0.0807 ms respectively.
The static view reused all four tiles between updates. The full Main pass
includes the patch. The narrower scene draw timer excludes it.

The 4K audit matched all 65,536 texels on each of 12 readbacks. Motion
peaked at 59.14 internal pixels on the first contact and zero on the
following clean frame and reset. The weaker overlap stayed below 0.004
pixels. A separate 420-frame turning run recorded three off-screen updates.
Vulkan synchronization validation reported no errors in the PCF and EVSM
checks. Both the disabled and enabled runs reported the same ten warnings
about unconsumed shader outputs. These checks cover one viewport. Concurrent
viewports, planar mirrors and local-light shadow images still need visual
verification.
