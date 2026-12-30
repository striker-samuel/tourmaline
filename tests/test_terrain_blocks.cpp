// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// TerrainBlocksTests: G-block bake (counts, winding, skirts, AABB, color).
// CPU block baking and per-view render selection.

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <glm/gtc/matrix_transform.hpp>
#include <iostream>
#include <type_traits>
#include <vector>

#include <Engine/Renderer/ray_ground_bake.h>
#include <Engine/Rendergraph/terrain.h>
#include <Engine/Rendergraph/terrain_blocks.h>
#include <Engine/Rendergraph/terrain_fog_shadow.h>
#include <Engine/Rendergraph/terrain_quadtree.h>
#include <Engine/Rendergraph/terrain_relief.h>
#include <Engine/Rendergraph/terrain_rivers.h>
#include <Engine/Rendergraph/terrain_surfaces.h>
#include <Engine/Rendergraph/volumetric.h>

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const char* name) {
    if (++g_checks, cond)
        std::cout << "PASS " << name << "\n";
    else {
        ++g_failures;
        std::cout << "FAIL " << name << "\n";
    }
}

bool Near(float a, float b, float eps = 1e-3f) {
    return std::fabs(a - b) <= eps;
}

// 16 H-tiles of res*res constant height + 16x16 S-tiles of res*res.
smvk::terrain::TerrainHField FlatField(uint32_t hRes, float h01) {
    using namespace smvk::terrain;
    TerrainHField f;
    f.meta.baseY = -40.0f;
    f.meta.range = 420.0f;
    f.meta.worldSize = 4096.0f;
    f.meta.originX = -2048.0f;
    f.meta.originZ = -2048.0f;
    f.meta.hTileSize = 1024.0f;
    f.meta.hRes = hRes;
    f.tiles.resize(16);
    uint8_t r = 0, g = 0;
    EncodeRG16(h01, r, g);
    for (auto& t : f.tiles) {
        t.assign(size_t(hRes) * hRes * 4, 0);
        for (size_t i = 0; i < size_t(hRes) * hRes; ++i) {
            t[i * 4] = r;
            t[i * 4 + 1] = g;
        }
    }
    return f;
}

smvk::terrain::MaskSet CheckerMasks() {
    using namespace smvk::terrain;
    static std::vector<std::vector<uint8_t>> tiles;
    if (tiles.empty()) {
        tiles.resize(256);
        for (uint32_t tz = 0; tz < 16; ++tz)
            for (uint32_t tx = 0; tx < 16; ++tx) {
                auto& t = tiles[tz * 16 + tx];
                t.resize(8 * 8 * 4, 0);
                for (uint32_t py = 0; py < 8; ++py)
                    for (uint32_t px = 0; px < 8; ++px) {
                        // World-continuous 32m checker in R (8px per
                        // 256m mask tile -> 32m texels).
                        const float wxm = float(tx * 256 + px * 32);
                        const float wym = float(tz * 256 + py * 32);
                        const uint8_t v =
                            ((uint32_t(wxm / 32) + uint32_t(wym / 32)) % 2 == 0) ? 255 : 0;
                        const size_t o = (size_t(py) * 8 + px) * 4;
                        t[o] = v;
                        t[o + 3] = 255;
                    }
            }
    }
    MaskSet m;
    m.tiles = &tiles;
    m.tilesPerAxis = 16;
    m.res = 8;
    return m;
}

// Model cooker input one tile at a time and compare every byte with
// independent CPU terrain sampling, including extent clamps and seams.
bool RayGroundAgreement(bool packed) {
    namespace t = smvk::terrain;
    using namespace tour::worldchannels;
    using namespace tour::ray_hulls;
    t::TerrainHField field;
    auto& m = field.meta;
    m.worldSize = 3072.f;
    m.originX = -237.5f;
    m.originZ = 875.f;
    m.gBlock = 512.f;
    m.hTileSize = 1024.f;
    m.heightR16 = packed;
    if (packed) {
        m.resolution.world = Resolution::Quarter;
        m.resolution.overrides[size_t(Surface::Coverage)] = Resolution::Half;
        m.resolution.overrides[size_t(Surface::Density)] = Resolution::Full;
    }
    m.hRes = m.resolution.Cells(Surface::Height, 1024);
    GroundBake samples(m);
    // Focus across a height tile seam and the world edge. Repeated pins,
    // input order and off-world positions must not change the result.
    const GroundFocus site{m.originX + 1024, m.originZ + 2048, 24};
    const GroundFocus edge{m.originX, m.originZ + 113, 12};
    const GroundFocus outside{m.originX - 2, m.originZ + 800, 15};
    const std::array pins{site, edge};
    const std::array shuffled{outside, edge, site, edge};
    GroundBake focus(m, pins), repeat(m, shuffled);
    std::vector<uint8_t> result;
    if (samples.Finish(result) || samples.Height(0, 0, {}))
        return false;
    const auto nh = field.tilesPerAxis(), ns = t::BlocksPerAxis(m);
    field.tiles.resize(nh * nh);
    for (unsigned z = 0; z < nh; ++z)
        for (unsigned x = 0; x < nh; ++x) {
            auto& tile = field.tiles[z * nh + x];
            tile.resize(m.HeightBytes());
            for (size_t i = 0; i < tile.size(); ++i)
                tile[i] = uint8_t(i * 123u + (i >> 11) + 71 * x + 47 * z);
            if (!samples.Height(x, z, tile) || !focus.Height(x, z, tile) ||
                !repeat.Height(x, z, tile))
                return false;
        }
    std::vector<std::vector<uint8_t>> masks(ns * ns);
    for (unsigned z = 0; z < ns; ++z)
        for (unsigned x = 0; x < ns; ++x) {
            auto& tile = masks[z * ns + x];
            tile.resize(m.resolution.MaskBytes(t::kMaskTileRes));
            for (size_t i = 0; i < tile.size(); ++i)
                tile[i] = uint8_t((i * 97u) ^ (i >> 8) ^ (53 * x + 91 * z));
            // Guarantee all three palette rows and a hole at cell centres.
            // A periodic byte pattern alone can alias the quarter-res plane.
            constexpr unsigned step = t::kMaskTileRes / t::kBlockLods[2];
            for (unsigned k = 0; k < 4; ++k) {
                const auto o =
                    m.resolution.MaskOffsets(step / 2 + k * step, step / 2, t::kMaskTileRes);
                tile[o[0]] = k == 1 ? 255 : 0;
                tile[o[2]] = k == 2 ? 255 : 0;
                tile[o[3]] = k == 3 ? 0 : 255;
            }
            if (!samples.Mask(x, z, tile) || !focus.Mask(x, z, tile) || !repeat.Mask(x, z, tile))
                return false;
        }
    const t::MaskSet grid{&masks, ns, t::kMaskTileRes, {}};
    const auto cell = [&](float x, float z) {
        const auto v = t::SampleMaskRGBA(grid, m, m.worldSize, x, z);
        const auto w = WorldPalette::Weights(v.r, v.b);
        return v.a < .5f ? -1 : w.x >= std::max(w.y, w.z) ? 0 : (w.y >= w.z ? 1 : 2);
    };
    Asset ref;
    std::vector<unsigned> slots;
    const unsigned n = ns * t::kBlockLods[2];
    std::vector<uint8_t> expected;
    if (!samples.Finish(result) ||
        !Ground(
            ref,
            slots,
            m.originX,
            m.originZ,
            m.worldSize,
            n,
            [&](float x, float z) { return t::SampleHeight(field, x, z); },
            cell) ||
        slots.size() != 3 || ref.indices.size() >= 6 * n * n ||
        !WriteGround(ref, slots, n, expected))
        return false;
    if (result != expected || samples.Finish(result, true) || samples.Mask(0, 0, masks[0]))
        return false;
    std::vector<uint8_t> a, b;
    GroundView view;
    if (!focus.Finish(a) || !repeat.Finish(b) || a != b || !ReadGround(a, view) ||
        view.header.quads != n || view.positions.size() != ref.vertices.size() * sizeof(Point))
        return false;
    std::vector<Point> vertices(ref.vertices.size());
    std::memcpy(vertices.data(), view.positions.data(), view.positions.size());
    const float pitch = m.worldSize / n;
    if (vertices.front().x != m.originX || vertices.front().z != m.originZ ||
        vertices.back().x != m.originX + m.worldSize ||
        vertices.back().z != m.originZ + m.worldSize)
        return false;
    std::array<std::vector<uint32_t>, 3> groups;
    bool refined = false;
    for (unsigned j = 0; j <= n; ++j)
        for (unsigned i = 0; i <= n; ++i) {
            const unsigned v = j * (n + 1) + i;
            const auto& p = vertices[v];
            if (!Near(p.y, t::SampleHeight(field, p.x, p.z)))
                return false;
            if (i == n || j == n)
                continue;
            const auto& q = vertices[v + n + 2];
            if (q.x <= p.x || q.z <= p.z || std::max(q.x - p.x, q.z - p.z) > pitch * 2.001f)
                return false;
            if (p.x <= site.x && site.x < q.x && p.z <= site.z && site.z < q.z)
                refined = std::max(q.x - p.x, q.z - p.z) < pitch * .6f;
            const int slot = cell(.5f * (p.x + q.x), .5f * (p.z + q.z));
            if (slot >= 0)
                groups[slot].push_back(v);
        }
    size_t cursor = 0;
    for (unsigned k = 0; k < groups.size(); ++k) {
        if (view.header.counts[k] != groups[k].size() * 6)
            return false;
        for (auto v : groups[k]) {
            uint32_t first;
            std::memcpy(&first, view.indices.data() + cursor, sizeof(first));
            if (v != first)
                return false;
            cursor += 6 * sizeof(first);
        }
    }
    return refined;
}
} // namespace

int main() {
    Check(RayGroundAgreement(false), "terrain.ray-ground-rgba-seams");
    Check(RayGroundAgreement(true), "terrain.ray-ground-r16-mixed-resolution");
    {
        using tour::terrain_rivers::Decode;
        std::vector<uint8_t> data{'T', 'R', 'V', '1'};
        auto append = [&](const auto& value) {
            const auto* p = reinterpret_cast<const uint8_t*>(&value);
            data.insert(data.end(), p, p + sizeof(value));
        };
        tour::WaterSettings water;
        Check(!Decode(data, water), "river.reject-empty");
        append(uint32_t{3});
        append(1.5f);
        append(0.25f);
        append(tour::RiverPoint{0, 3, 0, 10});
        append(tour::RiverPoint{4, 2, 0, 12});
        append(tour::RiverPoint{4, 1, 3, 8});
        Check(Decode(data, water) && water.Rivers().size() == 2 &&
                  Near(water.Rivers()[1].end.distance, 7) && Near(water.Rivers()[0].speed, 1.5f) &&
                  Near(water.Rivers()[1].foam, 0.25f),
              "river.chain");
        {
            using namespace tour::terrain_rivers;
            using tour::terrain_lod::ShoreSpray;
            Check(sizeof(ShoreSpray) == 80 && offsetof(ShoreSpray, contours) == 0 &&
                      offsetof(ShoreSpray, roots) == 8 && offsetof(ShoreSpray, layers) == 16 &&
                      offsetof(ShoreSpray, blocks) == 36 && offsetof(ShoreSpray, atlas) == 40 &&
                      offsetof(ShoreSpray, invWorld) == 56 && offsetof(ShoreSpray, snowLine) == 68,
                  "shore.spray-flight-layout");
            const ShoreSpray spray{};
            Check(spray.contours == 0 && spray.layers == 0 && spray.layerCount == 0 &&
                      spray.riverAtlas == UINT32_MAX && sizeof(tour::SurfaceLayer) == 64,
                  "shore.spray-unbound-and-layer-stride");
            std::vector<uint32_t> indices{7};
            AppendShoreIndices(indices);
            Check(indices.size() == ShoreIndexCount + 1 && indices.front() == 7,
                  "shore.grid-append");
            // Consecutive rows must span the same two endpoint columns
            // without skipping any edge. Check both triangles per cell.
            constexpr uint32_t stride = ShoreAlong + 1;
            bool valid = indices.size() == ShoreIndexCount + 1;
            for (size_t i = 1; valid && i + 5 < indices.size(); i += 6) {
                const auto cell = static_cast<uint32_t>((i - 1) / 6);
                const auto a = cell + cell / ShoreAlong;
                const uint32_t b = a + stride;
                valid = indices[i] == a && indices[i + 1] == a + 1 && indices[i + 2] == b &&
                        indices[i + 3] == b && indices[i + 4] == a + 1 && indices[i + 5] == b + 1;
            }
            Check(valid && indices.back() == stride * (ShoreAcross + 1) - 1, "shore.grid-coverage");
        }
        {
            using namespace tour::terrain_rivers;
            std::vector<uint32_t> indices{7};
            AppendRapidIndices(indices);
            Check(indices.size() == RapidIndexCount + 1 && indices.front() == 7,
                  "river.grid-append");
            // Integer coordinates test both the winding and the shared
            // line exactly. Every unit edge on the two ends is present.
            constexpr int stride = RapidAcross + 1;
            bool valid = true;
            std::vector<int> ends(2 * RapidAcross);
            std::vector<int> visits(stride * (RapidAlong + 1));
            for (size_t i = 1; i + 2 < indices.size(); i += 3) {
                int x[3], y[3], lo = 1, hi = -1;
                for (int k = 0; k < 3; ++k) {
                    const auto id = indices[i + k];
                    if (id < visits.size())
                        ++visits[id];
                    else
                        valid = false;
                    x[k] = int(id % stride);
                    y[k] = int(id / stride);
                    const int side =
                        x[k] * int(RapidAlong) + (y[k] - int(RapidAlong)) * int(RapidAcross);
                    lo = std::min(side, lo);
                    hi = std::max(side, hi);
                }
                valid &= lo >= 0 || hi <= 0;
                valid &= (x[1] - x[0]) * (y[2] - y[0]) - (y[1] - y[0]) * (x[2] - x[0]) == -1;
                for (int k = 0; k < 3; ++k) {
                    const int next = (k + 1) % 3;
                    if (y[k] == y[next] && (y[k] == 0 || y[k] == int(RapidAlong))) {
                        valid &= std::abs(x[k] - x[next]) == 1;
                        if (x[k] != x[next])
                            ++ends[(y[k] ? RapidAcross : 0) + std::min(x[k], x[next])];
                    }
                }
            }
            Check(valid && *std::min_element(visits.begin(), visits.end()) > 0,
                  "river.grid-diagonal-and-winding");
            Check(std::all_of(ends.begin(), ends.end(), [](int n) { return n == 1; }),
                  "river.grid-seams");
        }
        auto wide = water.Rivers().front();
        wide.end.acrossZ = 305.f;
        using tour::terrain_rivers::NearRapid;
        Check(NearRapid(wide, 4.f, 3.f, 300.f) && !NearRapid(wide, 4.f, 500.f, 300.f) &&
                  !NearRapid(wide, -700.f, 1.f, 0.f),
              "river.rapid-miter-and-distance");
        wide.start.grade = wide.end.grade = 0.f;
        Check(!NearRapid(wide, 0.f, 3.f, 0.f), "river.no-flat-subdivision");
        wide.end.grade = .17f;
        Check(NearRapid(wide, 0.f, 3.f, 0.f), "river.shared-falling-edge");
        {
            tour::terrain_rivers::LakeReceiver mirror;
            const auto visible = [](float, float, float, float) { return true; };
            const auto hidden = [](float, float, float, float) { return false; };
            mirror.Consider(wide, 4.f, 4.f, 0.f, visible);
            Check(!mirror.weight, "river.no-sloping-mirror");
            wide.end.grade = 0.f;
            wide.end.y = wide.start.y;
            mirror.Consider(wide, 4.f, 4.f, 300.f, hidden);
            mirror.Consider(wide, 4.f, 1.f, 300.f, visible);
            mirror.Consider(wide, 4.f, 4.f, 950.f, visible);
            Check(!mirror.weight, "river.no-hidden-underwater-or-remote-mirror");
            mirror.Consider(wide, 4.f, 250.f, 300.f, visible);
            Check(mirror.weight > 0.f && mirror.weight < 1.f, "river.mirror-range-fade");
            mirror.Consider(wide, 4.f, 4.f, 300.f, visible);
            Check(mirror.weight == 1.f && mirror.level == 3.f, "river.mirror-miter");
            wide.start.y = wide.end.y = 2.f;
            mirror.Consider(wide, 4.f, 300.f, 300.f, visible);
            Check(mirror.level == 3.f, "river.keep-nearest-mirror");
            wide.end.acrossZ = 20.f;
            mirror = {};
            mirror.Consider(wide, 4.f, 4.f, 0.f, visible);
            Check(!mirror.weight, "river.no-narrow-mirror");
        }
        tour::WaterSettings overrides;
        overrides.plane = tour::WaterPlane::Lake;
        overrides.riversEnabled = false;
        overrides.SetRiversFrom(water);
        Check(overrides.Rivers().size() == 2 && !overrides.riversEnabled &&
                  overrides.plane == tour::WaterPlane::Lake,
              "river.keep-settings");
        auto one = data;
        data.insert(data.end(), one.begin() + 4, one.end());
        Check(Decode(data, water) && water.Rivers().size() == 4 &&
                  Near(water.Rivers()[2].start.distance, 0),
              "river.independent-chains");
        data.pop_back();
        Check(!Decode(data, water) && water.Rivers().size() == 4 &&
                  water.RiverUploads().size() == 4,
              "river.truncated-atomic");
        one[4] = 0xff;
        Check(!Decode(one, water), "river.reject-count");
        one[4] = 3;
        one[0] = 0;
        Check(!Decode(one, water), "river.reject-magic");
    }
    {
        // A rapid widens as it reaches a level pool. Decode the transfer
        // word like terrain_river.hlsli at both sides of each section.
        std::array<tour::RiverPoint, 7> points{{{0, 42, 0, 320},
                                                {20, 37, 0, 324},
                                                {40, 32, 0, 332},
                                                {60, 29, 0, 346},
                                                {80, 28, 0, 362},
                                                {100, 28, 0, 380},
                                                {120, 28, 0, 400}}};
        const auto weights = [](uint32_t word) { return (word >> 31) ? word & 4095u : 0u; };
        constexpr float speed = 3.4f, foam = .57f;
        tour::WaterSettings inlet;
        const bool ok = inlet.AddRiver(points, speed, foam);
        const auto rows = inlet.RiverUploads();
        Check(ok && rows.size() == 6, "river.inlet-upload-count");
        if (ok && rows.size() == 6) {
            bool seams = true, controls = true;
            for (size_t i = 0; i < rows.size(); ++i) {
                const auto word = rows[i].foamAndInlet;
                const float f = std::bit_cast<float>((word >> 31) ? word & 0x7ffff000u : word);
                controls &= rows[i].speed == speed && Near(f, foam, .0003f) &&
                            inlet.Rivers()[i].foam == foam && (weights(word) || f == foam);
                if (i)
                    seams &= (weights(rows[i - 1].foamAndInlet) >> 6) == (weights(word) & 63u);
            }
            Check(controls && seams, "river.inlet-shared-weights-and-controls");
            Check((weights(rows[3].foamAndInlet) >> 6) == 63u && !weights(rows[0].foamAndInlet) &&
                      !weights(rows.back().foamAndInlet),
                  "river.inlet-active-only-at-runout");
            tour::WaterSettings copy;
            copy.SetRiversFrom(inlet);
            Check(copy.RiverUploads().size() == rows.size() &&
                      copy.RiverUploads()[3].foamAndInlet == rows[3].foamAndInlet,
                  "river.inlet-copy");
            copy.ClearRivers();
            Check(copy.RiverUploads().empty() && copy.Rivers().empty(), "river.inlet-clear");
        }
        tour::WaterSettings quiet;
        bool accepted = quiet.AddRiver(points, 0, foam) && quiet.AddRiver(points, speed, 0);
        for (auto& point : points)
            point.width = 360;
        accepted &= quiet.AddRiver(points, speed, foam);
        for (auto& point : points)
            point.y = 28;
        accepted &= quiet.AddRiver(points, speed, foam);
        Check(accepted && quiet.RiverUploads().size() == 24 &&
                  std::none_of(quiet.RiverUploads().begin(),
                               quiet.RiverUploads().end(),
                               [&](const auto& row) { return weights(row.foamAndInlet) != 0; }),
              "river.inlet-no-still-flat-unfoamed-or-constant-width");
    }
    {
        using tour::terrain_lod::MarkMaskEdit;
        std::array<uint64_t, 9> changed{};
        MarkMaskEdit(changed, 3, 4, 1);
        Check(changed == std::array<uint64_t, 9>{1, 1, 0, 1, 1, 0, 0, 0, 0}, "paint.shared-edges");
        MarkMaskEdit(changed, 3, 6, 2);
        MarkMaskEdit(changed, 3, 0, 3);
        MarkMaskEdit(changed, 3, 9, 4);
        Check(changed == std::array<uint64_t, 9>{3, 1, 0, 2, 1, 0, 2, 0, 0}, "paint.no-row-wrap");
    }
    {
        namespace tr = tour::terrain_relief;
        static_assert(tr::Count == 4 && tr::Size == 512 && tr::Levels == 10);
        for (unsigned k = 0; k < tr::Count; ++k) {
            const auto kind = tr::Material(k);
            const auto pixels = tr::Bake(kind);
            Check(pixels.size() == (4 * tr::Size * tr::Size - 1) / 3, "relief.complete-mips");
            if (pixels.size() < tr::Size * tr::Size)
                continue;
            const auto sample = [&](int x, int y) {
                return tr::Evaluate(kind, (x + .5f) / tr::Size, (y + .5f) / tr::Size);
            };
            bool tiled = true, normals = true;
            const float scale = 0.5f * tr::Size * tr::Relief[k] / tr::Period[k];
            for (int i = 0; i < int(tr::Size); ++i) {
                // Both sides of the wrap. Derivatives must use the opposite
                // border texel, including at the four corners.
                for (int j : {0, int(tr::Size) - 1}) {
                    for (int swap = 0; swap < 2; ++swap) {
                        const int x = swap ? i : j, y = swap ? j : i;
                        const auto a = sample(x, y);
                        const auto b = sample(x + int(tr::Size), y - int(tr::Size));
                        tiled &=
                            Near(a.height, b.height, .0005f) && Near(a.pigment, b.pigment, .0005f);
                        const float dx =
                            (sample(x - 1, y).height - sample(x + 1, y).height) * scale;
                        const float dy =
                            (sample(x, y - 1).height - sample(x, y + 1).height) * scale;
                        const float inv = 0.5f / std::sqrt(1.f + dx * dx + dy * dy);
                        auto p = pixels[y * tr::Size + x];
                        normals &= std::abs(int(p.x) - tr::Byte(.5f + inv * dx)) <= 1 &&
                                   std::abs(int(p.y) - tr::Byte(.5f + inv * dy)) <= 1;
                    }
                }
            }
            Check(tiled, "relief.periodic-height-pigment");
            Check(normals, "relief.wrapped-normal");
            const auto [low, high] =
                std::minmax_element(pixels.begin(),
                                    pixels.begin() + tr::Size * tr::Size,
                                    [](tr::Texel a, tr::Texel b) { return a.height < b.height; });
            Check(high->height - low->height > 90, "relief.height-range");
            Check(std::abs(int(pixels.back().x) - 128) < 8 &&
                      std::abs(int(pixels.back().y) - 128) < 8,
                  "relief.coarsest-normal");
        }
    }
    {
        using namespace tour::terrain_lod;
        const float width = 1000.f / Cells;
        Check(Near(width / (Quads * Quads), 0.48828125f), "relief.near-spacing");
        Check(RefinementRadius(width) == 42.f && RefinementRadius(2.f) < 1.f,
              "relief.bounded-subdivision");
        Refinements refined;
        Check(refined.Instances(65) == 65 && refined.parents[0] == UINT32_MAX,
              "relief.no-refinement");
        // Four refined leaves meeting at the corner of four different roots.
        Check(refined.Add(0, 7, 7) && refined.Boundary(0) == 15 && refined.Add(1, 8, 7) &&
                  refined.Boundary(0) == 13 && refined.Boundary(1) == 14 && refined.Add(63, 7, 8) &&
                  refined.Add(64, 8, 8) && !refined.Add(65, 9, 8) && refined.Boundary(0) == 5 &&
                  refined.Boundary(1) == 6 && refined.Boundary(2) == 9 && refined.Boundary(3) == 10,
              "relief.four-parent-limit");
        std::vector<uint32_t> ids;
        refined.DrawRanges(65, [&](uint32_t base, uint32_t count) {
            for (uint32_t i = 0; i < count; ++i)
                ids.push_back(base + i);
        });
        bool valid = ids.size() == refined.Instances(65) && ids.size() == 1085;
        size_t cursor = 0;
        for (unsigned parent = 0; valid && parent < 65; ++parent) {
            if (parent >= 2 && parent < 63) {
                valid &= ids[cursor++] == parent;
                continue;
            }
            for (unsigned cell = 0; cell < 256; ++cell) {
                const auto id = ids[cursor++];
                valid &= (id & Refinements::Tag) && ((id ^ Refinements::Tag) >> 8) == parent &&
                         (id & 255u) == cell;
            }
        }
        Check(valid, "relief.direct-instance-order-and-cell-ids");
        Check(RefinementRadius(width, 0.f) == 0.f && RefinementRadius(width, 12.f) == 12.f &&
                  Near(RefinementRadius(10.f, 42.f), 4.f),
              "relief.live-radius-respects-leaf-bound");
        const auto rootSpan = [](float budget) {
            Tree root;
            root.Select([&](unsigned, unsigned, unsigned span) {
                return BudgetedError(float(span), budget);
            });
            return root.sizes[0];
        };
        Check(rootSpan(2.f) == 2 && rootSpan(4.f) == 4 && rootSpan(8.f) == 8,
              "lod.pixel-budget-controls-subdivision");

        // A camera at a quadrant edge with a culled neighbour. The coarse
        // heightfield alone has zero projected error. Balance must preserve
        // the local split, even where an adjacent slope is far away in Y.
        Tree tree{};
        tree.block = 4;
        int lookup[9];
        std::fill_n(lookup, 9, Forest::Culled);
        lookup[4] = 0;
        Forest forest{3, std::span<Tree>(&tree, 1), lookup};
        const auto select = [&](unsigned x, unsigned z, unsigned span) {
            float dx = std::clamp(552.f, x * width, (x + span) * width) - 552.f;
            float dz = std::clamp(270.f, z * width, (z + span) * width) - 270.f;
            float horizontal = std::sqrt(dx * dx + dz * dz);
            return RefinementPixels(
                width, span, RefinementRadius(width), x < 4 ? 800.f : horizontal, horizontal);
        };
        tree.Select(select);
        forest.Balance();
        Check(tree.sizes[2 * Cells + 4] == 1, "relief.culled-neighbour");
        lookup[5] = -1;
        forest.Balance();
        Check(tree.sizes[2 * Cells + 4] == 4, "relief.visible-neighbour-waits-for-upload");
        // A camera cut near the middle of a kilometre root. The first
        // four 129-wide pages are still pending. Missing neighbours must
        // not collapse the camera triangle to a 31.25 m grid.
        const auto cutSpan = [&](float reach) {
            Tree roots[9]{};
            unsigned n = 0;
            for (int i = 0; i < 9; ++i) {
                const float x = 436.58f - (i % 3 - 1) * 1000.f;
                const float z = 427.89f - (i / 3 - 1) * 1000.f;
                auto dist = [&](float u, float v, float w) {
                    const float dx = std::clamp(x, u, u + w) - x;
                    const float dz = std::clamp(z, v, v + w) - z;
                    return std::sqrt(dx * dx + dz * dz);
                };
                if (dist(0.f, 0.f, 1000.f) >= reach) {
                    lookup[i] = -1;
                    continue;
                }
                lookup[i] = int(n);
                auto& root = roots[n++];
                root.block = unsigned(i);
                root.Select([&](unsigned u, unsigned v, unsigned span) {
                    return AtlasPatchPixels(width, span, dist(u * width, v * width, span * width));
                });
            }
            Forest cold{3, std::span<Tree>(roots, n), lookup};
            cold.Balance();
            return roots[lookup[4]].sizes[3 * Cells + 3];
        };
        Check(cutSpan(3.f * width + 42.f) == 4 &&
                  cutSpan(AtlasPatchReach(width, RefinementRadius(width))) == 1,
              "relief.streamed-cut-retains-camera-triangle");
        Check(RefinementPixels(width, 2, 0.f, 1.f, 1.f) == 0.f, "relief.disabled");
    }
    {
        using tour::NeedsAtmosphereComposite;
        tour::CloudLayerParams clouds{};
        Check(!NeedsAtmosphereComposite(0, 0, clouds), "atmosphere.empty");
        Check(NeedsAtmosphereComposite(.5f, 0, clouds), "atmosphere.aerial-only");
        Check(NeedsAtmosphereComposite(0, 1, clouds), "atmosphere.heat-only");
        clouds.uvScale = 1.f / 40000.f;
        clouds.coverage = 3;
        Check(!NeedsAtmosphereComposite(0, 0, clouds), "clouds.missing-volume");
        clouds.shape = 0;
        Check(NeedsAtmosphereComposite(0, 0, clouds), "clouds.visible-without-fog");
        clouds.clampSampler = UINT32_MAX;
        Check(!clouds.Active(), "clouds.missing-sampler");
    }
    {
        using tour::FogUsesSunAndSkyOnly;
        using tour::LightReachesFog;
        Check(!LightReachesFog({6000, 0, 0}, 80, 2050), "fog.remote-light");
        Check(LightReachesFog({0, -2130, 0}, 80, 2050), "fog.touching-range");
        Check(LightReachesFog({0, 0, 3}, 2, 0), "fog.minimum-ray-length");
        Check(LightReachesFog({6000, 0, 0}, 0, 2050) && LightReachesFog({6000, 0, 0}, -1, 2050),
              "fog.unlimited-range");
        Check(FogUsesSunAndSkyOnly(0, false, 0) && !FogUsesSunAndSkyOnly(1, false, 0) &&
                  !FogUsesSunAndSkyOnly(0, true, 0) && !FogUsesSunAndSkyOnly(0, false, 1),
              "fog.sun-sky-only");
        using tour::FogIntegration;
        using tour::FogSupportsCompactStack;
        using tour::SelectFogIntegration;
        Check(FogSupportsCompactStack(2, 6, false, 6, 7) &&
                  FogSupportsCompactStack(1, 4, false, 6, 7) &&
                  !FogSupportsCompactStack(3, 6, false, 6, 7) &&
                  !FogSupportsCompactStack(1, 7, false, 6, 7) &&
                  !FogSupportsCompactStack(2, 6, true, 6, 7) &&
                  FogSupportsCompactStack(0, 0, false, 0, 0) &&
                  FogSupportsCompactStack(2, 6, false, 9, 5) &&
                  !FogSupportsCompactStack(2, 6, false, 10, 5) &&
                  !FogSupportsCompactStack(2, 6, false, 6, 3),
              "fog.compact-stack-capacity");
        Check(SelectFogIntegration(1, true, 18, true) == FogIntegration::Compact &&
                  SelectFogIntegration(1, false, 0, true) == FogIntegration::Compact &&
                  SelectFogIntegration(0, true, 0, true) == FogIntegration::Compact &&
                  SelectFogIntegration(0, false, 18, true) == FogIntegration::SunSkyLights &&
                  SelectFogIntegration(0, false, 0, true) == FogIntegration::SunSky &&
                  SelectFogIntegration(2, true, 18, true) == FogIntegration::Full &&
                  SelectFogIntegration(UINT32_MAX, false, 0, true) == FogIntegration::Full,
              "fog.compact-preserves-density-volumes-and-analytic-paths");
        Check(SelectFogIntegration(0, false, 0) == FogIntegration::SunSky &&
                  SelectFogIntegration(0, false, 18) == FogIntegration::SunSkyLights,
              "fog.analytic-keeps-local-lights");
        Check(SelectFogIntegration(1, false, 0) == FogIntegration::Full &&
                  SelectFogIntegration(1, false, 18) == FogIntegration::Full &&
                  SelectFogIntegration(0, true, 0) == FogIntegration::Full &&
                  SelectFogIntegration(0, true, 18) == FogIntegration::Full &&
                  SelectFogIntegration(UINT32_MAX, false, 0) == FogIntegration::Full,
              "fog.fields-volumes-or-unknown-require-full-march");
    }
    {
        const auto make = [](float x, float y, float z, float eye, int steps = 64) {
            return tour::MakeTerrainFogPush(
                5, 2, steps, -20000, -20000, 40000, 800, 4096, eye, 0, 2050, x, y, z);
        };
        const auto limited = tour::MakeTerrainFogPush(
            5, 2, 8, -20000, -20000, 40000, 800, 4096, 0, 0, 2050, 3, 5, 4, 0, 256);
        Check(limited.heightSlot == 5 && limited.steps == 8 && Near(limited.reach, 256.f),
              "fog.live-ray-budget");
        auto crowns = tour::MakeTerrainFogPush(
            5, 2, 32, -20000, -20000, 40000, 5120, 4096, -0.5f, -1000, 1450, 3, 5, 4, 1000);
        Check(crowns.firstX == -5 && crowns.firstZ == -5 && crowns.cellSize < crowns.pitch &&
                  crowns.cellSize * 254.f >= 1450,
              "fog.canopy-negative-tile-and-coverage");
        Check(crowns.SetTile(-5, -5, 0) && crowns.SetTile(-4, -5, 511) &&
                  crowns.SetTile(2, 2, 255) && crowns.slots[0] == 0x02000001u &&
                  crowns.slots[31] == 0x01000000u,
              "fog.canopy-packed-window");
        Check(!crowns.SetTile(3, 2, 0) && !crowns.SetTile(-6, 1, 0) &&
                  !crowns.SetTile(1, 1, 65535) && crowns.SetTile(-5, -5, 2) &&
                  crowns.slots[0] == 0x02000003u,
              "fog.canopy-replacement-and-bounds");
        const auto p = make(3, 5, 4, 0);
        Check(p.heightSlot == 5 && p.steps == 32 && Near(p.reach, 800.0f) && Near(p.dirX, 0.6f) &&
                  Near(p.dirZ, 0.8f) && Near(p.risePerMetre * 800, 1),
              "fog.normalized-sun-ray");
        Check(Near(make(3, 5, 4, 1).startX, p.startX) && p.startX < -2050 &&
                  p.startX + tour::TerrainFogSize * p.cellSize > 2050,
              "fog.stable-footprint");
        Check(make(0, 1, 0, 0).heightSlot == UINT32_MAX &&
                  make(1, -1, 0, 0).heightSlot == UINT32_MAX &&
                  make(1, 1, 0, 0, 0).heightSlot == UINT32_MAX &&
                  make(1, 1, 0, 25000).heightSlot == UINT32_MAX,
              "fog.inactive");
        Check(make(1, 0.01f, 0, 0).reach == 4096, "fog.low-sun-reach-cap");
    }
    using namespace smvk::terrain;

    {
        using Cache = tour::TerrainTileCache;
        int loads = 0;
        Cache cache(3, 4, 8, [&](size_t i) {
            ++loads;
            return Cache::Bytes(4, uint8_t(i));
        });
        auto held = cache.Read(0);
        cache.Read(1);
        cache.Read(0);
        cache.Read(2);
        auto hit = cache.Read(0);
        Check(cache.Capacity() == 2 && loads == 3 && held == hit, "pages.lru-hot");
        cache.Read(1);
        cache.Read(2);
        Check(held != cache.Read(0) && held->at(0) == 0, "pages.evicted-reader-pinned");
        bool rejected = false;
        try {
            Cache(1, 4, 4, [](size_t) { return Cache::Bytes(3); }).Read(0);
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        Check(rejected, "pages.bad-length");
        auto hf = FlatField(8, 0.3f);
        hf.tiles[1][0] = 235;
        auto paged = hf;
        paged.tiles.assign(16, {});
        paged.pages = std::make_shared<Cache>(16, 256, 256, [hf](size_t i) { return hf.tiles[i]; });
        auto masks = CheckerMasks();
        const auto* tiles = masks.tiles;
        auto streamed = masks;
        streamed.pages =
            std::make_shared<Cache>(256, 256, 256, [tiles](size_t i) { return tiles->at(i); });
        for (float x : {-2048.f, -1024.1f, -1024.f, -1023.9f, 2048.f}) {
            Check(Near(SampleHeight(hf, x, -1984), SampleHeight(paged, x, -1984)),
                  "pages.height-border");
            Check(SampleMaskBytes(masks, hf.meta, 4096, x, 0) ==
                      SampleMaskBytes(streamed, hf.meta, 4096, x, 0),
                  "pages.mask-border");
        }
    }

    {
        using namespace tour::terrain_lod;
        std::vector<Sample> samples(Side * Side);
        for (unsigned j = 0; j < Side; ++j)
            for (unsigned i = 0; i < Side; ++i)
                samples[j * Side + i].height = float(i + 2 * j);
        auto measure = [&] { return Measure(std::span<const Sample, Side * Side>{samples}); };
        Check(measure()[0].error == 0, "lod.planar");
        auto live = measure();
        const auto update = [&](unsigned x, unsigned z, float dy, uint32_t mask) {
            auto& cell = samples[z * Side + x];
            ChangedSamples dirty;
            dirty.update(cell, {cell.height + dy, mask}, x, z);
            Remeasure(live, std::span<const Sample, Side * Side>{samples}, dirty);
            const auto full = measure();
            for (size_t i = 0; i < live.size(); ++i)
                Check(live[i].lo == full[i].lo && live[i].hi == full[i].hi &&
                          live[i].error == full[i].error,
                      "lod.partial-equals-full");
            return !dirty.empty();
        };
        Check(!update(32, 32, 0, 0x7fffffffu), "lod.ignore-material-only-edits");
        Check(update(32, 32, 0, 0xffffffffu) && live[0].error == 1, "lod.hole-intersection");
        Check(update(32, 32, 0, 0) && !live[0].error, "lod.fill-hole");
        Check(update(64, 64, 17, 0) && update(64, 64, -17, 0), "lod.undo-shared-peak");
        Check(update(Side - 1, Side - 1, -12, 0) && update(Side - 1, Side - 1, 12, 0),
              "lod.corner");

        samples[Side + 1].height += 30;
        const auto m = measure();
        Check(m[0].error == 30 && m[Index(0, 0, 2)].error == 30 && m[Index(4, 4, 4)].error == 0,
              "lod.fine-peak");
        Tree trees[2]{};
        trees[1].block = 1;
        trees[0].Select([](auto, auto, auto) { return 12.f; });
        trees[1].Select([](auto, auto, auto) { return 0.f; });
        int lookup[4]{0, 1, -1, -1};
        Forest forest{2, trees, lookup};
        forest.Balance();
        bool balanced = true;
        unsigned area = 0, stitches = 0;
        trees[0].Leaves([&](unsigned x, unsigned z, unsigned s) {
            area += s * s;
            stitches |= forest.Edges(trees[0], x, z, s);
            for (unsigned i = 0; i < s; ++i)
                balanced &= forest.At(trees[0], int(x) - 1, z + i) <= 2 * s &&
                            forest.At(trees[0], x + s, z + i) <= 2 * s &&
                            forest.At(trees[0], x + i, int(z) - 1) <= 2 * s &&
                            forest.At(trees[0], x + i, z + s) <= 2 * s;
        });
        Check(balanced && area == 64 && (stitches & 10) == 10 && trees[0].sizes[0] == 1,
              "lod.balanced-missing-and-resident");
        trees[0].Select([](auto, auto, unsigned span) { return span == Cells ? 6.f : 0.f; });
        Check(trees[0].sizes[0] == 4 && Near(trees[0].morph[1], 0.5f), "lod.morph");
    }

    // A terrain ridge can hide the water mirror without removing water
    // geometry from the main or depth pass.
    {
        TerrainField terrain;
        terrain.waterLevel = 0.f;
        terrain.blocksPerAxis = 11;
        for (int j = -5; j <= 5; ++j)
            for (int i = -5; i <= 5; ++i) {
                const float y = j == -2 ? 110.f : j <= -4 ? -8.f : 2.f;
                terrain.blocks.push_back({{100 * i - 50.f, y, 100 * j - 50.f},
                                          {100 * i + 50.f, y + 7.f, 100 * j + 50.f}});
                terrain.blocks.back().solid = true;
            }
        const glm::vec3 eye(0.f, 20.f, 0.f);
        const auto vp = glm::perspective(glm::radians(50.f), 1.2f, .1f, 2000.f) *
                        glm::lookAt(eye, eye + glm::vec3(0, 0, -1), glm::vec3(0, 1, 0));
        tour::TerrainGeometry view;
        terrain.SelectBlocks(view, vp, eye, true);
        Check(view.waterBehindRidge && !view.wetBlocks.empty(), "mirror.dry-ridge");
        terrain.blocks[38].solid = false;
        terrain.SelectBlocks(view, vp, eye, true);
        Check(!view.waterBehindRidge, "mirror.root-coverage-hole");
        terrain.blocks[38].solid = true;
        terrain.SelectBlocks(view, vp, eye, true, -1, 1500.f);
        Check(!view.waterBehindRidge, "mirror.limited-draws");
        auto& root = terrain.blocks[60];
        root.min.y = -4.f;
        root.waterMin.fill(1.f);
        root.waterPad = 8.f;
        root.waterMin[14] = -4.f;
        terrain.SelectBlocks(view, vp, eye, true);
        Check(view.waterBehindRidge, "mirror.wet-corner-behind-eye");
        root.waterMin[2] = -4.f;
        terrain.SelectBlocks(view, vp, eye, true);
        Check(!view.waterBehindRidge, "mirror.wet-corner-in-view");
        root.min.y = 2.f;
        terrain.blocks[38].min.y = 3.f;
        terrain.SelectBlocks(view, vp, eye, true);
        Check(!view.waterBehindRidge, "mirror.valley-gap");
        terrain.blocks[38].min.y = 110.f;
        terrain.SelectBlocks(view, vp, eye, false);
        Check(!view.waterBehindRidge, "mirror.reset");

        // No entire root clears the eye, but a continuous strip inside
        // the facing roots is high enough to hide the distant sea.
        for (auto& b : terrain.blocks) {
            b.min.y = b.min.z < -350.f ? -8.f : 10.f;
            b.max.y = 95.f;
            b.solid = true;
            b.waterPad = 8.f;
            b.waterMin.fill(b.min.y);
            if (b.min.z == -150.f)
                std::fill_n(b.waterMin.begin() + 4, 8, 70.f);
        }
        terrain.SelectBlocks(view, vp, eye, true);
        Check(view.waterBehindRidge && !view.wetBlocks.empty(), "mirror.sub-block-ridge");
        auto& barrier = terrain.blocks[49];
        barrier.solid = false;
        terrain.SelectBlocks(view, vp, eye, true);
        Check(!view.waterBehindRidge, "mirror.mask-hole");
        barrier.solid = true;
        barrier.waterMin[5] = barrier.waterMin[9] = 10.f;
        terrain.SelectBlocks(view, vp, eye, true);
        Check(!view.waterBehindRidge, "mirror.narrow-gap");
    }

    {
        tour::TerrainGeometry::MeshDraw draw{};
        draw.vertices = tour::SurfaceMesh::MaxVertices;
        draw.candidates = 11;
        Check(draw.TaskGroups() == 0, "scatter.no-batches");
        draw.batches = 3;
        Check(draw.Sites() == 33 && draw.TaskGroups() == 2, "scatter.partial-task");
        draw.candidates = 64;
        draw.batches = tour::terrain_surfaces::GrassCapacity;
        smvk::MeshShaderLimits caps{};
        constexpr auto fullGroups = 2u * tour::terrain_surfaces::GrassCapacity;
        caps.maxTaskWorkGroupCount[0] = caps.maxTaskWorkGroupTotalCount = fullGroups;
        Check(draw.TaskGroups() == fullGroups && draw.Fits(caps), "scatter.task-full-capacity");
        --caps.maxTaskWorkGroupCount[0];
        Check(!draw.Fits(caps), "scatter.task-axis-fallback");
        ++caps.maxTaskWorkGroupCount[0];
        --caps.maxTaskWorkGroupTotalCount;
        Check(!draw.Fits(caps), "scatter.task-total-fallback");
        TerrainField field;
        field.scatterMesh = true;
        Check(!field.ScatterMeshReady() && field.GroundStages() == smvk::PipelineStageBit_Vertex,
              "scatter.no-modules-fallback");
        tour::TerrainGeometry terrain;
        terrain.meshDraws[0] = draw;
        terrain.meshCount = 1;
        Check(!field.UsesScatterMesh(terrain), "scatter.report-vertex-without-modules");
    }

    // A single main view drives Main, depth and Hi-Z. A submerged block
    // outside the frustum can still contribute its independently tested water.
    {
        TerrainField field;
        field.waterLevel = 0.0f;
        field.desc = {1.0f, 2.0f, 3.0f, 4.0f};
        for (float x : {0.5f, 1.5f, 2.5f, 3.5f, 4.5f})
            field.blocks.push_back({{x, 0.1f, 0.0f}, {x + 0.1f, 0.2f, 0.1f}});
        field.blocks.push_back({{0.0f, -5.0f, 0.0f}, {0.1f, -4.0f, 0.1f}});
        glm::mat4 vp(1.0f);
        vp[0][0] = 0.1f;
        tour::TerrainGeometry mainView, mirror;
        field.SelectBlocks(mainView, vp, {}, true);
        for (uint32_t lod = 0; lod < 4; ++lod)
            Check(mainView.lodBlocks[lod] == std::vector<uint32_t>{lod}, "blocks.camera-lod");
        Check(mainView.wetBlocks == std::vector<uint32_t>{5}, "blocks.water-separate");
        field.SelectBlocks(mirror, vp, {}, false, 3, 5.0f, 2);
        // Inland views can still have an ocean plane in Main. G-buffer
        // and reflection passes skip that draw but must use the same
        // sea-relative altitude for soil displacement and grass roots.
        static_assert(!std::is_default_constructible_v<TerrainBlockPush>);
        static_assert(std::is_trivially_copyable_v<TerrainBlockPush>);
        const TerrainBlockPush inland(field.waterLevel);
        Check(mirror.wetBlocks.empty() && inland.waterLevel == 0.f,
              "ground.inland-ocean-keeps-zero-datum");
        Check(TerrainBlockPush(-32.5f).waterLevel == -32.5f &&
                  TerrainBlockPush(std::nullopt).waterLevel < -1.e30f,
              "ground.negative-datum-distinct-from-absent");
        Check(mirror.wetBlocks.empty() && mirror.lodBlocks[3] == std::vector<uint32_t>{0, 1} &&
                  mainView.lodBlocks[3] == std::vector<uint32_t>{3},
              "blocks.mirror-independent-budget");
        const smvk::DepthSettings depth{.depthFunc = smvk::CompareOp::GreaterEqual};
        const auto writes = [&](tour::TerrainPass pass, bool solid = false) {
            const auto state = mainView.GroundDepth(pass, solid, depth);
            return state.depthFunc == depth.depthFunc && state.writeEnable && state.depthTestEnable;
        };
        Check(writes(tour::TerrainPass::Main), "ground.unprimed-or-msaa-writes");
        mainView.mainLoadsTerrainDepth = true;
        const auto shaded = mainView.GroundDepth(tour::TerrainPass::Main, false, depth);
        Check(shaded.depthFunc == smvk::CompareOp::Equal && !shaded.writeEnable &&
                  shaded.depthTestEnable,
              "ground.replay-exact-depth");
        Check(writes(tour::TerrainPass::Depth) && writes(tour::TerrainPass::Gbuffer) &&
                  writes(tour::TerrainPass::Reflection) && writes(tour::TerrainPass::Main, true),
              "ground.other-passes-preserve-depth-state");
        mainView.ocean = true;
        mainView.riverCount = 1;
        mainView.riverAddress = 1234;
        mainView.rapidSegments.push_back(0);
        field.SelectBlocks(mainView, vp, glm::vec3(100.0f), true);
        Check(!mainView.mainLoadsTerrainDepth && !mainView.ocean && !mainView.riverCount &&
                  !mainView.riverAddress && mainView.rapidSegments.empty(),
              "blocks.no-stale-water-or-depth-load");
        Check(!mainView.HasGround() && mainView.wetBlocks.empty(), "blocks.no-stale-geometry");
    }

    // Keep distant roots and water even in a frustum corner outside
    // the far-plane radius. Cull only blocks wholly beyond Vulkan z = 0.
    {
        TerrainField field;
        field.waterLevel = 0.0f;
        for (float z : {-12000.f, -19500.f, -22000.f})
            field.blocks.push_back({{11500.f, -50.f, z}, {12500.f, 30.f, z + 1000.f}});
        // A fourth block crosses the far plane and still needs raster clipping.
        field.blocks.push_back({{0.f, -50.f, -20500.f}, {1000.f, 30.f, -19500.f}});
        glm::mat4 vp(1.f);
        vp[0][0] = 1.f / 15000.f;
        vp[1][1] = 1.f / 1000.f;
        vp[2][2] = 1.f / 20000.f;
        vp[3][2] = 1.f;
        tour::TerrainGeometry view;
        field.SelectBlocks(view, vp, {}, true);
        const std::vector<uint32_t> visible{0, 1, 3};
        Check(view.lodBlocks[3] == visible && view.wetBlocks == visible,
              "blocks.coarse-and-water-through-far-plane");
        Check(view.lodBlocks[0].empty() && view.lodBlocks[1].empty() && view.lodBlocks[2].empty(),
              "blocks.distant-roots-never-demand-detail");
        field.SelectBlocks(view, vp, {}, true, -1, 10000.f);
        Check(!view.HasGround() && view.wetBlocks.empty(), "blocks.explicit-distance-budget");
    }

    // A tall L1 peak that L2 misses must also cover the L0 trough next
    // to it. Verify the adjusted lower bound and all four skirt rings.
    {
        GBlockMesh block;
        BakeGBlockVerts(FlatField(8, 0.5f), {}, 0, 0, kBlockLods[0], kSkirtDepth, block);
        Check(Near(block.FitLodSkirts(), kSkirtDepth), "blocks.flat-skirt");
        constexpr uint32_t row = kBlockLods[0] + 1;
        auto* first = block.verts.data() + row * row;
        const float initial = block.bmin.y;
        first[3 * row + 1].pos.y -= 16.0f;
        first[3 * row + 2].pos.y += 24.0f;
        const float depth = block.FitLodSkirts();
        Check(Near(depth, 28.25f), "blocks.skirt-covers-intermediate-lod");
        Check(Near(block.bmin.y, initial - depth + kSkirtDepth), "blocks.skirt-extended-bounds");
        Check(Near(first[0].pos.y, block.bmin.y), "blocks.skirt-other-edge");
    }

    // Bake counts at quads=4: 25 surface + 20 skirt verts,
    // 96 surface + 96 skirt indices.
    {
        TerrainHField f = FlatField(8, 0.5f);
        MaskSet noMasks{};
        GBlockMesh b;
        BakeGBlockVerts(f, noMasks, 0, 0, 4, kSkirtDepth, b);
        Check(b.verts.size() == 25 + 20, "blocks.bake-counts-verts");
        std::vector<glm::vec3> bPos;
        for (const auto& v : b.verts)
            bPos.push_back(v.pos);
        std::vector<uint32_t> idx;
        BuildBlockIndices(4, idx);
        Check(idx.size() == 96 + 96, "blocks.bake-counts-indices");
        // Flat heights -> surface y all equal, AABB exact.
        const float wantY = -40.0f + 0.5f * 420.0f;
        Check(Near(b.verts[0].pos.y, wantY, 0.1f), "blocks.flat-height");
        Check(Near(b.bmin.x, -2048.0f, 1e-3f) && Near(b.bmax.x, -1792.0f, 1e-3f), "blocks.aabb-xz");
        Check(Near(b.bmin.y, wantY - kSkirtDepth, 0.1f) && Near(b.bmax.y, wantY, 0.1f),
              "blocks.aabb-y-skirt");
        // Skirt ring drops exactly skirtDepth below its edge vert.
        bool skirtsOk = true;
        for (uint32_t k = 0; k < 20; ++k) {
            const uint32_t edge = (k < 5)    ? k
                                  : (k < 10) ? (4 * 5 + (k - 5))
                                  : (k < 15) ? ((k - 10) * 5)
                                             : ((k - 15) * 5 + 4);
            const float dy = b.verts[edge].pos.y - b.verts[25 + k].pos.y;
            if (!Near(dy, kSkirtDepth, 1e-4f))
                skirtsOk = false;
        }
        Check(skirtsOk, "blocks.skirt-drop");
        // Surface winding: every triangle faces +Y on the flat field.
        bool upOk = true;
        for (size_t k = 0; k < 96; k += 3) {
            const glm::vec3 a = b.verts[idx[k]].pos;
            const glm::vec3 bb = b.verts[idx[k + 1]].pos;
            const glm::vec3 c = b.verts[idx[k + 2]].pos;
            const glm::vec3 n = glm::cross(bb - a, c - a);
            if (!(n.y > 0.0f))
                upOk = false;
        }
        Check(upOk, "blocks.surface-faces-up");
        // Skirt winding: faces away from the block center (horizontal).
        bool outOk = true;
        const glm::vec3 ctr = (b.bmin + b.bmax) * 0.5f;
        for (size_t k = 96; k < idx.size(); k += 3) {
            const glm::vec3 a = b.verts[idx[k]].pos;
            const glm::vec3 bb = b.verts[idx[k + 1]].pos;
            const glm::vec3 c = b.verts[idx[k + 2]].pos;
            const glm::vec3 n = glm::cross(bb - a, c - a);
            const glm::vec3 mid = (a + bb + c) * (1.0f / 3.0f);
            const glm::vec3 away(mid.x - ctr.x, 0.0f, mid.z - ctr.z);
            if (!(glm::dot(glm::vec3(n.x, 0, n.z), away) > 0.0f))
                outOk = false;
        }
        Check(outOk, "blocks.skirts-face-outward");
    }
    // Shared topology must face outward without a position span (all LODs).
    for (uint32_t quads : {64u, 32u, 16u}) {
        std::vector<uint32_t> idx;
        BuildBlockIndices(quads, idx);
        const uint32_t row = quads + 1, surf = row * row;
        bool outward = true;
        for (uint32_t ring = 0; ring < 4; ++ring)
            for (uint32_t i = 0; i < quads; ++i) {
                auto pos = [&](uint32_t id) {
                    if (id < surf)
                        return glm::vec3(float(id % row), 0.0f, float(id / row));
                    const uint32_t r = (id - surf) / row;
                    const uint32_t e = (id - surf) % row;
                    return glm::vec3(float(r < 2 ? e : (r == 2 ? 0 : quads)),
                                     -3.0f,
                                     float(r < 2 ? (r == 0 ? 0 : quads) : e));
                };
                const size_t off = size_t(quads) * quads * 6 + (size_t(ring) * quads + i) * 6;
                const glm::vec3 a = pos(idx[off]), bb = pos(idx[off + 1]), cc = pos(idx[off + 2]);
                const glm::vec3 n = glm::cross(bb - a, cc - a);
                const glm::vec3 away = ring == 0   ? glm::vec3(0, 0, -1)
                                       : ring == 1 ? glm::vec3(0, 0, 1)
                                       : ring == 2 ? glm::vec3(-1, 0, 0)
                                                   : glm::vec3(1, 0, 0);
                outward &= glm::dot(n, away) > 0.0f;
            }
        Check(outward,
              quads == 64   ? "blocks.l0-skirt-outward"
              : quads == 32 ? "blocks.l1-skirt-outward"
                            : "blocks.l2-far-skirt-outward");
    }
    // Sloped field: normals tilt, AABB spans the slope.
    {
        TerrainHField f = FlatField(8, 0.0f);
        // East ramp across tile 0: h01 = px/(res-1).
        auto& t = f.tiles[0];
        for (uint32_t py = 0; py < 8; ++py)
            for (uint32_t px = 0; px < 8; ++px) {
                uint8_t r = 0, g = 0;
                EncodeRG16(float(px) / 7.0f, r, g);
                const size_t o = (size_t(py) * 8 + px) * 4;
                t[o] = r;
                t[o + 1] = g;
            }
        MaskSet noMasks{};
        GBlockMesh b;
        BakeGBlockVerts(f, noMasks, 0, 0, 4, kSkirtDepth, b);
        Check(b.bmax.y > b.bmin.y + 1.0f, "blocks.slope-spans-y");
        const glm::vec3 n = SampleNormal(f, -1920.0f, -2000.0f);
        Check(n.x < -0.05f && n.y > 0.9f, "blocks.slope-normal-tilts");
    }
    {
        using namespace tour::terrain_lod;
        std::vector<uint32_t> indices;
        BuildSurfaceIndices(Quads, indices);
        Check(indices.size() == PatchIndices && PatchIndices == 1536 &&
                  *std::max_element(indices.begin(), indices.end()) == 288,
              "lod.surface-only-patch");
        // Surround a resident root with coarse streaming fallbacks. Each
        // quadrant should stitch exactly its two exterior edges after balance.
        Tree center{};
        center.block = 4;
        center.Select([](auto, auto, auto) { return 12.f; });
        int lookup[9]{-1, -1, -1, -1, 0, -1, -1, -1, -1};
        Forest forest{3, std::span<Tree>{&center, 1}, lookup};
        forest.Balance();
        unsigned leaves = 0;
        center.Leaves([&](unsigned x, unsigned z, unsigned span) {
            ++leaves;
            const unsigned expected = (x ? 2u : 1u) | (z ? 8u : 4u);
            Check(span * 2 == Cells && forest.Edges(center, x, z, span) == expected,
                  "lod.stitch-coarse-root-corner");
        });
        Check(leaves == 4, "lod.balanced-center-quadrants");
        Check((1600ull * 290 + PageCount * Side * Side) * sizeof(Sample) < 12ull * 1024 * 1024,
              "lod.40km-resident-samples");
    }
    // Mask attributes: checker produces both dark and light verts in a block;
    // absent masks produce uniform dark.
    {
        TerrainHField f = FlatField(8, 0.5f);
        MaskSet chk = CheckerMasks();
        GBlockMesh b;
        // quads=8 (32m step): the step matches the checker square size,
        // so consecutive verts alternate dark/light.
        BakeGBlockVerts(f, chk, 8, 8, 8, kSkirtDepth, b);
        float mnR = 1e30f, mxR = -1e30f;
        for (uint32_t j = 0; j < 9; ++j)
            for (uint32_t i = 0; i < 9; ++i) {
                const float r = b.verts[j * 9 + i].color[0] / 255.0f;
                mnR = std::min(mnR, r);
                mxR = std::max(mxR, r);
            }
        Check(mxR - mnR > 0.2f, "blocks.checker-varies-color");
        GBlockMesh b2;
        MaskSet noMasks{};
        BakeGBlockVerts(f, noMasks, 8, 8, 4, kSkirtDepth, b2);
        float mn2 = 1e30f, mx2 = -1e30f;
        for (uint32_t k = 0; k < 25; ++k) {
            const float r = b2.verts[k].color[0] / 255.0f;
            mn2 = std::min(mn2, r);
            mx2 = std::max(mx2, r);
        }
        Check(mx2 - mn2 < 1e-5f, "blocks.nomask-uniform");
        Check(b2.verts[0].color[3] == 255, "blocks.no-mask-default-solid");

        // RGBA remains intact in both near/far streams; alpha=0
        // denotes a hole, even when the RGB attributes are nonzero.
        std::vector<std::vector<uint8_t>> authored(256, std::vector<uint8_t>(8 * 8 * 4, 0));
        for (auto& tile : authored)
            for (size_t p = 0; p < 8 * 8; ++p) {
                tile[p * 4] = 64;
                tile[p * 4 + 1] = 128;
                tile[p * 4 + 2] = 192;
                tile[p * 4 + 3] = 255;
            }
        // The first grid vertex of block (0,0) samples tile 0 texel 0.
        authored[0][3] = 0;
        MaskSet mask{&authored, 16, 8};
        const auto rgba =
            SampleMaskRGBA(mask, f.meta, f.meta.worldSize, f.meta.originX, f.meta.originZ);
        Check(Near(rgba.r, 64.0f / 255.0f) && Near(rgba.g, 128.0f / 255.0f) &&
                  Near(rgba.b, 192.0f / 255.0f) && rgba.a == 0.0f,
              "blocks.sample-mask-rgba");
        BakeGBlockVerts(f, mask, 0, 0, 4, kSkirtDepth, b);
        Check(b.verts[0].color[0] == 64 && b.verts[0].color[1] == 128 &&
                  b.verts[0].color[2] == 192 && b.verts[0].color[3] == 0,
              "blocks.near-mask-hole");
        Check(b.verts[1].color[3] == 255, "blocks.near-mask-solid");
        BakeGBlockVerts(f, mask, 0, 0, tour::terrain_lod::Quads, kSkirtDepth, b);
        std::vector<uint32_t> farIndices;
        BuildBlockIndices(tour::terrain_lod::Quads, farIndices);
        const auto& rgba0 = b.verts[farIndices[0]].color;
        Check(rgba0[0] == 64 && rgba0[1] == 128 && rgba0[2] == 192 && rgba0[3] == 0,
              "blocks.far-mask-hole");
        // First two 16 m steps on the far grid reach the 32 m boundary.
        Check(b.verts[farIndices[2]].color[3] == 0 && b.verts[farIndices[6 + 2]].color[3] == 255,
              "blocks.far-mask-solid");
    }

    {
        namespace ts = tour::terrain_surfaces;
        static_assert(ts::ImageBytes(4) == (16 + 4 + 1) * 4);
        std::vector<uint8_t> chain(ts::ImageBytes(4), 255);
        for (size_t i = 0; i < chain.size() / 4; ++i)
            chain[i * 4 + 3] = uint8_t(i);
        Check(ts::PlantAlpha(chain, 4, 2) == std::vector<uint8_t>({16, 17, 18, 19, 20}),
              "surfaces.r8-preserve-cooked-mip-tail");
        Check(ts::PlantAlpha(chain, 4, 0).empty() && ts::PlantAlpha(chain, 4, 8).empty() &&
                  ts::PlantAlpha(chain, 4, 3).empty(),
              "surfaces.r8-invalid-size");
        chain.pop_back();
        Check(ts::PlantAlpha(chain, 4, 2).empty(), "surfaces.r8-truncated");
        std::vector<uint8_t> data(ts::Bytes);
        Check(!ts::Valid(data), "surfaces.reject-unknown-format");
        std::copy(ts::Magic.begin(), ts::Magic.end(), data.begin());
        Check(ts::Valid(data), "surfaces.complete-set");
        data.pop_back();
        Check(!ts::Valid(data), "surfaces.reject-missing-mip");
        data.resize(ts::AlpineBytes);
        Check(!ts::Valid(data), "surfaces.reject-wrong-layer-count");
        std::copy(ts::AlpineMagic.begin(), ts::AlpineMagic.end(), data.begin());
        Check(ts::Valid(data), "surfaces.alpine");
        data.pop_back();
        Check(!ts::Valid(data), "surfaces.reject-missing-snow-mip");
        data.resize(ts::WoodlandBytes);
        Check(!ts::Valid(data), "surfaces.reject-wrong-plant-grid");
        std::copy(ts::WoodlandMagic.begin(), ts::WoodlandMagic.end(), data.begin());
        Check(ts::Valid(data), "surfaces.woodland");
        std::vector<uint8_t> atlas(ts::WoodlandAtlas * ts::WoodlandAtlas * 4);
        const auto mark = [&](unsigned x, unsigned y, uint8_t alpha) {
            atlas[(size_t(y) * ts::WoodlandAtlas + x) * 4 + 3] = alpha;
        };
        // Cell 6 has disjoint tips. Keep the low-alpha tip, ignore a
        // transparent border and avoid picking up the adjacent stalk.
        mark(1024 + 86, 512 + 66, 32);
        mark(1024 + 385, 512 + 495, 255);
        mark(1024, 512, 0);
        mark(1023, 512, 255);
        const auto fit = ts::FitPlantCards(atlas, 4);
        Check(fit[6] == (40u | (60u << 8) | (30u << 16)), "grass.opacity-margins");
        Check(fit[5] == 96u && fit[7] == 0, "grass.minimum-width-and-empty-cell");
        Check(ts::GroundCardRadius(320.f) == 240.f && ts::GroundCardRadius(44.f) == 33.f,
              "scatter.ground-card-dissolve-range");
        // Even a full circle of the island's finest cells fits at the
        // new range, including all 64-site near-density batches.
        for (float dx : {0.f, .25f, .5f, .75f}) {
            unsigned batches = 0;
            constexpr float pitch = 1000.f / 128.f;
            for (int z = -51; z <= 51; ++z)
                for (int x = -51; x <= 51; ++x) {
                    const auto edge = [](float q) { return std::max(0.f, std::abs(q) - .5f); };
                    const float u = edge(float(x) - dx), v = edge(float(z) - dx);
                    const float d2 = (u * u + v * v) * pitch * pitch;
                    if (d2 < 384.f * 384.f)
                        batches += unsigned(std::ceil(ts::ScatterDemand(pitch, d2)));
                }
            Check(batches > 10000 && batches <= ts::GrassCapacity, "scatter.full-circle-capacity");
        }
        Check(ts::ScatterDemand(7.8125f, 90.f * 90.f) > 2.f &&
                  ts::ScatterDemand(7.8125f, 130.f * 130.f) > 1.f &&
                  ts::ScatterDemand(7.8125f, 135.f * 135.f) == 1.f,
              "scatter.dense-vegetation-reach");
        Check(ts::ScatterDemand(7.8125f, 35.f * 35.f) >
                  3.f * ts::ScatterDemand(7.8125f, 35.f * 35.f, true),
              "scatter.mid-range-vegetation-density");
        Check(ts::ScatterFirst(0, 1.f) == 0xffff0000u && ts::ScatterFirst(63, 1.f) == 63u * 64u &&
                  ts::ScatterFirst(3, 3.5f) == 0x800000c0u,
              "scatter.rigid-layer-has-separate-growth");
        for (uint32_t cell = 0; cell < 256; ++cell) {
            const auto code = [&](unsigned i, float n) {
                return ts::ScatterCell(cell % 16, cell / 16, i, n);
            };
            Check((code(26, 26.5f) & 255) == cell && (code(26, 26.5f) >> 8) == 32768 &&
                      (code(26, 26.f) >> 8) == 0 && (code(25, 26.f) >> 8) == 65535 &&
                      (code(0, .1f) >> 8) == 65535,
                  "scatter.fractional-last-batch-and-stable-grid");
        }
        Check(ts::FitPlantCards({}, 2) == ts::PlantMargins{} &&
                  ts::FitPlantCards(atlas, 3) == ts::PlantMargins{},
              "grass.missing-or-invalid-grid");
        std::vector<uint8_t> alpine(ts::Tile * ts::Tile * 4);
        alpine[((512 + 32) * ts::Tile + 512 + 212) * 4 + 3] = 255;
        const auto two = ts::FitPlantCards(alpine, 2);
        Check(two[3] && !two[0] && !two[1] && !two[2], "grass.alpine-grid");
        data.pop_back();
        Check(!ts::Valid(data), "surfaces.reject-missing-plant-mip");
        data.resize(ts::RiparianBytes);
        Check(!ts::Valid(data), "surfaces.reject-unmarked-river-height");
        std::copy(ts::RiparianMagic.begin(), ts::RiparianMagic.end(), data.begin());
        Check(ts::Valid(data), "surfaces.riparian");
        data.pop_back();
        Check(!ts::Valid(data), "surfaces.reject-truncated-river-height");
        data.resize(ts::RoadOffset + (ts::RoadTableRows + 1u) * ts::RoadRowBytes);
        Check(!ts::Valid(data), "surfaces.reject-unmarked-road");
        std::copy(ts::RoadMagic.begin(), ts::RoadMagic.end(), data.begin());
        data[ts::RoadOffset] = ts::RoadTableRows * ts::RoadColumns;
        Check(ts::RoadHeight(data.size()) == 256 && ts::Valid(data), "surfaces.road");
        data[ts::RoadOffset] = 1;
        Check(!ts::Valid(data), "surfaces.reject-road-page-in-table");
        data[ts::RoadOffset] = 0;
        data[ts::RoadOffset + 1] = 1;
        Check(!ts::Valid(data), "surfaces.reject-road-page-past-end");
        data[ts::RoadOffset + 1] = 0;
        data.pop_back();
        Check(!ts::Valid(data), "surfaces.reject-truncated-road-row");
        Check(!ts::RoadHeight(ts::RoadOffset + (ts::RoadMaxRows + 1) * ts::RoadRowBytes),
              "surfaces.reject-road-oversize");

        // A 2K snow pair adds two top mips and four header bytes.
        const size_t extra = 4 + 2 * 2048 * 2048 * 4;
        data.resize(ts::RoadOffset + extra + 4 * ts::RoadRowBytes);
        std::copy(ts::DetailMagic.begin(), ts::DetailMagic.end(), data.begin());
        std::fill_n(data.begin() + 4, 4, uint8_t(0));
        data[5] = 1;
        ts::SurfaceLayout layout;
        Check(ts::Valid(data, layout) && layout.Edge(4) == 2048 && layout.Edge(3) == 1024 &&
                  layout.header == 8 && layout.roadOffset == ts::RoadOffset + extra &&
                  layout.roadHeight == 256,
              "surfaces.variable-snow-resolution");
        data[layout.roadOffset] = 1;
        Check(!ts::Valid(data), "surfaces.detailed-road-page-in-table");
        data[layout.roadOffset] = 0;
        data[5] = 3;
        Check(!ts::Valid(data), "surfaces.reject-unsupported-detail");
        data[5] = 1;
        data[6] = 1;
        Check(!ts::Valid(data), "surfaces.reject-detail-reserved");
        data[6] = 0;
        data.pop_back();
        Check(!ts::Valid(data), "surfaces.reject-detail-truncation");
        const std::array<uint8_t, 8> cliff4k{'T', 'S', 'F', '6', 128, 0, 0, 0};
        const size_t bytes = ts::RoadOffset + 4 +
                             2 * (ts::ImageBytes(4096) - ts::ImageBytes(1024)) +
                             4 * ts::RoadRowBytes;
        Check(ts::Describe(cliff4k, bytes, layout) && layout.Edge(3) == 4096 &&
                  layout.Edge(4) == 1024 && layout.roadHeight == 256,
              "surfaces.variable-cliff-resolution");
        Check(!ts::Describe(cliff4k, bytes - 1, layout), "surfaces.reject-detail-length");
        auto folded = cliff4k;
        std::copy(ts::GroundCardMagic.begin(), ts::GroundCardMagic.end(), folded.begin());
        const auto cards = ts::ImageBytes(ts::GroundCardEdge);
        Check(ts::Describe(folded, bytes + cards, layout) && layout.groundCards &&
                  layout.Edge(3) == 4096 && layout.roadHeight == 256 &&
                  layout.roadOffset == bytes + cards - 4 * ts::RoadRowBytes,
              "surfaces.folded-cards-before-road-table");
        Check(!ts::Describe(folded, bytes, layout) &&
                  !ts::Describe(folded, bytes + cards - 4, layout),
              "surfaces.reject-missing-cutout-mip");
        Check(ts::Describe(cliff4k, bytes, layout) && !layout.groundCards,
              "surfaces.no-folded-atlas-without-sheet");
    }

    std::cout << "checks=" << g_checks << " failures=" << g_failures << "\n";
    return g_failures == 0 ? 0 : 1;
}
