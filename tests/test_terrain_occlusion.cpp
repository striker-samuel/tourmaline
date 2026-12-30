// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// GPU-free regressions for the heightfield sun ray and its maximum-height hierarchy.
#include "../engine/shaders/heightfield_sun.hlsli"
#include <Engine/Rendergraph/terrain_occlusion.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

int main() {
    using namespace smvk::terrain;
    auto atlas = NewOcclusionAtlas();
    auto check = [](bool yes, const char* msg) {
        if (!yes)
            std::fprintf(stderr, "FAIL %s\\n", msg);
        return yes;
    };
    bool ok = true;
    // A diagonal slope in the Highlands R16 atlas. The receiver and its
    // first tap move through a cell together. The rise must stay constant
    // even when one tap crosses a hardware filtering quantization boundary.
    using namespace tour::terrain_sun;
    const glm::vec4 taps = glm::vec4(52500, 52680, 52180, 52000) / 65535.f;
    constexpr float pitch = 40000.f / 4096.f;
    constexpr float first = .25f * pitch;
    constexpr float rise = (.15f * 180.f + .20f * 500.f) * 5120.f / 65535.f;
    bool stable = true;
    for (int i = 0; i <= 256; ++i) {
        const float u = .85f * i / 256.f;
        const float v = .8f * (256 - i) / 256.f;
        const float receiver = SunBedBilinear(taps, u, v);
        const float blocker = SunBedBilinear(taps, u + .15f, v + .20f);
        stable &= std::abs((blocker - receiver) * 5120.f - rise) < .002f;
    }
    ok &= check(stable, "sub-texel sun ray keeps millimetre precision on a steep face");
    ok &= check(SunSlopeSpread(1.5f) > 2.f * SunSlopeSpread(.5f) &&
                    SunContactWidth(pitch, first, 1.5f) > .5f,
                "sun penumbra survives projection onto a steep face");
    for (float slope : {.0001f, .01f, .25f, 1.5f, 12.f, 100.f}) {
        const float spread = SunSlopeSpread(slope);
        const float contact = SunContactWidth(pitch, first, slope);
        float floor = 0.f;
        for (float t : {first, pitch, 3.f * pitch, 150.f, 1024.f, 4096.f}) {
            const float edge = t * slope + first * .035f - std::max(contact, spread * t);
            ok &= check(edge >= floor, "sun lower edge clears flat ground and never descends");
            floor = edge;
        }
    }

    // A sub-texel track march must not shadow a bare ridge a second time.
    // A 15 cm lip should still occlude the bottom of a rut a metre away
    // when the sun clears the local tangent by only 10 cm per metre.
    ok &= check(SunDetailSlope(.6f, 1.f) == 0.f && SunDetailSlope(.6f, -.4f) == 1.f &&
                    std::abs(SunDetailSlope(.6f, .5f) - .1f) < 1e-6f,
                "detail shadows use the local tangent and preserve lip clearance");

    ok &= check(atlas.size() == size_t(2048) * 1024 * 2, "packed atlas dimensions");
    ok &=
        check(OcclusionLevelX(2) == 0 && OcclusionLevelX(3) == 1024 && OcclusionLevelX(4) == 1536 &&
                  OcclusionLevelX(6) == 1920 && OcclusionLevelX(12) == 2046,
              "packed level offsets");
    // Two adjacent source H-tiles. A 2x2 parent covering their shared
    // boundary MUST preserve a peak from either side, never average it.
    std::vector<uint8_t> left(1024u * 1024u * 4u, 0);
    std::vector<uint8_t> right(left.size(), 0);
    // Last 4x4 of tile 0: tile-local (1020..1023, 0..3).
    size_t leftPeak = (size_t(2) * 1024 + 1023) * 4;
    left[leftPeak] = 0x12;
    left[leftPeak + 1] = 0x34;
    // First 4x4 of tile 1, larger peak.
    size_t rightPeak = (size_t(3) * 1024 + 1) * 4;
    right[rightPeak] = 0xFE;
    right[rightPeak + 1] = 0xDC;
    // Attribute channels are intentionally irrelevant to max-height.
    right[rightPeak + 2] = 255;
    right[rightPeak + 3] = 200;
    AccumulateOcclusionTile(atlas, left, 0, 0);
    AccumulateOcclusionTile(atlas, right, 1, 0);
    ok &= check(GetOcclusionSample(atlas, 255, 0) == 0x1234, "left tile peak retained");
    ok &= check(GetOcclusionSample(atlas, 256, 0) == 0xFEDC, "right tile peak retained");
    FinishOcclusionAtlas(atlas);
    ok &= check(GetOcclusionSample(atlas, OcclusionLevelX(3) + 127, 0) == 0x1234,
                "left L3 max retained");
    ok &= check(GetOcclusionSample(atlas, OcclusionLevelX(3) + 128, 0) == 0xFEDC,
                "right L3 max retained");
    ok &= check(GetOcclusionSample(atlas, OcclusionLevelX(12), 0) == 0xFEDC,
                "root max includes both tiles");

    // General parent invariant: the encoded parent is >= all four
    // children, across every level and every valid cell.
    for (uint32_t lvl = 3; lvl <= kOcclusionLastLevel; ++lvl) {
        const uint32_t dim = 4096u >> lvl;
        const uint32_t parentX = OcclusionLevelX(lvl);
        const uint32_t childX = OcclusionLevelX(lvl - 1);
        for (uint32_t z = 0; z < dim; ++z)
            for (uint32_t x = 0; x < dim; ++x) {
                uint16_t parent = GetOcclusionSample(atlas, parentX + x, z);
                for (uint32_t dz = 0; dz < 2; ++dz)
                    for (uint32_t dx = 0; dx < 2; ++dx)
                        if (parent < GetOcclusionSample(atlas, childX + 2 * x + dx, 2 * z + dz))
                            ok = false;
            }
    }
    ok &= check(ok, "max hierarchy never underestimates children");
    // TerrainSegmentMax gathers one 2x2 quad even for a point, a row
    // or a column. Check all packed level edges against the old four
    // Load coordinates. A neighbour can belong to a taller, coarser
    // level. It must not leak into a one-cell footprint.
    for (uint32_t level = kOcclusionFirstLevel; level <= kOcclusionLastLevel; ++level) {
        const uint32_t dim = 4096u >> level;
        const uint32_t offset = OcclusionLevelX(level);
        const uint32_t last = dim - 1;
        const uint32_t penultimate = last ? last - 1 : 0;
        for (uint32_t x : {0u, penultimate, last}) {
            for (uint32_t y : {0u, penultimate, last}) {
                const uint32_t px = offset + x;
                const uint32_t py = y;
                const uint32_t nx = std::min(px + 1, kOcclusionAtlasWidth - 1);
                const uint32_t ny = std::min(py + 1, kOcclusionAtlasHeight - 1);
                // Give each lane a unique turn as the maximum.
                for (uint32_t peak = 0; peak < 4; ++peak) {
                    for (uint32_t lane = 0; lane < 4; ++lane)
                        SetOcclusionSample(atlas,
                                           (lane & 1) ? nx : px,
                                           (lane & 2) ? ny : py,
                                           lane == peak ? 65535 : 0);
                    const auto h = [&](uint32_t u, uint32_t v) {
                        return GetOcclusionSample(atlas, u, v);
                    };
                    // GatherRed returns (p.x,q.y), q, (q.x,p.y), p for a full quad.
                    const auto r = h(px, ny), g = h(nx, ny), b = h(nx, py), a = h(px, py);
                    for (uint32_t qx : {px, std::min(nx, offset + last)}) {
                        for (uint32_t qy : {py, std::min(ny, last)}) {
                            const auto top = qx > px ? std::max(a, b) : a;
                            const auto bottom = qx > px ? std::max(r, g) : r;
                            const auto gathered = qy > py ? std::max(top, bottom) : top;
                            const auto reference =
                                std::max({h(px, py), h(qx, py), h(px, qy), h(qx, qy)});
                            ok &= check(gathered == reference, "packed height gather footprint");
                        }
                    }
                }
            }
        }
    }
    return ok ? 0 : 1;
}
