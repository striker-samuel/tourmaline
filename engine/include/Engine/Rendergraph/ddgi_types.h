// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace tour {
// Immutable terrain inputs shared by live probe relocation and path tracing.
// A null root address leaves the trace mesh-only, including fixed page bakes.
struct DdgiTerrain {
    uint64_t roots = 0;
    uint32_t slot = 0, resolution = 0;
    float originX = 0, originZ = 0, invSize = 0, baseY = 0;
    float range = 0, snowLine = 0;
    uint32_t blocks = 0, ecotopes = 0;
};
static_assert(sizeof(DdgiTerrain) == 48 && offsetof(DdgiTerrain, originX) == 16 &&
              offsetof(DdgiTerrain, range) == 32 && offsetof(DdgiTerrain, blocks) == 40);
} // namespace tour

namespace smvk::ddgi {

// History and baked pages use unpadded directional bins.
inline constexpr uint32_t kIrrResolution = 8;
inline constexpr uint32_t kDistanceResolution = 16;
inline constexpr uint32_t kIrrBins = kIrrResolution * kIrrResolution;
// One additional float4 per probe stores the traced relocation offset.
inline constexpr uint32_t kIrrStride = kIrrBins + 1;
inline constexpr uint32_t kDistanceBins = kDistanceResolution * kDistanceResolution;
inline constexpr uint32_t kMaxProbes = 32768;
inline constexpr uint32_t kMaxRays = 512;

// Baked pages are a bounded streamed-world data set, separate from the small
// camera-following dynamic cascade array. Keep this in sync with
// DDGI_MAX_BAKED_PAGES in ddgi_common.hlsli.
inline constexpr uint32_t kDdgiMaxBakedPages = 512;

// ---- Camera-following cascades (two levels, both scroll with the camera).
// Fine (near): fixed dense spacing. Coarse (far): spacing distance-fitted
// (SDSM-style slow hysteresis) so its volume reaches the estimated far depth.
inline constexpr uint32_t kDdgiCascadeCount = 2;
static_assert(kDdgiCascadeCount == 2, "Update the constant-index DDGI cascade reads in HLSL");
inline constexpr uint32_t kDdgiFineDims[3] = {16, 8, 16};
inline constexpr uint32_t kDdgiCoarseDims[3] = {16, 8, 16};
inline constexpr float kDdgiFineSpacing = 1.5f;
// Coarse spacing clamps, expressed as MULTIPLES of the fine spacing (the
// coarse cascade must stay dense enough to contribute — never stretch to
// a useless 12 m spacing).
inline constexpr float kDdgiCoarseMinScale = 2.0f;
inline constexpr float kDdgiCoarseMaxScale = 4.0f;
// The coarse volume's half-extent in cells ~ (dims.x-1)/2; reach = this *
// spacing must cover the estimated far depth (m_ddgiFar).
inline constexpr float kDdgiCoarseReachCells = 7.5f;

// GPU descriptor of one probe volume (mirrored in ddgi_common.hlsli as
// DdgiVolumeDesc; 64 bytes, 16-aligned). Carries BOTH history-slot BDAs —
// the lit shader picks the published slot via DdgiParams::slot. The two
// dynamic descriptors are embedded in the per-flight DdgiParams slab so
// camera-following origins need no separate shared-buffer upload.
struct alignas(16) VolumeDesc {
    uint64_t irradiance[2] = {}; // per-history-slot irradiance BDAs
    uint64_t distance[2] = {};   // per-history-slot distance-moment BDAs
    float origin[3] = {};        // grid min corner
    float spacing = 0.0f;        // probe spacing (m)
    uint32_t dims[3] = {};       // probe grid dims
    uint32_t atlasPlusOne = 0;   // zero keeps the buffer path for baked pages and fallback
};
static_assert(offsetof(VolumeDesc, atlasPlusOne) == 60);
static_assert(sizeof(VolumeDesc) == 64 && offsetof(VolumeDesc, dims) == 48);

// The lit shader's DDGI sampling params — a small per-view slab (the
// FramePSHot pattern), uploaded per frame and reached through
// FrameUniforms::ddgiParams.Get(). Kept OUT of the monolithic FrameUniforms
// (a 6-field growth there would recompile every shader and bloat the
// per-flight uniform buffer; the single BDA fits the struct's tail pad).
// Mirrored in ddgi_common.hlsli as DdgiParams (192 bytes).
struct alignas(16) DdgiParams {
    VolumeDesc volumes[kDdgiCascadeCount] = {}; // 0 two per-flight dynamic descriptors
    uint32_t volumeCount = 0;                   // 128 live dynamic volumes
    uint32_t slot = 0;                          // 132 published history slot (0/1)
    float strength = 0.0f;                      // 136 blend strength (0..1)
    uint32_t enabled = 0;                       // 140 1 = sample + blend (dynamic)
    uint32_t debug = 0;                         // 144 1 = flat irradiance view
    // 148 fine->coarse cross-fade start, as a fraction of the fine cascade's
    // reach (the fade ends at crossFade + 0.4). Mirrored in ddgi_common.hlsli.
    float crossFade = 0.45f;
    // Baked DDGI pages (ddgi_bake_page.h): fixed world-space VolumeDesc[].
    // Both history slots point at the same snapshot, replaced only on
    // publication of a completed rebake. Sampled on non-RT
    // devices when the dynamic field cannot run and as the
    // far-field base. 0 = none loaded.
    uint64_t bakedPages = 0;     // 152 baked VolumeDesc[] BDA
    uint32_t bakedPageCount = 0; // 160 loaded baked pages
    float shadowLift = 0;        // 164 display adjustment for dim diffuse GI
    uint32_t bakedKeys = 0;      // 168 packed key A (low byte), B (next byte)
    float bakedWeight = 0;       // 172 interpolation toward B in linear irradiance
    float focus[3]{};            // 176 continuous live grid anchor in world space
    uint32_t useFocus = 0;       // 188 zero keeps camera-relative falloff
};
static_assert(sizeof(DdgiParams) == 192 && offsetof(DdgiParams, bakedPages) == 152 &&
              offsetof(DdgiParams, shadowLift) == 164 && offsetof(DdgiParams, bakedKeys) == 168 &&
              offsetof(DdgiParams, bakedWeight) == 172 && offsetof(DdgiParams, focus) == 176 &&
              offsetof(DdgiParams, useFocus) == 188);

struct Grid {
    float origin[3] = {};
    float spacing = 2.0f;
    uint32_t dims[3] = {16, 8, 16};
    uint32_t rays = 128;
    float maxDistance = 20.0f;
    float hysteresis = 0.95f; // 1 keeps valid history, new probes still initialize
    // Quality/control knobs (TOURMALINE_DDGI_*): secondary path scale,
    // direct-sun scale, and trace-all (1 = re-trace every probe each frame,
    // disabling the rotating 1/4 subset).
    float indirectScale = 1.0f;
    float sunScale = 1.0f;
    uint32_t traceAll = 0;
    uint32_t bounces = 3;
    uint32_t relocate = 1; // 1 = run the TLAS probe relocation pass
};

struct alignas(16) RaySample {
    float direction[3];
    float distance;
    float radiance[3];
    uint32_t flags; // 0 miss, 1 front hit, 2 back hit, 3 incomplete
};
struct alignas(16) Irradiance {
    float rgb[3];
    float valid;
};
struct DistanceMoments {
    float mean, second;
};
static_assert(sizeof(RaySample) == 32 && offsetof(RaySample, flags) == 28);
static_assert(sizeof(Irradiance) == 16 && sizeof(DistanceMoments) == 8);

struct Sizes {
    uint32_t probes = 0;
    size_t scratch = 0, irradiance = 0, distance = 0;
};

// Reject malformed grids and allocations above the caller's device/budget limit.
inline bool CalculateSizes(const Grid& g, size_t byteBudget, Sizes& out) {
    out = {};
    if (!std::isfinite(g.spacing) || g.spacing <= 0 || !std::isfinite(g.maxDistance) ||
        g.maxDistance <= 0.001f || g.maxDistance > 1.0e8f || !std::isfinite(g.hysteresis) ||
        g.hysteresis < 0 || g.hysteresis > 1 || g.bounces > 6 || g.rays == 0 || g.rays > kMaxRays)
        return false;
    uint64_t count = 1;
    for (unsigned i = 0; i < 3; ++i) {
        if (!std::isfinite(g.origin[i]) || g.dims[i] < 2 || g.dims[i] > kMaxProbes ||
            count > kMaxProbes / g.dims[i] ||
            !std::isfinite(g.origin[i] + (g.dims[i] - 1) * g.spacing))
            return false;
        count *= g.dims[i];
    }
    const uint64_t scratch = count * g.rays * sizeof(RaySample);
    const uint64_t irr = count * kIrrStride * sizeof(Irradiance);
    const uint64_t dist = count * kDistanceBins * sizeof(DistanceMoments);
    const uint64_t total = scratch + 2 * (irr + dist) + count * 4 * sizeof(float);
    if (total > byteBudget || total > std::numeric_limits<size_t>::max())
        return false;
    out = {static_cast<uint32_t>(count),
           static_cast<size_t>(scratch),
           static_cast<size_t>(irr),
           static_cast<size_t>(dist)};
    return true;
}

// Push mirrors use scalar members to avoid vector alignment surprises.
struct TracePush {
    uint64_t frameUniforms = 0, scratch = 0;
    float originX = 0, originY = 0, originZ = 0, spacing = 0;
    uint32_t dimX = 0, dimY = 0, dimZ = 0, rays = 0;
    float maxDistance = 0;
    uint32_t updateIndex = 0;
    uint64_t oldIrr = 0; // relocation check on carried probes
    // Per-TLAS-instance compact material (albedo/emissive/metallic) for hit
    // lighting. Each 48-byte entry holds two float4s, geometry offsets
    // and padding. See RayMaterial in ddgi_common.hlsli.
    uint64_t rayMaterials = 0;
    // Per-probe relocation offset (float4, written by the TLAS relocation pass).
    uint64_t relocation = 0;
    // Scroll delta (probe units) + reset flag: the trace SKIPS probes whose
    // history carried across the scroll (coord + delta still in [0, dims))
    // except the rotating subset, so only scrolled-in + a rotating 1/N of
    // carried probes are re-traced each frame (incremental tracing).
    int32_t deltaX = 0, deltaY = 0, deltaZ = 0;
    uint32_t reset = 0;
    // Static vertex-position + triangle-index monoblock BDAs for the hardware
    // RT hit-normal fetch (the same buffers the BLAS references).
    uint64_t positions = 0, indices = 0;
    // Tuning knobs: secondary path scale, direct-sun scale, trace-all.
    float indirectScale = 1.0f;
    float sunScale = 1.0f;
    uint32_t traceAll = 0;
    uint32_t bounces = 3;
    tour::DdgiTerrain terrain{};
};
// Fixed choice per volume/dispatch, not a per-ray switch. Hardware RT is the
// only backend (the SDF octree tracer was removed).
enum class TraceBackend : uint8_t { HardwareRT };

static_assert(sizeof(TracePush) == 176 && offsetof(TracePush, positions) == 96 &&
              offsetof(TracePush, bounces) == 124 && offsetof(TracePush, terrain) == 128);

struct BlendPush {
    uint64_t scratch = 0, oldIrr = 0, oldDistance = 0, newIrr = 0, newDistance = 0;
    uint32_t probes = 0, rays = 0, reset = 1;
    float hysteresis = 0, maxDistance = 0;
    // Toroidal history carry (camera-following scroll): a probe at logical
    // coord c this frame lived at c + delta in the previous grid. carry =
    // c+delta inside [0, dims); those probes blend hysteresis against the
    // shifted old history, the rest (scrolled-in territory) reset to 0.
    int32_t deltaX = 0, deltaY = 0, deltaZ = 0;
    uint32_t dimX = 0, dimY = 0, dimZ = 0;
    uint32_t updateIndex = 0; // rotating-subset phase (incremental trace match)
    uint64_t relocation = 0;
    uint32_t traceAll = 0; // 1 = re-trace every probe (skip the copy-history path)
    uint32_t atlasPlusOne = 0;
};
static_assert(offsetof(BlendPush, atlasPlusOne) == 100);
// Relocate above the heightfield before testing six axis rays against meshes.
struct RelocatePush {
    uint64_t relocation = 0;
    float originX = 0, originY = 0, originZ = 0, spacing = 0;
    uint32_t dimX = 0, dimY = 0, dimZ = 0, probes = 0;
    float maxDistance = 0;
    uint32_t relocate = 1; // 1 = push buried probes into open space
    tour::DdgiTerrain terrain{};
};
static_assert(sizeof(RelocatePush) == 96 && offsetof(RelocatePush, maxDistance) == 40 &&
              offsetof(RelocatePush, terrain) == 48);
static_assert(offsetof(TracePush, maxDistance) == 48);
static_assert(sizeof(BlendPush) == 104 && offsetof(BlendPush, deltaX) == 60 &&
              offsetof(BlendPush, relocation) == 88);

} // namespace smvk::ddgi
