# WorldChannels foundation (incremental implementation)

Status: **foundation implemented; runtime migration not complete**.

## Purpose

World data is not intrinsically a heightfield. `WorldChannels` models a set of
world-qualified logical datasets independently of `tour::Map` (authored
scene placement) and `WorldPartition` (spatial demand and stream lifecycle).
`WorldPartition` remains the sole coordinator; no second scheduler exists.

## API

`Engine/WorldPartition/WorldChannels.h` provides:

- `ChannelDesc`: stable ID, world, name, domain, sample representation,
  streaming classification, independent cell dimension and sample count.
- `WorldChannels`: unique per-world registry, discovery by ID/name, typed
  lookup, explicit provider attachment and unregister.
- `IWorldChannel`: logical channel contract with optional existing
  `IWorldStreamProvider` integration.
- `SurfaceChannel<T>`: simple CPU-resident scalar tile store, explicit
  missing/not-resident sampling states, editing revisions and eviction.
- `HeightfieldChannel` and `BiomeChannel`: demonstration of two independent
  formats and spatial resolutions using the same implementation.

## Painting, resolution and texture formats

See [Painting world channels](world_channel_painting.md) for editor
presets, the world-level resolution profile, the TRM3 cook and packed
texture views. Levels can select full, half or quarter resolution per
axis. The terrain source PNGs remain at their native resolution. The
registry can also resolve a new CPU surface against a world profile
before its first tile allocation.

[World palettes](world_palette.md) describes the shared water, soil, grass
and simulation values selected by the painted ecotope weights.

[Atmospheric scale](atmosphere_scale.md) covers compressed worlds, fog
distance and height, and physical sky controls.
[Time of day](time_of_day.md) describes the independent per-view solar
clock and day/night GI volume interpolation.

## Surface wind

Use the `wind` world channel for an area of prevailing horizontal flow.
The terrain host reads this optional object from the zone map. Each pair
is **heading in degrees, speed in m/s**. The heading points where the air
travels. Zero points along +X and 90 points along +Z. Rows increase in
world Z and columns in X, starting at the terrain minimum.

```json
{
  "wind": {
    "resolution": "full",
    "gust": 0.35,
    "grid": [
      [[350, 8], [10, 8]],
      [[90, 2], [0, 0]]
    ]
  }
}
```

Author a square grid of 2 to 256 points per side with speed from 0 to
32 m/s. The optional resolution is `inherit` (the default), `full`, `half`
or `quarter`. The divisor applies to the intervals between points. Both
endpoints stay on the world edges. A reduced map resamples the authored
vectors once during installation. A sample outside the map uses the
nearest border. Set `gust` between 0 and 1 to modulate local speed by
up to that fraction. The default is steady wind.

The CPU and GPU share two signed bytes per point, velocity X and Z in
RG8_SNORM with 32 m/s full scale. A 129×129 grid takes 33,282 bytes
before GPU allocation alignment. Bilinear filtering crosses 0° smoothly
and equal opposing flows cancel. A uniform gust parameter drives two
moving wave fronts without per-frame texture uploads. The map is resident
for the life of the world. Install it before renderer initialization.

```cpp
using Wind = tour::worldchannels::WindChannel;
if (auto* field = world.channels ? world.channels->Get<Wind>(Wind::Id) : nullptr) {
    glm::vec2 mean = field->Velocity(x, z);
    glm::vec2 instant = field->Velocity(x, z, seconds);
}
```

Shaders include `world_wind.hlsli` after `common.hlsli`. Sample
`WorldWindVelocity(frame.wind, xz)` for the mean and pass it to
`WorldWindGust(mean, xz, frame.time, frame.wind.gust)` for animation.
Grass tips bend while their roots stay fixed. Motion reconstruction uses
root motion. Ripples on oceans and lakes follow the wind, while swell,
river currents and high cloud drift retain separate controls.

[Procedural graphs](procedural_graphs.md) can read horizontal wind and
speed at the camera or a moving emitter. A missing wind channel reads as
zero. Launch velocity affects new sprites. Live sprites also sample a
separate, transient field of swept spheres when the box's `response`
is positive. The same field bends grass tips. Moving bodies never dirty
the authored map or force a world texture upload.

## CPU navigation

The terrain preview can install a
`tour::worldchannels::NavMeshChannel` in the optional `World::channels`
registry. The channel name is `navigation.walkable` and its layer is
`StreamLayer::Navigation`. It owns one CPU triangle mesh, built synchronously
on request. Use it on the owning thread between updates.

```cpp
#include <Engine/WorldPartition/NavMeshChannel.h>

using Nav = tour::worldchannels::NavMeshChannel;
auto* nav = world.channels ? world.channels->Get<Nav>(Nav::Id) : nullptr;
std::vector<tour::NavPoint> route;
if (nav && nav->FindPath({-2470, 0, 6262}, {-2420, 0, 6304}, route)) {
    // Both endpoints have been projected onto the local walk surface.
}
```

`Build(centerX, centerZ, sampler)` replaces the 64 × 64 m patch on a
1 m lattice by default. Half and quarter resolution use 2 m and 4 m
spacing across the same patch. The sampler returns an optional `Nav::Column{floor, ceiling}`
at the requested XZ point. Omit the ceiling for open sky and return
`std::nullopt` for water, holes or missing terrain. The sampler is borrowed
only during the build. An unsuccessful rebuild clears the old mesh.

The upright agent needs 2 m of clear space above its feet and a 1 m
diameter. The centre and eight rim samples must all find support within
0.3 m below the highest contact. The test runs at each vertex and quad
centre. This is a sampled approximation for single-layer ground. Thin
features between samples can be missed. The existing navigation solver
returns an unsmoothed corridor across shared triangle edges. Rebuild the
patch explicitly when moving the search area or changing the terrain.
Streaming, dynamic obstacle avoidance and multi-floor routing remain open.

## Lifetime and correctness

`WorldPartition::AddProvider` borrows provider pointers. Hosts must detach
providers before unregistering channels or tearing down a world. Do not assume
the channel registry owns the active `WorldPartition`. The registry does not
automatically publish uploaded textures, schedule IO, or recook edited tiles.

Each data source must preserve durable edits **outside** transient resident
tiles before eviction. The foundation stores an edit revision to support
invalidation but **does not yet implement persistence**. Do not evict edited
tiles without a host persistence/flush step.

`SurfaceChannel<T>::At` is a nearest-lower-grid-sample query; it is not a
replacement for the existing heightfield's filtering, seam topology, normal
calculation or high-performance GPU path.

## What remains before a full migration

1. Integrate the existing heightfield asset/paint source as an adapter rather
   than maintaining a parallel authoritative height copy.
2. Define channel-qualified resource keys and full typed 2D/3D/objects demand
   independently of the fixed `StreamLayer` enum and root-cell `StreamRequest`.
3. Implement real asynchronous channel IO/cook, fallback, budgets, dependency
   tracking and fence-safe GPU retirement through `WorldPartition`.
4. Extend the terrain resolution profile and mask persistence to arbitrary
   channel manifests and host-defined formats.
5. Make runtime terrain, physics, placement, rendering, and editor queries use
   channel facades while preserving the optimized internal heightfield path.
6. Retain historical `.tour` `CreateTerrain`, `TerrainPaint` and
   `kCreateTerrainRefBase` meanings; migration requires separate fixtures.
7. Add GPU, large-world, teleport, multi-world, seam and persistence tests.

The terrain editor works on the source tiles. The renderer uses packed
cooked pages and its existing terrain patch cache. The navigation preview reads the same CPU terrain. See
`docs/world_partition.md`, `docs/terrain_world_semantics.md` and
`docs/terrain_legacy_migration_contract.md` for existing constraints.
