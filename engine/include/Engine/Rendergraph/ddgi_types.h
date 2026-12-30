// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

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

// Keep sub-step changes in the history. Rounding each frame can erase the
// entire 1% contraction when moving from an open view into a room.
inline float UpdateFarDistance(float previous, float desired) {
    return std::max(desired, previous - (previous - desired) * 0.01f);
}

// Only the grid spacing is quantized, since changing it resets coarse history.
inline float CoarseSpacing(float farDistance, float fineSpacing) {
    const float minimum = fineSpacing * kDdgiCoarseMinScale;
    const float maximum = fineSpacing * kDdgiCoarseMaxScale;
    const float target = std::clamp(farDistance / kDdgiCoarseReachCells, minimum, maximum);
    return std::clamp(std::ceil(target / 0.5f) * 0.5f, minimum, maximum);
}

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
// Mirrored in ddgi_common.hlsli as DdgiParams (224 bytes).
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
    uint32_t bakedKeys = 0;      // 168 A, B bytes then 16-bit opposite-pair weight / 65536
    float bakedWeight = 0;       // 172 interpolation toward B in linear irradiance
    uint64_t farField = 0;       // 176 immutable hash table and compact outer probes
    uint32_t farMask = 0;        // 184 zero disables horizon lookup
    float farSpacing = 0;        // 188 metres between probes
    uint64_t pageMasks = 0;      // 192 optional per-axis candidates for a streamed flight
    uint64_t emitters = 0;       // 200 optional fixed local lights for diffuse ray hits
    uint64_t bakeClimate = 0;    // 208 page-only sun RGB and sky intensity per XZ column
    float bakeSunIntensity = 0;  // 216 solar intensity before weather
    uint32_t reserved = 0;
};
static_assert(sizeof(DdgiParams) == 224 && offsetof(DdgiParams, bakeClimate) == 208 &&
              offsetof(DdgiParams, bakeSunIntensity) == 216 &&
              offsetof(DdgiParams, pageMasks) == 192 && offsetof(DdgiParams, emitters) == 200 &&
              offsetof(DdgiParams, farField) == 176 && offsetof(DdgiParams, farMask) == 184 &&
              offsetof(DdgiParams, farSpacing) == 188 && offsetof(DdgiParams, bakedPages) == 152 &&
              offsetof(DdgiParams, shadowLift) == 164 && offsetof(DdgiParams, bakedKeys) == 168 &&
              offsetof(DdgiParams, bakedWeight) == 172);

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

// Trilinear receivers are at most a cell diagonal from the nominal probe.
// A relocated probe may move another 0.45 cells. Long, nearly tangent
// paths still carry radiance, but must not dominate local visibility.
inline constexpr float VisibilityRange(const Grid& grid) {
    return std::min(grid.maxDistance, 2.2f * grid.spacing);
}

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

// The same world cell must keep its phase as the grid scrolls. Subtract the
// flattened origin from the desired world phase to obtain a local phase.
// Unsigned wrap preserves the low two bits even at negative coordinates.
inline constexpr uint32_t TracePhaseMask(uint32_t updateIndex,
                                         const int32_t* scroll,
                                         const uint32_t* dims,
                                         bool traceAll) {
    const uint32_t origin =
        uint32_t(scroll[0]) + dims[0] * (uint32_t(scroll[1]) + dims[1] * uint32_t(scroll[2]));
    return traceAll ? 0xfu : 1u << ((updateIndex - origin) & 3u);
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
    static constexpr uint32_t Reset = 1u, PageBake = 2u;
    uint32_t flags = 0;
    // Static vertex-position + triangle-index monoblock BDAs for the hardware
    // RT hit-normal fetch (the same buffers the BLAS references).
    uint64_t positions = 0, indices = 0;
    // Tuning knobs: secondary path scale, direct-sun scale, local trace phases.
    float indirectScale = 1.0f;
    float sunScale = 1.0f;
    uint32_t tracePhaseMask = 0;
    uint32_t bounces = 3;
};
// Fixed choice per volume/dispatch, not a per-ray switch. Hardware RT is the
// only backend (the SDF octree tracer was removed).
enum class TraceBackend : uint8_t { HardwareRT };

static_assert(sizeof(TracePush) == 128 && offsetof(TracePush, positions) == 96 &&
              offsetof(TracePush, bounces) == 124);

struct BlendPush {
    uint64_t scratch = 0, oldIrr = 0, oldDistance = 0, newIrr = 0, newDistance = 0;
    uint32_t probes = 0, rays = 0, reset = 1;
    float hysteresis = 0, visibilityRange = 0;
    // Toroidal history carry (camera-following scroll): a probe at logical
    // coord c this frame lived at c + delta in the previous grid. carry =
    // c+delta inside [0, dims); those probes blend hysteresis against the
    // shifted old history, the rest (scrolled-in territory) reset to 0.
    int32_t deltaX = 0, deltaY = 0, deltaZ = 0;
    uint32_t dimX = 0, dimY = 0, dimZ = 0;
    uint32_t updateIndex = 0; // retained for push layout compatibility
    uint64_t relocation = 0;
    uint32_t tracePhaseMask = 0; // same local phases as TracePush
    uint32_t atlasPlusOne = 0;
};
static_assert(offsetof(BlendPush, visibilityRange) == 56 &&
              offsetof(BlendPush, atlasPlusOne) == 100);
// TLAS-based probe relocation (no SDF dependency): the shader casts six axis
// rays and pushes a probe buried in geometry toward its largest open gap.
struct RelocatePush {
    uint64_t relocation = 0;
    float originX = 0, originY = 0, originZ = 0, spacing = 0;
    uint32_t dimX = 0, dimY = 0, dimZ = 0, probes = 0;
    float maxDistance = 0;
    uint32_t relocate = 1; // 1 = push buried probes into open space
};
static_assert(sizeof(RelocatePush) == 48 && offsetof(RelocatePush, maxDistance) == 40);
static_assert(sizeof(TracePush) == 128 && offsetof(TracePush, maxDistance) == 48);
static_assert(sizeof(BlendPush) == 104 && offsetof(BlendPush, deltaX) == 60 &&
              offsetof(BlendPush, relocation) == 88);

} // namespace smvk::ddgi
