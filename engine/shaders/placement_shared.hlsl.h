// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#ifndef TOUR_PLACEMENT_SHARED
#define TOUR_PLACEMENT_SHARED

// Candidate identity and random channels are evaluated on both processors.
// Keep the integer arithmetic unsigned, including for negative world tiles.
#ifdef __cplusplus
#include <cmath>
#include <cstdint>
#include <glm/glm.hpp>
namespace tour::placement_shared {
using uint = std::uint32_t;
using uint2 = glm::uvec2;
using uint4 = glm::uvec4;
using int3 = glm::ivec3;
using float2 = glm::vec2;
using std::floor;
#define PLACE_PRECISE
#else
#define PLACE_PRECISE precise
#endif

// Must match C++ RandomChannel.
#define PLACEMENT_CH_POSITION 0
#define PLACEMENT_CH_ROTATION 1
#define PLACEMENT_CH_SCALE 2
#define PLACEMENT_CH_VARIANT 3
#define PLACEMENT_CH_DENSITY 4

inline uint PlacementSplitMix32(uint x) {
    x += 0x9e3779b9u;
    x = (x ^ (x >> 16)) * 0x21f0aaadu;
    x = (x ^ (x >> 15)) * 0x735a2d97u;
    return x ^ (x >> 15);
}

inline uint PlacementHashMix32(uint state, uint lane) {
    state ^= PlacementSplitMix32(lane + 0x9e3779b9u);
    state *= 0x01000193u;
    return PlacementSplitMix32(state);
}

// StableID as uint4 (mirrors C++ StableID::w).
inline uint4 PlacementMakeStableID(uint seedLo,
                                   uint seedHi,
                                   uint nodeId,
                                   int3 tile,
                                   uint primitiveId,
                                   uint candidateIndex) {
    uint tx = uint(tile.x), ty = uint(tile.y), tz = uint(tile.z);

    uint w0 = seedLo ^ 0x243f6a88u;
    w0 = PlacementHashMix32(w0, nodeId);
    w0 = PlacementHashMix32(w0, tx);
    w0 = PlacementHashMix32(w0, ty);
    w0 = PlacementHashMix32(w0, tz);
    w0 = PlacementHashMix32(w0, primitiveId);
    w0 = PlacementHashMix32(w0, candidateIndex);

    uint w1 = seedHi ^ 0x452821e6u;
    w1 = PlacementHashMix32(w1, candidateIndex);
    w1 = PlacementHashMix32(w1, primitiveId);
    w1 = PlacementHashMix32(w1, tz);
    w1 = PlacementHashMix32(w1, ty);
    w1 = PlacementHashMix32(w1, tx);
    w1 = PlacementHashMix32(w1, nodeId);

    uint w2 = (seedLo ^ seedHi) ^ 0x38d01377u;
    w2 = PlacementHashMix32(w2, nodeId ^ candidateIndex);
    w2 = PlacementHashMix32(w2, tx ^ (tz << 11));
    w2 = PlacementHashMix32(w2, ty ^ (tx >> 7));
    w2 = PlacementHashMix32(w2, primitiveId ^ (ty << 5));

    uint w3 = (seedLo + seedHi) ^ 0xda879e0bu;
    w3 = PlacementHashMix32(w3, primitiveId ^ (tz >> 3));
    w3 = PlacementHashMix32(w3, ty ^ candidateIndex);
    w3 = PlacementHashMix32(w3, tx ^ nodeId);
    w3 = PlacementHashMix32(w3, tz ^ (candidateIndex >> 4));

    return uint4(w0, w1, w2, w3);
}

// 64-bit channel hash as uint2 (lo, hi). Mirrors C++ HashChannel.
inline uint2 PlacementHashChannel(uint4 id, uint channel) {
    uint lo = id.x ^ PlacementSplitMix32(id.y + 0x9e3779b9u);
    lo = PlacementHashMix32(lo, id.z);
    lo = PlacementHashMix32(lo, channel);
    uint hi = id.w ^ PlacementSplitMix32(id.z + 0x85ebca6bu);
    hi = PlacementHashMix32(hi, id.y);
    hi = PlacementHashMix32(hi, channel ^ 0x9e3779b9u);
    return uint2(lo, hi);
}

// [0,1): top 24 bits over 2^24, exact in f32 on CPU and GPU.
inline float PlacementRandom01(uint4 id, uint channel) {
    uint2 h = PlacementHashChannel(id, channel);
    return (float)(h.x >> 8) * (1.0f / 16777216.0f);
}

// Two uncorrelated [0,1) values from one channel hash.
inline float2 PlacementRandom02(uint4 id, uint channel) {
    uint2 h = PlacementHashChannel(id, channel);
    return float2((float)(h.x >> 8) * (1.0f / 16777216.0f),
                  (float)(h.y >> 8) * (1.0f / 16777216.0f));
}

// Y and W of a +Y yaw quaternion for ordinary heightfield scatter only.
// YawFromId is in [-pi,pi]. Reduce its half-angle to [-pi/4,pi/4]
// before the degree 9/10 Taylor polynomials. Split pi/2 to retain
// the small cosine near the endpoints. Native sincos differs across
// devices, and even a one-bit difference invalidates replay.
inline float2 PlacementHeightfieldYaw(float yaw) {
    PLACE_PRECISE float a = (yaw < 0.f ? -yaw : yaw) * 0.5f;
    bool swapAxes = a > 0.7853981633974483f;
    PLACE_PRECISE float x = swapAxes ? (1.5707963705062866f - a) - 4.371138828673793e-8f : a;
    PLACE_PRECISE float t = x * x;
    PLACE_PRECISE float s = 1.f / 362880.f;
    s = s * t - 1.f / 5040.f;
    s = s * t + 1.f / 120.f;
    s = s * t - 1.f / 6.f;
    s = x + (x * t) * s;
    PLACE_PRECISE float c = -1.f / 3628800.f;
    c = c * t + 1.f / 40320.f;
    c = c * t - 1.f / 720.f;
    c = c * t + 1.f / 24.f;
    c = c * t - 0.5f;
    c = 1.f + t * c;
    float y = swapAxes ? c : s;
    return float2(yaw < 0.f ? y : -y, swapAxes ? s : c);
}

// A square jittered lattice permits direct lookup of a candidate by cell.
// There is no dependency on GPU append order or on the camera position.
inline float2 CanopyXZ(uint4 id, uint index, uint side, float2 lo, float2 hi) {
    PLACE_PRECISE float2 jitter = PlacementRandom02(id, PLACEMENT_CH_POSITION);
#if defined(__cplusplus) || defined(PLACEMENT_CANOPY_MASK)
    // Share the rounded reciprocal. A single rounded division can move a
    // tree across a density bin on the island's 192-cell lattice.
    PLACE_PRECISE float2 uv = (float2(index % side, index / side) + jitter) * (1.f / float(side));
#else
    PLACE_PRECISE float2 uv = (float2(index % side, index / side) + jitter) / float(side);
#endif
    PLACE_PRECISE float2 position = lo + uv * (hi - lo);
    return position;
}

inline float CanopyThreshold(float density) {
    return floor(density * 255.0f) * (1.0f / 255.0f);
}

inline float CanopyDensityDraw(uint4 id) {
    return PlacementRandom01(id, PLACEMENT_CH_DENSITY);
}

inline bool CanopyAccept(uint4 id, float density) {
    float q = CanopyThreshold(density);
    return density >= 1.0f || CanopyDensityDraw(id) < q;
}

inline uint CanopySpecies(uint4 id, uint count) {
    return uint(PlacementRandom01(id, PLACEMENT_CH_VARIANT) * float(count));
}

// The scatter and the collision query use the same integer lattice.
// Six by six placement candidates per stand in a 192 x 192 tile.
inline uint CanopyStandIndex(uint index) {
    return (index / 192u / 6u) * 32u + (index % 192u) / 6u;
}

inline uint CanopySpecies(uint4 id, uint count, uint stand) {
    if ((stand & 0x00ffffffu) == 0u)
        return CanopySpecies(id, count);
    uint sum = 0u;
    for (uint k = 0u; k < count; ++k)
        sum += (stand >> (3u * k)) & 7u;
    // At most 56 tickets. The product is exact in unsigned 32-bit.
    uint draw = ((PlacementHashChannel(id, PLACEMENT_CH_VARIANT).x >> 8u) * sum) >> 24u;
    for (uint j = 0u; j < count; ++j) {
        uint tickets = (stand >> (3u * j)) & 7u;
        if (draw < tickets)
            return j;
        draw -= tickets;
    }
    return CanopySpecies(id, count);
}

inline float CanopyScale(uint4 id, float low, float high) {
    PLACE_PRECISE float scale = low + PlacementRandom01(id, PLACEMENT_CH_SCALE) * (high - low);
    return scale;
}

#ifdef __cplusplus
} // namespace tour::placement_shared
#undef PLACEMENT_CH_POSITION
#undef PLACEMENT_CH_ROTATION
#undef PLACEMENT_CH_SCALE
#undef PLACEMENT_CH_VARIANT
#undef PLACEMENT_CH_DENSITY
#endif
#undef PLACE_PRECISE
#endif
