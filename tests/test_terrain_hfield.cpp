// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// TerrainHFieldTests: CPU height-field sampling + meta JSON contract.
// GPU-less, header-only (terrain_hfield.h, terrain_meta.h).

#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

#include "../editor/src/editor_brush_path.h"
#include "../editor/src/editor_sculpt.h"
#include "../editor/src/scene_terrain.h"
#include "../engine/src/Renderer/CloudNoise.h"
#include "../engine/shaders/terrain_receiver.hlsli"
#include "../tools/pak_cooker/terrain_channels.h"
#include <Engine/App/world.h>
#include <Engine/Asset/pak.h>
#include <Engine/Asset/terrain_height_codec.h>
#include <Engine/Graph/world_effects.h>
#include <Engine/Placement/placement_terrain.h>
#include <Engine/Placement/terrain_bed.h>
#include <Engine/Rendergraph/terrain_blocks.h>
#include <Engine/Rendergraph/terrain_hfield.h>
#include <Engine/Rendergraph/terrain_meta.h>
#include <Engine/Rendergraph/terrain_quadtree.h>
#include <Engine/Scene/exposure_profile.h>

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

smvk::terrain::TerrainHField MakeField(float fillH01) {
    using namespace smvk::terrain;
    TerrainHField f;
    f.meta.baseY = -40.0f;
    f.meta.range = 420.0f;
    f.meta.worldSize = 4096.0f;
    f.meta.originX = -2048.0f;
    f.meta.originZ = -2048.0f;
    f.meta.hTileSize = 1024.0f;
    f.meta.hRes = 32; // small for test speed (same code path)
    f.tiles.resize(16);
    uint8_t r = 0, g = 0;
    EncodeRG16(fillH01, r, g);
    for (auto& t : f.tiles) {
        t.resize(size_t(32) * 32 * 4);
        for (size_t i = 0; i < 32 * 32; ++i) {
            t[i * 4] = r;
            t[i * 4 + 1] = g;
            t[i * 4 + 2] = 0;
            t[i * 4 + 3] = 0;
        }
    }
    return f;
}

} // namespace

int main() {
    {
        using namespace tour::height_codec;
        std::vector<uint8_t> pixels(2 * (32768 + 3)), page, result;
        for (size_t i = 0; i < pixels.size() / 2; ++i) {
            pixels[2 * i] = uint8_t(i * 123u);
            pixels[2 * i + 1] = uint8_t(i / 300u);
        }
        Check(Encode(pixels, page) && page.size() < pixels.size() &&
                  Decode(page, pixels.size(), result) && result == pixels,
              "height shuffle roundtrip");
        if (page.empty())
            return 1;
        Check(!Decode(page, Limit + 2, result) && !Decode(page, pixels.size() + 2, result),
              "height page size limit");
        for (size_t i = 0; i < sizeof(Header); ++i) {
            auto broken = page;
            broken[i] ^= 1;
            Check(!Decode(broken, pixels.size(), result), "height page damaged header");
        }
        auto truncated = page;
        truncated.pop_back();
        Check(!Decode(truncated, pixels.size(), result) && result == pixels,
              "height page truncated, previous tile intact");
        Check(Decode(page, pixels.size(), result) && result == pixels,
              "height page independent neighbor");
        Check(!Encode(std::span<const uint8_t>(pixels).subspan(1), page),
              "height rejects split texel");
    }
    {
        auto f = MakeField(0);
        f.meta.baseY = 0;
        f.meta.range = 64;
        f.meta.gBlock = 2048; // 16 m grid, 32 m field texels
        const tour::TerrainBed bed{};
        const glm::vec2 p(f.meta.originX + 16, f.meta.originZ + 16);
        const auto upper = p + 12.f;
        Check(bed.Sample(f, upper).height == 0, "bed starts flat");
        f.tiles[0][4 * 33] = f.tiles[0][4 * 33 + 1] = 255;
        Check(Near(bed.Sample(f, p + 4.f).height, 0) && Near(bed.Sample(f, p + 8.f).height, 0) &&
                  Near(smvk::terrain::SampleHeight(f, p.x + 8, p.y + 8), 4),
              "bed follows the lower triangle and diagonal");
        const auto raised = bed.Sample(f, upper);
        Check(Near(raised.height, 8) && Near(raised.slope.x, 1) && Near(raised.slope.y, 1),
              "bed reacts to a sculpt on the upper triangle");
        f.tiles.back()[4 * 1023] = f.tiles.back()[4 * 1023 + 1] = 255;
        Check(Near(bed.Sample(f, {2048, 2048}).height, 64), "bed includes last map corner");
        const auto dry = tour::TerrainBed{.48f, {}}.Sample(f, upper);
        const auto wet = tour::TerrainBed{.48f, 8.f}.Sample(f, upper);
        Check(Near(dry.height, 8 + tour::SurfaceBumps{48}.At(upper * .25f).height) &&
                  dry.height > 8 && wet.height == 8 && wet.slope == raised.slope,
              "bed fades permanent bumps at the waterline");
        const tour::TerrainBed shore{.48f, 7.25f};
        tour::TerrainBed::Triangle triangle;
        for (const auto offset : {glm::vec2(4, 4),
                                  glm::vec2(5, 6),
                                  glm::vec2(12, 12),
                                  glm::vec2(11, 13),
                                  glm::vec2(16, 16),
                                  glm::vec2(3, 56),
                                  glm::vec2(5, 6)}) {
            const auto sample = shore.Sample(f, p + offset, triangle);
            const auto reference = shore.Sample(f, p + offset);
            Check(sample.height == reference.height && sample.slope == reference.slope,
                  "bed triangle reuse preserves height and slope across cells and the diagonal");
        }
        const auto gradient = shore.Sample(f, upper).slope;
        for (auto step : {glm::vec2(.015625f, 0), glm::vec2(0, .015625f)})
            Check(
                Near(glm::dot(gradient, step) * 64.f,
                     (shore.Sample(f, upper + step).height - shore.Sample(f, upper - step).height) *
                         32.f,
                     .002f),
                "bed normal includes shore fade and bump slope");
    }
    {
        const auto volume = tour::clouds::ShapeVolume();
        constexpr auto side = tour::clouds::Side;
        Check(volume.size() == 4 * side * side * side && volume == tour::clouds::ShapeVolume(),
              "cloud shape is a repeatable RGBA8 volume");
        for (unsigned c : {0u, 1u, 2u, 3u}) {
            for (unsigned stride : {1u, side, side * side}) {
                double outer = 0, inner = 0;
                for (unsigned i = 0; i < side * side * side; ++i) {
                    const auto wrap = i / stride % side == side - 1;
                    const auto j = wrap ? i - (side - 1) * stride : i + stride;
                    (wrap ? outer : inner) += std::abs(volume[4 * i + c] - volume[4 * j + c]);
                }
                Check(inner > 0 && outer > 0 && outer * (side - 1) < 2 * inner,
                      "cloud varies across each axis and wraps without a discontinuity");
            }
        }
        using tour::terrain_lod::TerrainOverviewWeight;
        using tour::terrain_lod::TerrainRiverWeight;
        Check(TerrainOverviewWeight(160, 400, 29, 1650, 0) == 0 &&
                  TerrainOverviewWeight(200, 400, 29, 1650, 0) == .5f &&
                  TerrainOverviewWeight(240, 400, 29, 1650, 0) == 1,
              "terrain receivers fade from the track window to the distant overview");
        Check(TerrainOverviewWeight(800, 64, 29, 1650, 0) == 0 &&
                  TerrainOverviewWeight(800, 94, 29, 1650, 0) == 1 &&
                  TerrainRiverWeight(27) == 0 && TerrainRiverWeight(36) == .5f &&
                  TerrainRiverWeight(45) == 1 &&
                  TerrainOverviewWeight(800, 400, 29, 1650, .05f) == 0,
              "wet shore, river bed and rain retain the full terrain material");
        Check(TerrainOverviewWeight(800, 950, 29, 1650, 0) == 0 &&
                  TerrainOverviewWeight(800, 850, 29, 1650, 0) == 1 &&
                  TerrainOverviewWeight(800, 1200, 29, 1650, 0) == 0 &&
                  TerrainOverviewWeight(800, 1200, 29, 0, 0) == 1,
              "terrain overview ends before alpine cover when snow is enabled");
        Check(tour::snow::AlpineWeight(0, 4000) == 0 && tour::snow::AlpineWeight(1650, 1050) == 0 &&
                  tour::snow::AlpineWeight(1650, 1200) > 0 &&
                  tour::snow::AlpineWeight(1650, 1500) > 0 &&
                  tour::snow::AlpineWeight(1650, 1770) == 1,
              "alpine cover fades below the cliff and leaves lowland grass clear");
        Check(tour::snow::CrownLitter(29.f / 255.f, 128.f / 255.f) &&
                  !tour::snow::CrownLitter(17.f / 255.f, 128.f / 255.f) &&
                  !tour::snow::CrownLitter(29.f / 255.f, 0.f),
              "litter and needle beds carry separate tags");
        Check(tour::snow::CrownSnowSolid(0.f, -16.f) && !tour::snow::CrownSnowSolid(1.f, -16.f) &&
                  !tour::snow::CrownSnowSolid(0.f, .25f) && !tour::snow::CrownSnowSolid(0.f, -8.f),
              "only the joint snow tag selects a branch load");
        const auto load = tour::snow::CrownSnowLoad;
        Check(load(0.f, 1.f) == 0.f && load(1.f, 0.f) == 1.f && load(.60f, 0.f) >= .49f &&
                  load(.45f, .8f) > load(.45f, .2f) && load(.75f, .2f) > load(.45f, .2f),
              "clumps grow first in sheltered pockets and clear completely below the snow line");
        const auto cap = tour::snow::CrownSnowCover;
        Check(cap(0, 1, 1, 1, 1) == 0 && cap(1, -1, 1, 1, 1) == 0 && cap(1, 0, 0, 1, 1) == 0 &&
                  cap(1, 1, 0, 0, 1) > .8f && cap(1, 0, 1, 1, 1) > cap(1, 0, 1, 0, 1) &&
                  cap(1, 1, 1, 1, 1) > cap(1, 1, 1, 1, .2f),
              "snow sits on open sprays and root ledges, leaving undersides and upright bark bare");
        Check(std::abs(tour::snow::PowderDepth(1650, 2500) - 1.27f) < 1e-5f &&
                  std::abs(tour::snow::PowderDepth(1650, 4200) - .98f) < 1e-5f &&
                  tour::snow::PowderDepth(1650, 3700) > tour::snow::PowderDepth(1650, 4200),
              "sheltered powder is thicker and fits signed track centimetres");
        Check(
            tour::snow::TerrainSnowCover(1650, 2500, .50f) == 1 &&
                tour::snow::TerrainSnowCover(1650, 2500, .10f) == 0 &&
                tour::snow::TerrainSnowCover(1650, 2500, .32f) > .75f &&
                tour::snow::TerrainSnowCover(1650, 4100, .32f) < .5f &&
                tour::snow::TerrainSnowCover(1650, 4100, .50f) > .9f &&
                tour::snow::TerrainSnowCover(1650, 4100, .10f) == 0,
            "cliff shelves hold snow, with more exposed rock at the summit and on vertical walls");
    }
    {
        auto field = MakeField(.0f);
        field.meta.heightR16 = true;
        for (auto& tile : field.tiles)
            tile.resize(field.meta.HeightBytes());
        glm::vec3 hit{};
        using editor::SceneTerrain;
        Check(SceneTerrain::intersect(field, {0, 2500, 0}, {0, -1, 0}, 3000, hit) &&
                  Near(hit.y, -40),
              "vertical terrain pick from above height bounds");
        Check(!SceneTerrain::intersect(field, {0, 100, 0}, {0, -1, 0}, 100, hit),
              "foreground mesh limits terrain picking");
        Check(!SceneTerrain::intersect(field, {-3000, 50, 0}, {0, -1, 0}, 1000, hit),
              "outside pick misses rather than clamping to edge");
        const glm::vec3 eye(-900, 200, 0);
        const glm::vec2 start(-500, 0), end(1500, 0);
        Check(!SceneTerrain::crossesRidge(field, eye, start, end, 12),
              "fast brush movement on visible ground stays continuous");
        auto ridge = field;
        for (int z = 62; z <= 66; ++z)
            SceneTerrain::set(ridge, z * 128 + 52, 65535);
        Check(SceneTerrain::crossesRidge(ridge, eye, start, end, 12) &&
                  !SceneTerrain::crossesRidge(ridge, eye, start, end, 1100),
              "landscape brushes break across a hidden valley unless footprints overlap");
        SceneTerrain stroke;
        stroke.width = 128;
        for (int z = 62; z <= 66; ++z)
            stroke.before.emplace(z * 128 + 52, 0);
        const auto direction = glm::normalize(glm::vec3(720, -240, 0));
        glm::vec3 pristine{}, live{}, anchored{};
        Check(SceneTerrain::intersect(field, eye, direction, 1000, pristine) &&
                  SceneTerrain::intersect(ridge, eye, direction, 1000, live) &&
                  SceneTerrain::intersect(ridge, eye, direction, 1000, anchored, &stroke) &&
                  glm::distance(pristine, live) > 5 && anchored == pristine &&
                  !SceneTerrain::crossesRidge(ridge, eye, start, end, 12, &stroke),
              "sculpt ray and hidden ridge test ignore self-displacement across a tile seam");
        // An onion skin compares with the initial sample, so a return to
        // the starting height disappears even if the dab touched it twice.
        stroke.before.emplace(62 * 128 + 53, 400);
        stroke.before.emplace(62 * 128 + 54, 0);
        int up = 0, down = 0;
        auto inspectStroke = [&](glm::vec3 now, float old, int steps) {
            up += steps > 0;
            down += steps < 0;
            Check((now.y > old) == (steps > 0) && (now.y < old) == (steps < 0),
                  "onion direction agrees with the original height");
            Check(Near(now.y, smvk::terrain::SampleHeight(ridge, now.x, now.z)),
                  "onion centered on the current heightfield texel");
        };
        stroke.visitStrokeChanges(ridge, inspectStroke);
        Check(up == 5 && down == 1, "onion ignores unchanged samples across a seam");
        stroke.before.clear();
        stroke.visitStrokeChanges(ridge, inspectStroke);
        Check(up == 5 && down == 1, "onion disappears as soon as the stroke ends");
        Check(SceneTerrain::intersect(ridge, eye, direction, 1000, anchored, &stroke) &&
                  anchored == live &&
                  SceneTerrain::crossesRidge(ridge, eye, start, end, 12, &stroke),
              "the next stroke sees the committed ridge");
        const auto old = SceneTerrain::set(field, 32, 65535);
        Check(old == 0 && Near(smvk::terrain::GlobalH01At(field, 32, 0), 1) &&
                  Near(smvk::terrain::GlobalH01At(field, 31, 0), 0),
              "R16 stamp crosses height tile boundary");
        Check(SceneTerrain::set(field, 32, old) == 65535 &&
                  Near(smvk::terrain::GlobalH01At(field, 32, 0), 0),
              "restoring a terrain stroke is exact");
        // Cursor and writer share one non-mutating footprint. The edge
        // samples here span four distinct R16 pages.
        using editor::brush::SculptDab;
        SculptDab dab{{0, -40, 0}, 32.f, 1.f, 0, false, 0, {}};
        std::vector<SculptDab::Change> changes;
        auto inspect = [&](const auto& source) {
            changes.clear();
            dab.visit(source, [&](auto change) { changes.push_back(change); });
            return changes.size();
        };
        Check(inspect(field) == 4 && changes.front().index == 63 * 128 + 63 &&
                  changes.back().index == 64 * 128 + 64 && changes.front().position.x == -16 &&
                  changes.back().position.z == 16 &&
                  changes.front().after > changes.front().before &&
                  Near(smvk::terrain::GlobalH01At(field, 63, 63), 0),
              "sculpt cursor predicts four raised samples without writing");
        dab.strength = .001f;
        Check(inspect(field) == 0, "sub-quantum pressure never advertises a change");
        dab.strength = 1.f;
        dab.eraser = true;
        Check(inspect(field) == 0, "eraser saturates at the terrain floor");
        dab.eraser = false;
        dab.tip.depth = 1.f;
        dab.tip.imbed = 1.1f;
        Check(inspect(field) == 0, "depth mask excludes protected samples from cursor");
        auto plateau = field;
        for (int j = 60; j < 69; ++j)
            for (int i = 60; i < 69; ++i)
                SceneTerrain::set(plateau, j * 128 + i, 32768);
        dab.hit = {16, 170, 16};
        dab.radius = 64;
        dab.operation = 1;
        dab.tip = {};
        dab.tip.profile = tour::brush::Profile::Crease;
        inspect(plateau);
        bool raised = false, lowered = false;
        for (const auto& c : changes) {
            raised |= c.after > c.before;
            lowered |= c.after < c.before;
        }
        Check(raised && lowered, "crease preview distinguishes banks from the cut");
        // On a coarse island, just reaching the closest sample can still
        // round a useful additive stroke all the way down to zero.
        using editor::brush::SculptGrid;
        plateau.meta.range = 5120;
        dab = {{0, 0, 0}, 3.f, .12f, 0, false, 0, {}};
        auto fit = [&](bool enabled) {
            const SculptGrid grid(plateau.meta, 3.f, dab.tip, dab.operation, enabled);
            dab.radius = grid.radius;
            return grid;
        };
        Check(Near(fit(false).radius, 25.6f) && !inspect(plateau),
              "legacy footprint loses all four taps at a grid corner");
        const auto grid = fit(true);
        Check(Near(grid.radius, std::sqrt(2.f) * 32.f) && inspect(plateau) == 4 &&
                  Near(grid.quantum, 5120.f / 65535.f),
              "grid fit reaches the half-force core across four tiles");
        Check(Near(SculptGrid(plateau.meta, 91.f, dab.tip, 0, true).radius, 91.f),
              "grid fit preserves larger brushes");
        dab.tip.alpha = std::make_shared<tour::brush::Alpha>();
        Check(!inspect(plateau), "fit never bypasses a black alpha");
        dab.tip.alpha.reset();
        dab.strength = .01f;
        Check(!inspect(plateau), "fit never boosts weak pressure");
        dab.strength = .12f;
        dab.tip.profile = tour::brush::Profile::Crease;
        dab.tip.focus = .1f;
        dab.operation = 1;
        Check(fit(true).radius > grid.radius && inspect(plateau) == 4 &&
                  changes[0].before > changes[0].after,
              "narrow crease still cuts at cell corners");
        dab.tip = {};
        dab.operation = 4;
        dab.tip.width = .65f;
        Check(!fit(true).limited && dab.radius > grid.radius && inspect(plateau),
              "rake fits the tooth width");
        dab.tip.teeth = 24;
        Check(fit(true).limited && dab.radius == 256, "grid fit limits extreme rake expansion");
        const auto jump = editor::StampSegment::spacing(930, .5f, 64);
        const auto shortDrag = editor::StampSegment::spacing(2.6f, .5f, 64);
        Check(jump.count == 64 && Near(jump.count * jump.step, 930) && shortDrag.count == 5 &&
                  Near(shortDrag.step, .5f),
              "bounded stroke reaches the cursor and short drags retain their remainder");
        // Brush dabs straddling four tiles must update a contiguous R16
        // region (including its unmodified interior) and nothing outside.
        auto dst = field;
        SceneTerrain scene;
        scene.width = 128;
        {
            // Include a zero override (different from no override), replace
            // existing samples and insert new ones at the ends and in a gap.
            scene.edited = {{5, 0}, {10, 300}, {11, 42}, {16, 16}};
            const auto prior = scene.edited;
            Check(scene.hasOverride(5) && !scene.hasOverride(4) && !scene.hasOverride(99),
                  "sparse height membership");
            const editor::TerrainChange patch[] = {{0, 100, 5, false},
                                                   {5, 0, 7, true},
                                                   {9, 300, 65535, false},
                                                   {11, 42, 0, true},
                                                   {25, 100, 11, false}};
            scene.applyOverrides(patch, true);
            const auto current = scene.edited;
            Check(current ==
                      std::vector<SceneTerrain::Sample>{
                          {0, 5}, {5, 7}, {9, 65535}, {10, 300}, {11, 0}, {16, 16}, {25, 11}},
                  "merge sorted height overrides");
            scene.applyOverrides(patch, false);
            Check(scene.edited == prior, "restore replaced heights and erase new ones on undo");
            scene.applyOverrides(patch, true);
            Check(scene.edited == current, "redo retains exact sparse height ordering");
        }
        std::vector<uint16_t> upload;
        using tour::terrain_lod::CopyHeightEdit;
        using tour::terrain_lod::HeightEdit;
        scene.paint(field, 31 * 128 + 31, 0);
        Check(scene.dirtyHeights.empty(), "unchanged samples do not publish");
        for (unsigned z = 31; z <= 32; ++z)
            for (unsigned x = 31; x <= 33; ++x)
                if (x != 32 || z != 31)
                    scene.paint(field, z * 128 + x, uint16_t(1000 + z * 128 + x));
        SceneTerrain::set(field, 32 * 128 + 34, 65535);
        const auto dirty = scene.dirtyHeights;
        Check(dirty.x0 == 31 && dirty.z0 == 31 && dirty.x1 == 34 && dirty.z1 == 33 &&
                  CopyHeightEdit(field, dst, dirty, upload) &&
                  upload == std::vector<uint16_t>({4999, 0, 5001, 5127, 5128, 5129}) &&
                  Near(smvk::terrain::GlobalH01At(dst, 34, 32), 0),
              "odd-width height update crosses tile corners and preserves neighboring samples");
        scene.dirtyHeights = {};
        scene.paint(field, 32 * 128 + 33, 0);
        Check(CopyHeightEdit(field, dst, scene.dirtyHeights, upload) &&
                  upload == std::vector<uint16_t>{0} &&
                  Near(smvk::terrain::GlobalH01At(dst, 33, 32), 0) &&
                  smvk::terrain::GlobalH01At(dst, 31, 31) > 0,
              "single-sample undo publishes without erasing prior updates");
        Check(!CopyHeightEdit(field, dst, {}, upload) &&
                  !CopyHeightEdit(field, dst, {127, 0, 129, 1}, upload),
              "empty or out-of-range updates are refused");
        dst.meta.range *= 2.f;
        Check(!CopyHeightEdit(field, dst, dirty, upload),
              "changed height mapping requires rebuild");
        const HeightEdit corner{102, 102, 103, 103};
        Check(corner.touches(0, 0, 102.4f, 2) && corner.touches(1, 0, 102.4f, 2) &&
                  corner.touches(0, 1, 102.4f, 2) && corner.touches(1, 1, 102.4f, 2) &&
                  !corner.touches(2, 1, 102.4f, 2) &&
                  HeightEdit{105, 50, 106, 51}.touches(0, 0, 102.4f, 2) &&
                  !HeightEdit{106, 50, 107, 51}.touches(0, 0, 102.4f, 2),
              "fractional block boundaries include the complete bilinear halo");
    }
    using namespace smvk::terrain;

    {
        using namespace tour::worldchannels;
        constexpr auto full = Resolution::Full, half = Resolution::Half,
                       quarter = Resolution::Quarter;
        constexpr uint32_t side = 8;
        std::vector<uint8_t> src(side * side * 4);
        for (size_t i = 0; i < src.size(); i += 4) {
            src[i] = 37;
            src[i + 1] = 99;
            src[i + 2] = 148;
            src[i + 3] = 255;
        }
        src[1] = 0;
        src[3] = 0;
        for (auto e : {full, half, quarter})
            for (auto d : {full, half, quarter})
                for (auto a : {full, half, quarter}) {
                    TerrainMeta m;
                    auto& p = m.resolution;
                    p.overrides[size_t(Surface::Ecotope)] = e;
                    p.overrides[size_t(Surface::Density)] = d;
                    p.overrides[size_t(Surface::Coverage)] = a;
                    const auto layout = p.Textures(side);
                    const auto pixels = [](auto r) {
                        return (side / unsigned(r)) * (side / unsigned(r));
                    };
                    const auto size = 2 * pixels(e) + pixels(d) + pixels(a);
                    const auto payload = terraincook::CookMasks(src, side, p);
                    Check(layout.Bytes() == size && payload.size() == size, "mask.exact-bytes");
                    // Independent address and reduction oracle. Include nonconstant
                    // texels, density exclusions, holes and complementary overshoot.
                    auto varied = src;
                    for (size_t i = 0; i < varied.size(); ++i)
                        varied[i] = uint8_t((i * 97 + i / 7) % 256);
                    varied[5] = varied[11] = 0;
                    std::vector<uint8_t> expected(size);
                    const unsigned steps[]{unsigned(e), unsigned(d), unsigned(e), unsigned(a)};
                    for (unsigned c = 0; c < 4; ++c) {
                        const auto step = steps[c];
                        for (unsigned z = 0; z < side; z += step)
                            for (unsigned x = 0; x < side; x += step) {
                                unsigned total = 0, minimum = 255;
                                for (unsigned j = z; j < z + step; ++j)
                                    for (unsigned i = x; i < x + step; ++i) {
                                        const unsigned v = varied[(j * side + i) * 4 + c];
                                        total += v;
                                        minimum = std::min(minimum, v);
                                    }
                                const auto offset = p.MaskOffsets(x, z, side);
                                auto value = (total + step * step / 2) / (step * step);
                                if (c == 3 || (c == 1 && !minimum))
                                    value = minimum;
                                if (c == 2 && step > 1)
                                    value = std::min(value, 255u - expected[offset[0]]);
                                expected[offset[c]] = uint8_t(value);
                            }
                    }
                    Check(terraincook::CookMasks(varied, side, p) == expected,
                          "mask.packed-reduction-bytes");
                    Check(layout.count == (e == d && d == a ? 1
                                           : d == a         ? 2
                                                            : 3) &&
                              (layout.count != 1 ||
                               layout.planes[0].format == TextureFormat::RGBA8_UNorm),
                          "mask.texture-groups");
                    if (e == full && d == full && a == full)
                        Check(payload == src, "mask.full-identity");
                    std::vector<std::vector<uint8_t>> tiles{payload};
                    MaskSet masks{&tiles, 1, side};
                    const tour::WorldMaskGrid map{&tiles, 1, side, {}, p};
                    Check(map.Valid(), "mask.runtime-map-layout");
                    m.originX = m.originZ = -4;
                    bool ok = true;
                    for (unsigned z = 0; z < side; ++z)
                        for (unsigned x = 0; x < side; ++x) {
                            auto v = SampleMaskBytes(
                                masks, m, float(side), float(x) - 3.5f, float(z) - 3.5f);
                            ok &= v == map.Texel(x, z) && v.r == 37 && v.b == 148 &&
                                  v.g == (std::max(x, z) < unsigned(d) ? 0 : 99) &&
                                  v.a == (std::max(x, z) < unsigned(a) ? 0 : 255);
                        }
                    Check(ok, "mask.lanes-and-conservative-filter");
                }
        ResolutionProfile r;
        r.world = half;
        auto y = terraincook::CookHeights(src, side, r);
        terraincook::PackHeightTexture(y);
        TerrainHField f;
        f.meta.heightR16 = true;
        f.meta.worldSize = f.meta.hTileSize = 8;
        f.meta.hRes = side / 2;
        f.tiles.push_back(y);
        Check(f.valid() && y.size() == r.HeightTexture(side).Bytes() &&
                  f.meta.ReadHeight(y.data(), 0) == 37 * 256 + 74 &&
                  Near(GlobalH01At(f, 1, 0), (37 * 256 + 99) / 65535.f, 1e-6f),
              "height.r16-average");
    }
    // valid() gates on 16 tiles x hRes^2 RGBA8.
    {
        TerrainHField f = MakeField(0.5f);
        Check(f.valid(), "hfield.valid-full");
        f.tiles.pop_back();
        Check(!f.valid(), "hfield.valid-rejects-short");
    }
    // Constant field samples exactly (1-LSB tolerance).
    {
        TerrainHField f = MakeField(0.25f);
        Check(Near(SampleH01(f, 0.0f, 0.0f), 0.25f, 1e-4f), "hfield.const-center");
        Check(Near(SampleH01(f, -2048.0f, -2048.0f), 0.25f, 1e-4f), "hfield.const-corner");
        Check(Near(SampleHeight(f, 100.0f, -300.0f), -40.0f + 0.25f * 420.0f, 0.05f),
              "hfield.const-world");
        const glm::vec3 n = SampleNormal(f, 0.0f, 0.0f);
        Check(Near(n.x, 0) && Near(n.y, 1) && Near(n.z, 0), "hfield.const-normal-up");
    }
    // Per-tile constants: tile select maps world -> right tile.
    {
        TerrainHField f = MakeField(0.0f);
        for (uint32_t tz = 0; tz < 4; ++tz)
            for (uint32_t tx = 0; tx < 4; ++tx) {
                uint8_t r = 0, g = 0;
                EncodeRG16(float(tz * 4 + tx) / 15.0f, r, g);
                auto& t = f.tiles[tz * 4 + tx];
                for (size_t i = 0; i < 32 * 32; ++i) {
                    t[i * 4] = r;
                    t[i * 4 + 1] = g;
                }
            }
        // Tile (2,1) center: x=-2048+2.5*1024=512, z=-2048+1.5*1024=-512.
        Check(Near(SampleH01(f, 512.0f, -512.0f), 6.0f / 15.0f, 1e-3f), "hfield.tile-select");
        // Outside the world clamps to the edge tile, not OOB.
        Check(Near(SampleH01(f, -99999.0f, 99999.0f), SampleH01(f, -2048.0f, 2047.0f), 1e-6f),
              "hfield.clamp-edge");
    }
    // H-tile boundaries must interpolate between texels from adjacent
    // tiles (the same values sampled by the GPU height atlas and placement).
    {
        TerrainHField f = MakeField(0.0f);
        for (size_t i = 0; i < f.tiles[1].size(); i += 4) {
            f.tiles[1][i] = 255;
            f.tiles[1][i + 1] = 255;
        }
        const float seamX = f.meta.originX + f.meta.hTileSize;
        const float seamZ = f.meta.originZ + 4.5f * (f.meta.hTileSize / float(f.meta.hRes));
        Check(Near(SampleH01(f, seamX, seamZ), 0.5f, 1e-4f), "hfield.cross-tile-bilinear-mid");
        Check(SampleH01(f, seamX - 1.0f, seamZ) < 0.5f && SampleH01(f, seamX + 1.0f, seamZ) > 0.5f,
              "hfield.cross-tile-continuity");
    }
    // Bilinear: horizontal ramp inside one tile, sampled at a texel center
    // (exact) and halfway between centers (average).
    {
        TerrainHField f = MakeField(0.0f);
        auto& t = f.tiles[0];
        for (uint32_t py = 0; py < 32; ++py)
            for (uint32_t px = 0; px < 32; ++px) {
                uint8_t r = 0, g = 0;
                EncodeRG16(float(px) / 31.0f, r, g);
                const size_t o = (size_t(py) * 32 + px) * 4;
                t[o] = r;
                t[o + 1] = g;
            }
        // Tile 0 spans x in [-2048,-1024); texel = 1024/32 = 32m.
        // Texel 7 center: x = -2048 + 7.5*32 = -1808.
        Check(Near(SampleH01(f, -1808.0f, -2000.0f), 7.0f / 31.0f, 2e-3f),
              "hfield.bilinear-center-exact");
        // Halfway between texel 7 and 8 centers: x = -2048 + 8*32 = -1792.
        Check(Near(SampleH01(f, -1792.0f, -2000.0f), 7.5f / 31.0f, 2e-3f),
              "hfield.bilinear-mid-average");
    }
    // TileMinMax on a constant tile.
    {
        TerrainHField f = MakeField(0.75f);
        float mn = 0, mx = 0;
        TileMinMax(f.tiles[5], 32, -40.0f, 420.0f, mn, mx);
        Check(Near(mn, -40.0f + 0.75f * 420.0f, 0.1f) && Near(mx, mn, 0.01f),
              "hfield.minmax-const");
    }
    // Meta text (engine convention: key=value lines, '#' comments): accept
    // the generator schema, reject mutations.
    {
        TerrainMeta m;
        std::string err;
        const char* good = "baseY=-40.0\nrange=420.0\nworldSize=4096.0\n"
                           "originX=-2048.0\noriginZ=-2048.0\nhTileSize=1024.0\n"
                           "hRes=1024\ngBlock=256.0\npacking=rg16\n";
        Check(ParseTerrainMetaText(good, m, err), "hfield.meta-good");
        {
            using namespace tour::worldchannels;
            using B = PaletteBank;
            using K = PaletteKey;
            TerrainMeta painted, loaded;
            const std::string doc = std::string(good) +
                                    "resolution.surface.ecotope=half\n"
                                    "palette.water.base=0000FF,0.5\n"
                                    "palette.water.red=FF0000,1.5\n"
                                    "palette.water.blue=00FF00,2\n"
                                    "palette.simulation.blue=0.9,0.1,0.5,0.75\n";
            Check(ParseTerrainMetaText(doc, painted, err) && !m.palette.Active() &&
                      painted.palette.Varies(B::Water) && !painted.palette.Enabled(B::Grass) &&
                      painted.palette.words[0] == 0x20ff0000u && painted.palette.words[15] == 17u,
                  "palette.packed-rgba-and-bank-flags");
            const auto& p = painted.palette;
            const auto mixed = p.Blend(B::Water, p.Weights(.25f, .5f));
            Check(Near(mixed.x, .25f) && Near(mixed.y, .5f) && Near(mixed.z, .25f) &&
                      Near(mixed.w, 1.5f, .008f),
                  "palette.blend-in-linear-space");
            auto normalized = p.Blend(B::Water, p.Weights(1.f, 1.f));
            Check(Near(normalized.r, .5f) && Near(normalized.g, .5f) && Near(normalized.b, 0.f),
                  "palette.oversubscribed-weights");
            WorldPalette uniform;
            for (auto k : {K::Base, K::Red, K::Blue})
                uniform.Set(B::Water, k, {.5f, .5f, .5f, 1.f});
            Check(!uniform.Varies(B::Water) &&
                      Near(uniform.Blend(B::Water, {1, 0, 0}).r, .21586f) &&
                      !uniform.Set(B::Grass, K::Red, {0, 0, 1, 3}),
                  "palette.uniform-srgb-decode");
            std::vector<uint8_t> blob;
            std::vector<float> mm(32);
            SerializeTerrainMeta(painted, mm.data(), blob);
            Check(blob.size() == TerrainMetaBlobSize(4) + 6 + 64 && blob[3] == '4' &&
                      ParseTerrainMetaBlob(blob, loaded, mm) && loaded.palette == p &&
                      loaded.resolution == painted.resolution,
                  "palette.trm4-roundtrip");
            blob.back() = 1;
            Check(!ParseTerrainMetaBlob(blob, loaded, mm), "palette.reject-reserved-bank");
            blob.pop_back();
            Check(!ParseTerrainMetaBlob(blob, loaded, mm), "palette.reject-truncated-table");
            SerializeTerrainMeta(m, mm.data(), blob);
            Check(ParseTerrainMetaBlob(blob, loaded, mm) && !loaded.palette.Active() &&
                      blob[3] == '3',
                  "palette.legacy-clears-overrides");
            for (const auto* oldKey : {"water.meadow", "water.heath", "water.wetland"}) {
                WorldPalette empty;
                uint32_t seen = 0;
                Check(!ParsePaletteRow(empty, seen, oldKey, "123456,1"), "palette.reject-alias");
            }
            for (const auto* bad : {"water.base=123456,1",
                                    "water.red=0000GG,1",
                                    "soil.base=123456,1",
                                    "water.other=232323,1",
                                    "grass.red=778899,nan",
                                    "ground.red=AABBCC,1.1",
                                    "simulation.red=0.1,0.2,0.3",
                                    "simulation.red=1,0,0,1,2",
                                    "grass.base=123456,0.5x"})
                Check(!ParseTerrainMetaText(doc + "palette." + bad + "\n", loaded, err),
                      "palette.reject-invalid");
            tour::TerrainSource source;
            source.hasTerrain = true;
            source.hfield.meta = painted;
            auto& meta = source.hfield.meta;
            meta.gBlock = meta.worldSize;
            std::vector<uint8_t> mask(256 * 256 * 4, 255);
            for (size_t i = 0; i < mask.size(); i += 4)
                mask[i] = 0;
            source.masks.push_back(terraincook::CookMasks(mask, 256, meta.resolution));
            const auto sim = source.SamplePalette(B::Simulation, 0.f, 0.f);
            Check(sim && Near(sim->r, .9f, .003f) && Near(sim->g, .1f, .003f) &&
                      Near(sim->b, .5f, .003f) && Near(sim->a, .75f, .003f) &&
                      !source.SamplePalette(B::Simulation, 2048.f, 0.f) &&
                      !source.SamplePalette(B::Grass, 0.f, 0.f) &&
                      !source.SamplePalette(B::Water, std::nanf(""), 0.f),
                  "palette.cpu-simulation-samples-mixed-resolution");
        }
        {
            using namespace tour::worldchannels;
            TerrainMeta scaled, loaded;
            const auto doc =
                std::string(good) +
                "resolution.world=half\n"
                "resolution.surface.ecotope=quarter\nresolution.terrain.coverage=full\n";
            Check(ParseTerrainMetaText(doc, scaled, err) && scaled.hRes == 512 &&
                      scaled.resolution.Cells(Surface::Ecotope, 256) == 64 &&
                      scaled.resolution.Cells(Surface::Coverage, 256) == 256,
                  "profile.override");
            std::vector<uint8_t> blob;
            std::vector<float> mm(32);
            SerializeTerrainMeta(scaled, mm.data(), blob);
            Check(ParseTerrainMetaBlob(blob, loaded, mm) &&
                      loaded.resolution == scaled.resolution && loaded.heightR16 &&
                      loaded.hRes == 512,
                  "profile.blob");
            blob.back() = 3;
            Check(!ParseTerrainMetaBlob(blob, loaded, mm), "profile.reject-corrupt-divisor");
            for (const auto* bad : {"world=full", "terrain.height=third", "unknown=quarter"})
                Check(!ParseTerrainMetaText(doc + "resolution." + bad + "\n", scaled, err),
                      "profile.reject-duplicate-unknown-invalid");
        }
        Check(Near(m.baseY, -40.0f, 1e-5f) && Near(m.range, 420.0f, 1e-5f) &&
                  Near(m.originX, -2048.0f, 1e-4f) && m.hRes == 1024u && m.packingRg16,
              "hfield.meta-values");
        const char* unknown = "baseY=-40.0\nrange=420.0\nworldSize=4096.0\n"
                              "originX=-2048.0\noriginZ=-2048.0\nhTileSize=1024.0\n"
                              "hRes=1024\ngBlock=256.0\npacking=rg16\noops=1\n";
        Check(!ParseTerrainMetaText(unknown, m, err), "hfield.meta-reject-unknown");
        const char* badRes = "baseY=-40.0\nrange=420.0\nworldSize=4096.0\n"
                             "originX=-2048.0\noriginZ=-2048.0\nhTileSize=1024.0\n"
                             "hRes=512\ngBlock=256.0\npacking=rg16\n";
        Check(!ParseTerrainMetaText(badRes, m, err), "hfield.meta-reject-hres");
        const char* badPack = "baseY=-40.0\nrange=420.0\nworldSize=4096.0\n"
                              "originX=-2048.0\noriginZ=-2048.0\nhTileSize=1024.0\n"
                              "hRes=1024\ngBlock=256.0\npacking=ra16\n";
        Check(!ParseTerrainMetaText(badPack, m, err), "hfield.meta-reject-packing");
        const char* missing = "baseY=-40.0\nrange=420.0\n";
        Check(!ParseTerrainMetaText(missing, m, err), "hfield.meta-reject-missing");
        // '#' comments and blank lines are tolerated (the .material convention).
        const char* withComment = "# generated terrain\nbaseY=-40.0\n\nrange=420.0\n"
                                  "worldSize=4096.0\noriginX=-2048.0\noriginZ=-2048.0\n"
                                  "hTileSize=1024.0\nhRes=1024\ngBlock=256.0\npacking=rg16\n";
        Check(ParseTerrainMetaText(withComment, m, err), "hfield.meta-comment-ok");
        Check(!ParseTerrainMetaText(std::string(good) + "junk-without-equals\n", m, err),
              "hfield.meta-reject-badline");
        // Layout invariants: worldSize must divide into whole H-tiles
        // (hTileSize) and G-blocks (gBlock). A non-integer grid fails
        // closed; a scaled-but-integer grid is accepted (the old fixed
        // 4x4/16x16 gate is gone).
        const char* badHGrid = "baseY=-40\nrange=420\nworldSize=5000\noriginX=-2048\n"
                               "originZ=-2048\nhTileSize=1024\nhRes=1024\ngBlock=256\n"
                               "packing=rg16\n"; // 5000/1024 not whole
        Check(!ParseTerrainMetaText(badHGrid, m, err), "hfield.meta-reject-noninteger-hgrid");
        const char* badSGrid = "baseY=-40\nrange=420\nworldSize=4096\noriginX=-2048\n"
                               "originZ=-2048\nhTileSize=1024\nhRes=1024\ngBlock=300\n"
                               "packing=rg16\n"; // 4096/300 not whole
        Check(!ParseTerrainMetaText(badSGrid, m, err), "hfield.meta-reject-noninteger-sgrid");
        const char* scaled = "baseY=-40\nrange=420\nworldSize=8192\noriginX=-2048\n"
                             "originZ=-2048\nhTileSize=2048\nhRes=1024\ngBlock=512\n"
                             "packing=rg16\n";
        Check(ParseTerrainMetaText(scaled, m, err) && Near(m.worldSize, 8192.0f, 1e-3f),
              "hfield.meta-accept-scaled-world");
        const char* tooBig = "baseY=-40\nrange=420\nworldSize=40960\noriginX=-2048\n"
                             "originZ=-2048\nhTileSize=1024\nhRes=1024\ngBlock=256\n"
                             "packing=rg16\n"; // 40 km + 960 m: past the limit
        Check(!ParseTerrainMetaText(tooBig, m, err), "hfield.meta-reject-world-too-large");
        const char* overflow = "baseY=1e999\nrange=420\nworldSize=4096\noriginX=-2048\n"
                               "originZ=-2048\nhTileSize=1024\nhRes=1024\ngBlock=256\n"
                               "packing=rg16\n";
        Check(!ParseTerrainMetaText(overflow, m, err), "hfield.meta-reject-nonfinite");
    }
    // Naming helpers match the generator.
    Check(HTileName(0, 0) == "h_00_00", "hfield.name-h");
    Check(STileName(15, 3) == "m_15_03", "hfield.name-m");
    Check(std::string(kTerrainMetaBlobPath) == "terrain/meta", "hfield.name-meta");

    // Meta blob round-trip (the runtime form).
    {
        TerrainMeta m;
        m.baseY = -40.0f;
        m.range = 420.0f;
        m.worldSize = 4096.0f;
        m.originX = -2048.0f;
        m.originZ = -2048.0f;
        m.hTileSize = 1024.0f;
        m.hRes = 1024;
        m.gBlock = 256.0f;
        std::vector<float> mm(16 * 2);
        for (int i = 0; i < 16; ++i) {
            mm[i * 2] = -40.0f + float(i);
            mm[i * 2 + 1] = -40.0f + float(i) + 10.0f;
        }
        std::vector<uint8_t> blob;
        SerializeTerrainMeta(m, mm.data(), blob);
        Check(blob.size() == TerrainMetaBlobSize(4), "hfield.metablob-size");
        TerrainMeta back;
        std::vector<float> mmBack;
        Check(ParseTerrainMetaBlob(blob, back, mmBack), "hfield.metablob-parse");
        Check(Near(back.baseY, -40.0f, 1e-6f) && Near(back.range, 420.0f, 1e-5f) &&
                  back.hRes == 1024u,
              "hfield.metablob-values");
        Check(mmBack.size() == 32 && Near(mmBack[7 * 2], -33.0f, 1e-5f) &&
                  Near(mmBack[7 * 2 + 1], -23.0f, 1e-5f),
              "hfield.metablob-minmax");
        blob[0] ^= 0xFF; // corrupt magic
        Check(!ParseTerrainMetaBlob(blob, back, mmBack), "hfield.metablob-reject-magic");
        // ::tour::World-size-driven layout: a NON-default grid round-trips (the old
        // fixed 4x4/16x16 gate is gone); a non-integer grid is rejected.
        {
            TerrainMeta scaled = m;
            scaled.worldSize = 8192.0f;
            scaled.hTileSize = 2048.0f; // 4x4 H-tiles
            scaled.gBlock = 512.0f;     // 16x16 S-tiles
            std::vector<float> mm2(16 * 2, 1.0f);
            std::vector<uint8_t> scaledBlob;
            SerializeTerrainMeta(scaled, mm2.data(), scaledBlob);
            Check(ParseTerrainMetaBlob(scaledBlob, back, mmBack) && back.worldSize == 8192.0f &&
                      mmBack.size() == 32,
                  "hfield.metablob-accept-scaled-world");
            TerrainMeta bad = m;
            bad.hTileSize = 1000.0f; // 4096/1000 is not a whole H-tile count
            std::vector<uint8_t> badBlob;
            SerializeTerrainMeta(bad, mm.data(), badBlob);
            Check(!ParseTerrainMetaBlob(badBlob, back, mmBack),
                  "hfield.metablob-reject-noninteger-grid");
            bad = m;
            bad.originX = std::numeric_limits<float>::infinity();
            SerializeTerrainMeta(bad, mm.data(), badBlob);
            Check(!ParseTerrainMetaBlob(badBlob, back, mmBack), "hfield.metablob-reject-nonfinite");
        }
    }

    // Pak layer: SMP7 Terrain round-trip + the one-canonical-path gate
    // (forged SMP6/SMP5 images fail closed).
    {
        using namespace smvk;
        // SMP7 writer with one Terrain blob re-opens with the blob visible.
        ::tour::PakWriter w;
        std::vector<uint8_t> payload(64, 0xAB);
        Check(w.AddBlob(::tour::PakAssetKind::Terrain, "terrain/h_00_00", payload),
              "hfield.pak-add-terrain");
        std::vector<uint8_t> image = w.Finalize();
        std::string perr;
        auto reader = ::tour::PakReader::Open(image, perr);
        Check(reader.has_value(), "hfield.pak-smp7-open");
        if (reader) {
            Check(reader->BlobsOfKind(::tour::PakAssetKind::Terrain).size() == 1,
                  "hfield.pak-smp7-terrain-visible");
        }
        // ONE CANONICAL PATH: forge older-epoch images (SMP6 and SMP5
        // magics, CRC fixed so the magic gate is the ONLY difference) —
        // both must fail closed. The SMP6-era legacy-terrain-empty
        // acceptance is dead; every stale pak recooks from zero.
        auto forgeEpoch =
            [](const std::vector<uint8_t>& src, uint32_t magic, uint32_t footerMagic) {
                std::vector<uint8_t> img = src;
                memcpy(img.data() + 0, &magic, 4);
                const size_t fOff = img.size() - 24;
                memcpy(img.data() + fOff + 20, &footerMagic, 4);
                const uint32_t crc = ::tour::PakCrc32(img.data(), fOff + 16);
                memcpy(img.data() + fOff + 16, &crc, 4);
                return img;
            };
        {
            const uint32_t kSmp7 = 0x37504D53; // "SMP7" LE (dead epoch - the SMP8 paged break)
            const uint32_t kKpm7 = 0x374D504B; // "KPM7" LE
            std::string lerr;
            Check(!::tour::PakReader::Open(forgeEpoch(image, kSmp7, kKpm7), lerr),
                  "hfield.pak-smp7-rejected");
        }
        {
            const uint32_t kSmp6 = 0x36504D53; // "SMP6" LE (dead epoch)
            const uint32_t kKpm6 = 0x364D504B; // "KPM6" LE
            std::string lerr;
            Check(!::tour::PakReader::Open(forgeEpoch(image, kSmp6, kKpm6), lerr),
                  "hfield.pak-smp6-rejected");
        }
        {
            const uint32_t kSmp5 = 0x35504D53; // "SMP5" LE (dead epoch)
            const uint32_t kKpm5 = 0x354D504B; // "KPM5" LE
            std::string lerr;
            Check(!::tour::PakReader::Open(forgeEpoch(image, kSmp5, kKpm5), lerr),
                  "hfield.pak-smp5-rejected");
        }
    }

    {
        using Lookup = tour::terrain_lod::SurfaceLookup;
        Lookup roots;
        roots.Reset(4);
        roots.Set(0, 0, 0, 8, 3);
        roots.Set(1, 0, 0, 4, 17);
        roots.Set(1, 4, 0, 2, 19);
        Check(roots.entries[0] == 3 && roots.entries[1] == (Lookup::Branch | 4) &&
                  roots.entries[2] == Lookup::Missing && roots.entries[4 + 3 * 8 + 3] == 17 &&
                  roots.entries[4 + 8 + 5] == 19 && roots.entries[4 + 8 + 6] == Lookup::Missing,
              "terrain.canopy-coarse-and-mixed-leaf-lookup");
        roots.Reset(4);
        Check(roots.entries.size() == 4 && roots.entries[1] == Lookup::Missing,
              "terrain.canopy-no-stale-leaves");
        using Fx = tour::WorldEffects;
        const std::string guid(32, 'b');
        const auto definition = nlohmann::json::parse(R"({
            "version":2, "waterLevel":29, "startHour":5.95, "daySeconds":312,
            "moonIntensity":7500, "exposureHighlightKey":0.725,
            "daylightHorizon":[0.5,0.75,1],
            "atmosphereScale":{"heightScale":2,"referenceY":100,"distanceScale":1.5},
            "ssr":true,"ssgi":true,"diffuseProbes":true,
            "weather":{"ecotopes":{"cliff":{"profile":"heavyStorm","temperatureC":4,"fogDensityScale":0.2,"sunScatterScale":0.5},"dunes":{"temperatureC":38,"openSunScatterScale":0.2,"openFogDensityScale":0.4,"daylightIblScale":3}},
                       "clearAirZones":[
                            {"center":[20,2,-10],"radii":[40,20,60],"fogScale":0.2,"aerialScale":0.3},
                            {"center":[20,2,-10],"radii":[20,10,30],"fogScale":0.6,"aerialScale":0.4}],
                       "heatPixels":4,"lapseRate":10,"nightCooling":8},
            "ecotopes":{"dunes":{"assets":"sand","mask":"red"},"cliff":{"assets":"powder","mask":"altitude"}},
            "assetPalettes":{"powder":{"altitudeLine":1650,
                "materials":{"water":"38a1b5,1.0","shallows":"95dab5,0.5"}},
                "sand":{"materials":{"water":"247582,1.0"}}},
            "clouds":{"coverage":[[0,128],[255,128]],"convection":[[255,0],[128,0]]},
            "wind":{"grid":[[[0,5],[0,5]],[[0,5],[0,5]]]},
            "procedurals":["bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"]})");
        auto bytes = Fx::Encode(definition, [&](const std::string& id) {
            Check(id == guid, "effects.resolve-by-guid");
            return tour::ProceduralGraph::Read(nlohmann::json::parse(R"({
                "version":1,"nodes":[
                    {"id":1,"type":"WaveSpray","xy":[0,0],"values":{"rate":450,"swell":1.75}},
                    {"id":2,"type":"GpuSprites","xy":[200,0]},
                    {"id":3,"type":"RiverSpray","values":{"radius":92,"rate":546}},
                    {"id":4,"type":"GpuLitSprites"}],
                "links":[[1,1,2,"source"],[2,3,4,"source"]]})"));
        });
        tour::PakWriter writer;
        Check(writer.AddBlob(tour::PakAssetKind::Terrain, Fx::Blob, bytes), "effects.write");
        auto image = writer.Finalize();
        std::string error;
        auto pak = tour::PakReader::Open(image, error);
        auto fx = Fx::Decode(pak->Payload(*pak->Find(tour::PakAssetKind::Terrain, Fx::Blob)));
        {
            // 256 distinct local programs. One shared graph straddles the
            // negative and positive tiles, and another comes from the biome.
            using Json = nlohmann::json;
            auto library = definition;
            library.erase("procedurals");
            const auto ambient = tour::ProceduralGraph::Read(Json::parse(R"({
                "version":1,"nodes":[
                    {"id":1,"type":"CameraBox","values":{"rate":32,"life":1}},
                    {"id":2,"type":"GpuLitSprites"}],"links":[[1,1,2,"source"]]})"));
            auto uid = [](int i) {
                std::string s = std::to_string(i);
                return std::string(32 - s.size(), '0') + s;
            };
            library["effectPalette"] = "sky";
            library["assetPalettes"]["sand"]["effectPalette"] = "dune";
            auto& palettes = library["effectPalettes"];
            palettes["sky"] = Json::array({uid(1)});
            palettes["dune"] = Json::array({uid(2)});
            palettes["unused"] = Json::array({uid(3)});
            auto& tiles = library["effectTiles"];
            tiles["size"] = 256;
            tiles["blend"] = 16;
            for (int i = 0; i < 256; ++i) {
                const auto name = std::to_string(i);
                palettes[name] = Json::array({uid(4), uid(5 + i)});
                tiles["tiles"].push_back({{"x", i - 1}, {"z", -1}, {"palette", name}});
            }
            size_t calls = 0;
            auto resolve = [&](const std::string&) {
                ++calls;
                return ambient;
            };
            auto test = Fx::Decode(Fx::Encode(library, resolve));
            Check(test.palettes.tiles.size() == 256 && test.palettes.assets.size() == 259 &&
                      calls == 259,
                  "effects.sparse-palette-dedup-and-skip-unused");
            tour::ProceduralFrame sample;
            tour::EffectEmitters playback;
            auto at = [&](float x, float heath) {
                sample.Clear();
                playback.Append(
                    test.palettes, {0, heath, 0, 0}, {{x, 0.f, -64.f}, {}}, .02f, sample);
            };
            auto active = [&] {
                return std::count_if(sample.Emitters().begin(),
                                     sample.Emitters().end(),
                                     [](const auto& e) { return e.life.z > 0; });
            };
            at(-64, 0);
            Check(active() == 3 && sample.sprites[2].life.z == 32, "effects.negative-tile");
            const auto oldId = sample.sprites[2].tail.x;
            at(0, .25f);
            Check(active() == 5 && sample.sprites[0].life.z == 32 &&
                      sample.sprites[1].life.z == 32 && sample.sprites[2].life.z == 16 &&
                      sample.sprites[3].life.z == 16 && sample.sprites[4].life.z == 8,
                  "effects.weighted-ecotope-and-tile-boundary");
            at(128, 0);
            Check(active() == 3 && sample.sprites[2].life.z == 0 &&
                      sample.sprites[2].tail.x == oldId && sample.sprites[3].life.z == 32,
                  "effects.stable-live-tail-and-shared-asset");
            at(256 * 260.f, 0);
            Check(active() == 1, "effects.no-tile-no-local-emission");
            // A changing habitat rank must not redirect a pending leaf
            // request to another emitter or change either generation.
            {
                auto crossing = definition;
                crossing.erase("procedurals");
                crossing["assetPalettes"]["sand"]["effectPalette"] = "bank";
                crossing["assetPalettes"]["powder"]["effectPalette"] = "slope";
                crossing["effectPalettes"]["bank"] = Json::array({uid(1)});
                crossing["effectPalettes"]["slope"] = Json::array({uid(2)});
                auto canopy = tour::ProceduralGraph::Read(Json::parse(R"({
                    "version":1,"nodes":[
                        {"id":1,"type":"TerrainDrift","values":{"rate":12,"height":3,"speciesMask":7}},
                        {"id":2,"type":"GpuLeaves"}],"links":[[1,1,2,"source"]]})"));
                auto pair = Fx::Read(crossing, [&](const std::string& id) {
                    return id == uid(1) ? canopy : ambient;
                });
                tour::EffectEmitters slots;
                auto update = [&](float bank) {
                    sample.Clear();
                    slots.Append(pair.palettes, {0, bank, 0, 1 - bank}, {}, .02f, sample);
                    sample.ResolveCanopy([](auto mask, auto, auto, auto& root) {
                        root = glm::vec3(3, 5, 7);
                        return mask == 7;
                    });
                    Check(sample.sprites[0].position.y == 8 &&
                              sample.sprites[0].life.z == 12 * bank &&
                              sample.sprites[1].position.y == 0 &&
                              sample.sprites[1].life.z == 32 * (1 - bank),
                          "effects.canopy-stays-on-tree-when-weights-cross");
                };
                update(.75f);
                const auto leaf = sample.sprites[0].tail.x, weather = sample.sprites[1].tail.x;
                update(.25f);
                Check(leaf != weather && sample.sprites[0].tail.x == leaf &&
                          sample.sprites[1].tail.x == weather,
                      "effects.rank-change-preserves-emitter-generations");
            }
            for (int i = 0; i < 40; ++i)
                palettes["sky"].push_back({{"guid", uid(1000 + i)}, {"priority", i + 1}});
            auto full = Fx::Read(library, resolve);
            sample.Clear();
            playback = {};
            playback.Append(full.palettes, {}, {}, .02f, sample);
            Check(active() == tour::ProceduralProgram::MaxSprites,
                  "effects.palette-overflow-bounded-to-live-budget");
            for (int i = 0; i < 5; ++i) {
                auto bad = library;
                switch (i) {
                case 0:
                    bad["effectPalette"] = "no such palette";
                    break;
                case 1:
                    bad["effectTiles"]["blend"] = 130;
                    break;
                case 2:
                    bad["effectTiles"]["tiles"][1]["x"] = -1;
                    break;
                case 3:
                    bad["effectPalettes"]["sky"].push_back(uid(1));
                    break;
                case 4:
                    bad["effectTiles"]["tiles"][0]["ecotope"] = "missing";
                    break;
                }
                bool rejected = false;
                try {
                    Fx::Read(bad, resolve);
                } catch (const std::runtime_error&) {
                    rejected = true;
                }
                Check(rejected, "effects.reject-invalid-palette");
            }
        }
        {
            auto definitionWithAccent = definition;
            definitionWithAccent.erase("procedurals");
            const auto row = nlohmann::json::parse(
                R"({"prototype":7,"standMin":72,"standMax":94,"gain":[4,0,4]})");
            definitionWithAccent["canopyPalette"] = nlohmann::json::array({row});
            const auto tinted = Fx::Read(definitionWithAccent, {});
            Check(tinted.canopyPalette[0] == 0 && tinted.canopyPalette[7] == 0x5e48f81fu,
                  "effects.pack-stand-range-and-rgb565");
            for (auto key : {"prototype", "standMin", "standMax", "gain", "duplicate"}) {
                auto invalid = definitionWithAccent;
                auto& table = invalid["canopyPalette"];
                auto& entry = table[0];
                if (std::string_view(key) == "duplicate")
                    table.push_back(row);
                else if (std::string_view(key) == "gain")
                    entry[key] = {0, 5, 0};
                else
                    entry[key] = 256;
                bool rejected = false;
                try {
                    Fx::Read(invalid, {});
                } catch (const std::runtime_error&) {
                    rejected = true;
                }
                Check(rejected, "effects.reject-invalid-canopy-accent");
            }
        }
        {
            const glm::vec3 sky(.25f, .5f, 1.f), horizon(.5f, .75f, 1.f);
            tour::daynight::Lighting clock{};
            Check(Fx{}.SkyHorizon(sky, clock) == sky && fx.SkyHorizon(sky, clock) == horizon,
                  "effects.horizon-roundtrip-and-default");
            clock.active = true;
            clock.daylight = .5f;
            Check(fx.SkyHorizon(sky, clock) == .5f * (sky + horizon),
                  "effects.horizon-partial-day");
            clock.twilight = 1.f;
            Check(fx.SkyHorizon(sky, clock) == sky, "effects.preserve-sunset");
            clock.twilight = clock.daylight = 0.f;
            Check(fx.SkyHorizon(sky, clock) == sky, "effects.preserve-moonlight");
        }
        Check(fx.exposureHighlightKey == .725f && Fx{}.exposureHighlightKey == 0.f,
              "effects.highlight-key-roundtrip-and-default");
        {
            std::array<uint32_t, 64> bins{};
            const float step = 22.f / 63.f;
            const float lo = -10.f + step * tour::exposure::HighlightBins;
            const auto lum = [&](int bin) { return std::exp2(lo + step * (float(bin) + .5f)); };
            const auto bias = [&](float body, float key) {
                return tour::exposure::HighlightBias(
                    bins, 100, lo, lo + 22.f, body, .18f, .45f, key);
            };
            bins[49] = 62;
            bins[56] = 38;
            Check(bias(lum(49), 0.f) == .45f, "effects.disabled-highlight-preserves-bias");
            const auto target = [&](float body) {
                return .18f * std::exp2(bias(body, .725f)) / body;
            };
            Check(std::abs(target(lum(49)) * lum(56) - .725f) < .0001f,
                  "effects.broad-snow-controls-exposure");
            bins[49] = 95;
            bins[56] = 0;
            bins[63] = 5;
            Check(bias(lum(49), .725f) == .45f, "effects.ignore-small-glints");
            bins.fill(0);
            bins[49] = 80;
            bins[60] = 20;
            const float upper = std::exp2(lo + step * (49.5f * .4f + 60.5f * .6f));
            Check(std::abs(target(lum(49)) * upper - .725f) < .0001f,
                  "effects.fractional-highlight-bins");
            bins.fill(0);
            bins[54] = 100;
            Check(std::abs(target(lum(54)) * lum(52) - .18f * std::exp2(.45f)) < .0001f,
                  "effects.high-key-scene-preserves-old-white-point");
        }
        Check(fx.cloud && fx.cloud->coverage == std::vector<uint8_t>{0, 128, 255, 128} &&
                  fx.cloud->convection == std::vector<uint8_t>{255, 0, 128, 0},
              "effects.cloud-coverage-and-convection-roundtrip");
        Check(fx.wind && fx.water == 29 && fx.ecotopes.altitudeLine == 1650 && fx.daySeconds == 312,
              "effects.weather-roundtrip");
        Check(fx.ecotopes.Weights({0, 0, 0, 1}, 2400)[tour::MapEcotopes::Altitude] == 1.f,
              "effects.alpine-weight");
        tour::worldchannels::WorldPalette palette;
        fx.ecotopes.ApplyMaterials(palette);
        Check(fx.ecotopes.alpineWater == 0x40b5a138u && fx.ecotopes.alpineShallows == 0x40b5da95u &&
                  palette.words[4] == 0x40827524u,
              "effects.independent-alpine-and-heath-water");
        Check(fx.weather.has_value(), "effects.weather-present");
        {
            auto invalid = [](const auto& input) {
                try {
                    tour::MapEcotopes::Read(input, {}, false);
                } catch (const std::runtime_error&) {
                    return true;
                }
                return false;
            };
            auto obsolete = definition;
            obsolete["ecotopes"]["cliff"]["mask"] = "snow";
            Check(invalid(obsolete), "effects.reject-snow-mask");
            obsolete = definition;
            obsolete["assetPalettes"]["powder"]["snowLine"] = 1650;
            Check(invalid(obsolete), "effects.reject-snow-line-alias");
            auto shared = definition;
            shared["ecotopes"]["ridge"] = {{"mask", "red"}, {"assets", "sand"}};
            const auto map = tour::MapEcotopes::Read(shared, {}, false);
            Check(map.names.at("ridge") == map.names.at("dunes") &&
                      map.habitats.at("ridge").atmosphere == "ridge" &&
                      map.habitats.at("dunes").atmosphere == "dunes" &&
                      map.names.at("cliff") == tour::MapEcotopes::Altitude,
                  "effects.shared-mask-distinct-habitats");
            shared["assetPalettes"]["other"] = {{"materials", {{"water", "aaaaaa,2"}}}};
            shared["ecotopes"]["ridge"]["assets"] = "other";
            Check(invalid(shared), "effects.reject-conflicting-shared-material");
        }
        tour::worldchannels::WeatherChannel weather(1, 100, 256, fx.weather.value());
        auto air = fx.atmosphere;
        Check(air.distanceScale == 1.5f && air.referenceY == 100 && air.heightScale == 2,
              "effects.atmosphere-scale-cooked");
        using tour::worldchannels::WeatherState;
        const auto shower = weather.Sample({0, 1, 0, 0}, 1, 600, air, -1, 0, WeatherState::Storm);
        const auto heavy =
            weather.Sample({0, 1, 0, 0}, 1, 600, air, -1, 0, WeatherState::HeavyStorm);
        const auto cold =
            weather.Sample({0, 0, 0, 1}, 1, 2600, air, -1, 0, WeatherState::HeavyStorm);
        Check(Near(shower.Rain(), .55f * .55f) && heavy.Rain() == 1 && cold.Rain() == 0 &&
                  weather.Sample({0, 1, 0, 0}, 1, 600, air).Rain() == 0,
              "weather.rain-respects-profile-and-freezing");
        const auto openingAt = [&](glm::vec3 eye, WeatherState state = WeatherState::Clear) {
            return weather.Sample({0, 1, 0, 0}, 1, 600, air, -1, 0, state, 1.f, eye);
        };
        const glm::vec3 shore(20, 2, -10);
        const auto inside = openingAt(shore);
        const auto edge = openingAt({53.6f, 2, -10});
        const auto above = openingAt({20, 22, -10});
        const auto rain = openingAt(shore, WeatherState::HeavyStorm);
        Check(Near(inside.fogDensityScale, .2f) && Near(inside.aerialScale, .3f) &&
                  Near(inside.temperatureC, shower.temperatureC),
              "weather.clear-air-overlap-and-altitude");
        Check(Near(edge.fogDensityScale, .6f) && Near(edge.aerialScale, .65f) &&
                  Near(above.fogDensityScale, 1.f) && Near(above.aerialScale, 1.f),
              "weather.clear-air-feather-and-height");
        Check(Near(rain.fogDensityScale, 1.f) && Near(rain.aerialScale, 1.f) &&
                  Near(rain.extinction, heavy.extinction) && Near(heavy.aerialScale, 1.f),
              "weather.storm-restores-fog-and-absent-position-is-neutral");
        for (int i = 0; i < 4; ++i) {
            auto bad = definition.at("weather");
            auto& zone = bad["clearAirZones"][0];
            if (i == 0)
                zone["radii"][1] = 0;
            if (i == 1)
                zone["center"] = {1, 2};
            if (i == 2)
                zone["aerialScale"] = 1.1;
            if (i == 3)
                zone["extra"] = 1;
            bool rejected = false;
            try {
                tour::worldchannels::WeatherProfile::Read(bad, fx.ecotopes);
            } catch (const std::runtime_error&) {
                rejected = true;
            }
            Check(rejected, "weather.invalid-clear-air-zone");
        }
        const auto mixed = weather.Sample({0, .5f, 0, .5f}, 1, 600, air);
        Check(mixed.state == tour::worldchannels::WeatherState::Storm && mixed.storm == .55f &&
                  Near(mixed.temperatureC, 11.f) && mixed.extinction > 0 && mixed.windScale > 1,
              "effects.ecotope-temperature-and-vertical-scale");
        Check(Near(mixed.fogDensityScale, .6f) && Near(mixed.sunScatterScale, .75f),
              "effects.ecotope-shaft-blend");
        Check(Near(mixed.iblScale, 2.f) && Near(cold.iblScale, 1.f) && Near(shower.iblScale, 3.f) &&
                  Near(weather.Sample({0, 1, 0, 0}, .25f, 600, air).iblScale, 1.5f),
              "effects.ecotope-ibl-default-blend-and-twilight");
        for (float invalid : {-.1f, 4.1f}) {
            auto bad = definition.at("weather");
            bad["ecotopes"]["dunes"]["daylightIblScale"] = invalid;
            bool rejected = false;
            try {
                tour::worldchannels::WeatherProfile::Read(bad, fx.ecotopes);
            } catch (const std::runtime_error&) {
                rejected = true;
            }
            Check(rejected, "effects.invalid-daylight-ibl");
        }
        const auto opening = [&](float cover) {
            return weather.Sample({0, .5f, 0, .5f}, 1, 600, air, -1, 0, std::nullopt, cover);
        };
        Check(Near(opening(0.f).sunScatterScale, .35f) &&
                  Near(opening(.1725f).sunScatterScale, .55f) &&
                  Near(opening(.5f).sunScatterScale, mixed.sunScatterScale) &&
                  Near(opening(0.f).fogDensityScale, .30f) &&
                  Near(opening(.1725f).fogDensityScale, .45f) &&
                  Near(opening(.5f).fogDensityScale, mixed.fogDensityScale) &&
                  opening(0.f).state == mixed.state,
              "weather.open-scatter-blends-with-canopy");
        const auto summit = weather.Sample({0, 0, 0, 1}, 1, 600, air);
        const auto moving = weather.Sample({0, 0, 0, 1}, 1, 600, air, 0.f, .2f);
        Check(summit.storm == 1.f && moving.state == summit.state && moving.storm > 0 &&
                  moving.storm < summit.storm && fx.ssr.value() && fx.ssgi.value() &&
                  fx.diffuseProbes.value(),
              "effects.fixed-bake-and-weather-transition");
        auto night = weather.Sample({0, 1, 0, 0}, 0, 100, air);
        Check(night.iblScale == 1.f, "effects.moonlight-independent-of-daylight-ibl");
        Check(night.heatPixels == 0 && night.temperatureC == 30 &&
                  weather.Sample({0, 1, 0, 0}, 1, 100, air).heatPixels == 4 &&
                  weather.Sample({0, 1, 0, 0}, 1, 750, air).heatPixels == 0,
              "effects.desert-heat-follows-temperature");
        tour::daynight::Settings clock;
        clock.enabled = true;
        clock.hour = 0;
        auto light = tour::daynight::Evaluate(clock);
        tour::SceneEnv env{};
        const auto nightSky = env.skyColor;
        fx.ApplyMoon(env, light);
        Check(env.skyColor.b > nightSky.b, "effects.moon-diffuse-sky");
        Check(env.sunIntensity == 7500 && env.sunElevation > 0 && light.sun.elevation < 0 &&
                  env.sunColor.b > env.sunColor.r,
              "effects.moon-above-night-horizon");
        clock.hour = 12;
        env.sunIntensity = 100;
        fx.ApplyMoon(env, tour::daynight::Evaluate(clock));
        Check(env.sunIntensity == 100, "effects.moon-leaves-daylight-alone");
        const auto& binding = fx.ecotopes.procedurals.at(0);
        tour::ProceduralFrame frame;
        Check(binding.guid == guid && frame.Append(binding.program, {}, {}, {}) &&
                  frame.spriteCount == 2 && frame.sprites[0].life.z == 450 &&
                  frame.sprites[0].life.w == smvk::kParticleShape_Shore &&
                  frame.sprites[0].fade.w == 0 && frame.surfaces.foamCount == 0,
              "effects.standalone-gpu-shore-emitter");
        Check(frame.sprites[1].life.w == smvk::kParticleShape_Rapid &&
                  frame.sprites[1].life.z == 546 && frame.sprites[1].position.w == 92 &&
                  frame.sprites[1].fade.w == 0 &&
                  frame.sprites[1].tail.y == smvk::kParticleRender_Powder,
              "effects.river-crest-spray-no-camera-wrap");
        Check(frame.Waves().y == 1.75f, "effects.wave-surface-parameters");
        {
            using Program = tour::ProceduralProgram;
            tour::ProceduralFrame full;
            for (size_t i = 0; i < Program::MaxSprites / 2; ++i)
                Check(full.Append(binding.program, {}, {}, {}), "effects.reserve-sprite-pair");
            Check(full.spriteCount == Program::MaxSprites && full.spriteCount > 16 &&
                      full.spriteCount + Program::ReservedSprites ==
                          smvk::ParticlesDesc{}.maxEmitters &&
                      !full.Append(binding.program, {}, {}, {}) &&
                      full.spriteCount == Program::MaxSprites &&
                      full.sprites.back().life.w == smvk::kParticleShape_Rapid,
                  "effects.reject-excess-sprites-keep-gameplay-slots");
        }
        {
            // A separate artist-authored graph controls the moving lip.
            // Its speed is independent of the deep ocean WaveSpray inputs.
            auto graph = tour::ProceduralGraph::Read(nlohmann::json::parse(R"({
                "version":1,"nodes":[
                    {"id":1,"type":"Shoreline","values":{"density":0.5,"heath":0.75,"wind":0.25}},
                    {"id":2,"type":"FoamRibbon","values":{"width":11,"variation":0.125,"opacity":0.875}},
                    {"id":3,"type":"Time"}],
                "links":[[1,1,2,"source"],[2,3,2,"speed"]]})"));
            const auto beach =
                tour::ProceduralProgram::Compile(tour::ProceduralGraph::Read(graph.Write()));
            tour::ProceduralFrame::Site site{};
            site.inputs.seconds = .625f;
            site.inputs.weight = 0.f;
            Check(frame.Append(beach, site, {}, {}, 1) && frame.surfaces.foamCount == 1 &&
                      frame.spriteCount == 2 && frame.Waves().x == 1.f,
                  "effects.shore-joins-separate-ribbon-no-extra-emitter");
            const auto& layer = frame.surfaces.foam[0];
            Check(layer.shape == glm::vec4(11.f, .125f, .625f, .875f) && layer.weights.y == .375f &&
                      layer.channels.z == .25f && layer.channels.w == 1.f,
                  "effects.shore-ribbon-speed-and-local-ecotope");
        }
        auto detail = nlohmann::json::parse(R"({"version":1,"nodes":[
            {"id":1,"type":"TerrainScatter","values":{"density":0.015625}},
            {"id":2,"type":"GpuMeshInstances","values":{"riverBankBoost":4},
            "mesh":{"positions":[[0,0,0],[1,0,0],[0,0,1]],"indices":[0,2,1],
            "terrainMaterial":3}}],"links":[[1,1,2,"source"]]})");
        {
            auto foliage = detail;
            auto& sink = foliage["nodes"][1];
            sink.erase("mesh");
            sink["type"] = "GroundCards";
            sink["values"] = {{"length", .125f},
                              {"widthRatio", .75f},
                              {"curl", .125f},
                              {"patchiness", .875f},
                              {"tintVariation", .5f},
                              {"floor", 127},
                              {"ceiling", 870},
                              {"siteSeed", 91}};
            const auto paper = tour::ProceduralGraph::Read(foliage).Write();
            const auto program =
                tour::ProceduralProgram::Compile(tour::ProceduralGraph::Read(paper));
            tour::ProceduralFrame site;
            Check(site.Append(program, {}, {}, {}, 1) && site.surfaces.Valid() &&
                      site.surfaces.meshCount == 1,
                  "effects.folded-cutout-roundtrip");
            const auto& card = site.surfaces.meshes[0];
            Check(card.layer.GroundCards() && !card.geometry && card.patchiness == .875f &&
                      card.floor == 127 && card.layer.channels.w == 1.f && card.siteSeed == 91 &&
                      card.layer.shape == glm::vec4(.125f, .75f, .125f, 870.f) &&
                      card.layer.tint.w == -1.5f && card.layer.CandidatesPerBatch() == 1,
                  "effects.ground-cards-retain-size-fold-palette");
            site.surfaces.meshes[0].layer.tint.w = -2.01f;
            Check(!site.surfaces.Valid(), "effects.reject-excess-card-variation");
        }
        auto serialized = tour::ProceduralGraph::Read(detail).Write();
        const auto rocks =
            tour::ProceduralProgram::Compile(tour::ProceduralGraph::Read(serialized));
        Check(rocks.MeshCount() == 1 && rocks.Routes().front().mesh &&
                  rocks.Routes().front().mesh->terrainMaterial == 3,
              "effects.scattered-rock-material-round-trip");
        {
            tour::ProceduralGraph::MeshData patch;
            patch.positions = {{0, 0, 0}, {1, 0, 0}, {0, 0, 1}, {0, -.5f, -1}, {0, 1, 0}};
            patch.indices = {0, 2, 1, 0, 1, 3, 0, 1, 4};
            Check(patch.Compile()->vertices[0].normal.z == 0.f,
                  "scatter.untinted-mesh-keeps-facets");
            patch.terrainMaterial = 3;
            const auto v = patch.Compile()->vertices;
            Check(v.size() == 9 && v[0].normal.z < -.1f && v[0].normal.y > .9f &&
                      v[1].normal.z == 0.f && v[6].normal.z == 1.f && v[6].normal.y == 0.f,
                  "scatter.blend-shared-slope-preserve-crease");
            patch.positions.push_back(patch.positions[0]);
            patch.indices[3] = 5;
            Check(patch.Compile()->vertices[0].normal.z == 0.f, "scatter.preserve-split-normal");
        }
        const auto evaluated = rocks.Evaluate({});
        Check(evaluated.outputs[0].surface.shape.z == 4.f &&
                  evaluated.outputs[0].surface.CandidatesPerBatch() == 5,
              "effects.bank-deposit-candidate-budget");
        Check(evaluated.outputs[0].surface.tint.w == 1.f, "effects.rigid-mesh-default-shape");
        Check(evaluated.outputs[0].roadDeposit == 0.f, "effects.road-deposit-default-off");
        {
            auto recolored = detail;
            auto& renderer = recolored["nodes"][1];
            renderer["values"]["red"] = .34;
            renderer["values"]["scale"] = 1.77;
            const auto stable =
                tour::ProceduralProgram::Compile(tour::ProceduralGraph::Read(recolored));
            Check(stable.Evaluate({}).outputs[0].siteSeed == evaluated.outputs[0].siteSeed,
                  "scatter.stable-site-after-color-and-size-edits");
            renderer.erase("mesh");
            renderer["values"]["siteSeed"] = 0;
            renderer["values"]["meadowPockets"] = .8f;
            renderer["values"]["cardDensity"] = 6.f;
            const auto cards =
                tour::ProceduralProgram::Compile(tour::ProceduralGraph::Read(recolored));
            Check(cards.Evaluate({}).outputs[0].siteSeed == 0, "scatter.zero-is-an-explicit-seed");
            tour::ProceduralFrame turf;
            Check(turf.Append(cards, {}, {}, {}, 2), "scatter.meadow-pockets-on-cards");
            const auto& grass = turf.surfaces.meshes[0].layer;
            Check(grass.channels.w == 2048.f * 12 + 2 && grass.ShoreBoost() == 0 &&
                      grass.CandidatesPerBatch() == 1 && grass.tint.w == 0,
                  "scatter.grass-understory-preserves-slot-and-draw-budget");
            auto& field = turf.surfaces.meshes[0];
            Check(field.cardDensity == 6.f && turf.surfaces.Valid(),
                  "scatter.graph-drives-card-density");
            auto upload = grass;
            upload.weights = glm::vec4(3.25f, .22f, 0, 0);
            Check(field.PrepareGrassCards(upload) == 64 && upload.weights.x == 19.5f &&
                      upload.weights.w == 0 && upload.channels == grass.channels,
                  "scatter.full-rate-cards-stay-inside-batch-and-preserve-masks");
            field.cardDensity = 1;
            upload.weights = glm::vec4(1.f);
            Check(field.PrepareGrassCards(upload) == 11 && upload.weights.x == 1.f,
                  "scatter.default-card-budget");
            field.cardDensity = 4;
            Check(field.PrepareGrassCards(upload) == 43 && upload.weights.x == 4.f,
                  "scatter.four-times-card-budget");
            field.cardDensity = 7;
            Check(!turf.surfaces.Valid(), "scatter.do-not-repeat-neighbor-seeds");
        }
        {
            auto varied = detail;
            varied["nodes"][1]["values"]["shapeVariation"] = .625;
            varied["nodes"][1]["values"]["roadDeposit"] = 1.;
            varied["nodes"][1]["values"]["siteSeed"] = 16777215;
            const auto doc = tour::ProceduralGraph::Read(varied).Write();
            const auto program = tour::ProceduralProgram::Compile(tour::ProceduralGraph::Read(doc));
            tour::ProceduralFrame site;
            Check(site.Append(program, {}, {}, {}) && site.surfaces.Valid() &&
                      site.surfaces.meshes[0].siteSeed == 0xffffffu &&
                      site.surfaces.meshes[0].layer.tint.w == 1.625f &&
                      site.surfaces.meshes[0].layer.channels.w == 4.5f &&
                      site.surfaces.meshes[0].layer.CandidatesPerBatch() == 5,
                  "effects.rigid-site-variation-preserves-budget");
            for (unsigned slot = 0; slot < 4; ++slot) {
                tour::ProceduralFrame paletteSite;
                Check(paletteSite.Append(program, {}, {}, {}, slot) &&
                          paletteSite.surfaces.meshes[0].layer.channels.w == float(slot) + .5f,
                      "effects.full-road-deposit-preserves-palette");
            }
            varied["nodes"][1]["values"]["shoreBoost"] = 25.13;
            const auto beach = tour::ProceduralGraph::Read(varied).Write();
            const auto coast = tour::ProceduralProgram::Compile(tour::ProceduralGraph::Read(beach));
            for (unsigned slot = 0; slot <= 4; ++slot) {
                tour::ProceduralFrame shore;
                Check(shore.Append(coast, {}, {}, {}, slot), "effects.shore-deposit-append");
                auto layer = shore.surfaces.meshes[0].layer;
                Check(layer.ShoreBoost() == 25.25f && layer.CandidatesPerBatch() == 27 &&
                          (uint32_t(layer.channels.w) & 7u) == slot,
                      "effects.shore-deposit-budget-preserves-slot");
                layer.ClearShoreBoost();
                Check(layer.channels.w == float(slot) + .5f && layer.CandidatesPerBatch() == 5,
                      "effects.inland-deposit-retains-road-and-river");
            }
            varied["nodes"][1]["values"]["meadowPockets"] = .8;
            const auto inland = tour::ProceduralGraph::Read(varied).Write();
            const auto patches =
                tour::ProceduralProgram::Compile(tour::ProceduralGraph::Read(inland));
            tour::ProceduralFrame patch;
            Check(patch.Append(patches, {}, {}, {}, 1), "effects.meadow-pocket-append");
            auto stones = patch.surfaces.meshes[0].layer;
            Check(stones.ShoreBoost() == 25.25f && stones.CandidatesPerBatch() == 27,
                  "effects.meadow-pockets-preserve-shore-budget");
            stones.ClearShoreBoost();
            Check(stones.channels.w == 12.f * 2048.f + 1.5f && stones.CandidatesPerBatch() == 5,
                  "effects.meadow-pockets-preserve-slot-road-and-river");
            auto& shape = site.surfaces.meshes[0].layer.tint.w;
            shape = 2.01f;
            Check(!site.surfaces.Valid(), "effects.reject-excess-variation");
            shape = 0.f;
            Check(!site.surfaces.Valid(), "effects.reject-tuft-with-rigid-geometry");
        }
        for (auto value : nlohmann::json::array({-1, 1.5, 4})) {
            detail["nodes"][1]["mesh"]["terrainMaterial"] = value;
            bool rejected = false;
            try {
                (void)tour::ProceduralGraph::Read(detail);
            } catch (const std::exception&) {
                rejected = true;
            }
            Check(rejected, "effects.invalid-detail-material");
        }
        const auto flurries = tour::ProceduralProgram::Compile(
            tour::ProceduralGraph::Read(nlohmann::json::parse(R"({"version":1,"nodes":[
            {"id":1,"type":"Storm"},{"id":2,"type":"Heat"},{"id":3,"type":"CameraBox"},
            {"id":4,"type":"GpuLitSprites"}],"links":[[1,1,3,"rate"],[2,2,4,"intensity"],
            [3,3,4,"source"]]})")));
        tour::ProceduralFrame::Site site{};
        site.inputs.storm = .75f;
        site.inputs.heat = .25f;
        tour::ProceduralFrame flurry;
        Check(flurry.Append(flurries, site, {}, {}) && flurry.sprites[0].life.z == .75f &&
                  flurry.sprites[0].color.w == .25f &&
                  flurry.sprites[0].tail.y == smvk::kParticleRender_Flake,
              "effects.weather-graph-inputs-and-lit-response");
        const auto graphPath = std::filesystem::path(__FILE__).parent_path().parent_path() /
                               "tools/procedurals/alpine.procedural";
        {
            const auto graph =
                tour::ProceduralGraph::Load(graphPath.parent_path() / "breakers.procedural");
            const auto surf =
                tour::ProceduralProgram::Compile(tour::ProceduralGraph::Read(graph.Write()));
            tour::ProceduralFrame::Site beach{};
            tour::ProceduralFrame foam;
            auto emit = [&] {
                foam.Clear();
                Check(foam.Append(surf, beach, {}, {}) && foam.spriteCount == 2,
                      "effects.breakers-two-rows");
            };
            emit();
            const auto& drops = foam.sprites[0];
            const auto& mist = foam.sprites[1];
            Check(drops.life.w == smvk::kParticleShape_Shore &&
                      mist.life.w == smvk::kParticleShape_Shore &&
                      drops.tail.y == smvk::kParticleRender_Strands &&
                      mist.tail.y == smvk::kParticleRender_Powder && drops.life.y < mist.life.x &&
                      drops.size.x > drops.size.y && mist.size.x < mist.size.y &&
                      drops.fade.w == 0 && mist.fade.w == 0 && foam.Waves() == glm::vec4(1.f),
                  "effects.breakers-lit-droplets-and-dispersing-mist");
            const float calm = drops.life.z + mist.life.z;
            // Foam is timed per crest in the emitter. A global clock must
            // never suppress an energetic breaker on a different stretch.
            beach.inputs.seconds = 2.85f;
            emit();
            Check(calm > 0 && drops.life.z + mist.life.z == calm, "effects.breakers-local-phase");
            beach.inputs.wind = {24, -12};
            emit();
            const float gale = drops.life.z + mist.life.z;
            Check(gale > calm && gale <= 3600 && mist.direction.x > 0 && mist.direction.z < 0 &&
                      std::abs(mist.direction.z) <= .8f && std::abs(mist.direction.x) <= .8f,
                  "effects.breakers-gust-budget");
            beach.inputs.weight = .5f;
            emit();
            Check(drops.life.z + mist.life.z == .5f * gale && foam.Waves() == glm::vec4(1.f),
                  "effects.breakers-weight-once");
        }
        {
            using Program = tour::ProceduralProgram;
            const auto graph =
                tour::ProceduralGraph::Load(graphPath.parent_path() / "dune_drift.procedural");
            const auto drift = Program::Compile(tour::ProceduralGraph::Read(graph.Write()));
            tour::ProceduralFrame::Site dune{};
            dune.center = {10, 106, 20};
            dune.inputs.height = 105;
            dune.inputs.temperatureC = 28;
            dune.inputs.wind = {12, -3};
            dune.inputs.weight = .5f;
            tour::ProceduralFrame lifted;
            auto emit = [&] {
                lifted.Clear();
                Check(lifted.Append(
                          drift, dune, {}, {}, unsigned(tour::worldchannels::PaletteKey::Red)) &&
                          lifted.spriteCount == 1,
                      "effects.drift-stable-row");
                return lifted.sprites[0];
            };
            const auto dry = emit();
            Check(dry.life.z == 90 && dry.life.w == smvk::kParticleShape_TerrainDrift &&
                      dry.fade.w == 0 && dry.position.y == .18f && dry.position.w == 14 &&
                      dry.direction.x > 0 && dry.direction.y > 0 && dry.direction.z < 0 &&
                      dry.tail.y == smvk::kParticleRender_Powder && lifted.terrainDrift &&
                      (uint32_t(dry.size.w) & 7u) == unsigned(tour::worldchannels::PaletteKey::Red),
                  "effects.drift-wind-height-powder-weight-once");
            dune.inputs.rain = .5f;
            Check(emit().life.z == 0, "effects.drift-no-rain");
            dune.inputs.rain = 0;
            dune.inputs.storm = .8f;
            Check(emit().life.z == 0, "effects.drift-no-storm");
            dune.inputs.storm = 0;
            dune.inputs.temperatureC = 0;
            Check(emit().life.z == 0, "effects.drift-no-cold");
            dune.inputs.temperatureC = 28;
            dune.inputs.wind = {0, 0};
            Check(emit().life.z == 0, "effects.drift-no-wind");
            dune.inputs.wind = {12, -3};
            dune.center.y = 165;
            Check(emit().life.z == 0, "effects.drift-no-aerial");
            dune.center.y = 106;
            dune.inputs.weight = 0;
            Check(emit().life.z == 0, "effects.drift-inactive-ecotope");
            const auto canopy = Program::Compile(tour::ProceduralGraph::Read(nlohmann::json::parse(
                R"({"version":1,"nodes":[{"id":1,"type":"TerrainDrift","values":{"height":4,
                "speciesMask":135,"standMin":76,"standMax":76,"rate":2,"radius":1.1,"vy":-1}},
                {"id":2,"type":"GpuLeaves"}],"links":[[1,1,2,"source"]]})")));
            lifted.Clear();
            dune.inputs.weight = .5f;
            Check(lifted.Append(canopy, dune, {}, {}) && lifted.canopyCount == 1 &&
                      !lifted.terrainDrift && lifted.sprites[0].life.z == 0,
                  "effects.drift-waits-for-live-canopy");
            lifted.ResolveCanopy([](uint32_t mask, uint32_t lo, uint32_t hi, glm::vec3& origin) {
                origin = {9, 104, 22};
                return mask == 135 && lo == 76 && hi == 76;
            });
            const auto& leaf = lifted.sprites[0];
            Check(lifted.canopyCount == 0 && leaf.life.z == 1 && leaf.fade.w == 0 &&
                      leaf.position == glm::vec4(9, 108, 22, 1.1f) && leaf.direction.y < 0 &&
                      leaf.life.w == smvk::kParticleShape_Box &&
                      leaf.tail.y == smvk::kParticleRender_Leaf,
                  "effects.drift-fixed-canopy-anchor");
        }
        const auto alpine =
            tour::ProceduralProgram::Compile(tour::ProceduralGraph::Load(graphPath));
        const auto flakes = [&](float height, float temperature) {
            tour::ProceduralProgram::Inputs inputs{};
            inputs.height = height;
            inputs.temperatureC = temperature;
            inputs.storm = 1.f;
            return alpine.Evaluate(inputs).outputs[0];
        };
        const auto cliff = flakes(3000, -5), summitFlakes = flakes(4200, -5);
        const auto middle = flakes(3650, -5);
        Check(cliff.box.rate > middle.box.rate && middle.box.rate > summitFlakes.box.rate &&
                  summitFlakes.box.rate > 0 && flakes(3000, 4).box.rate == 0 &&
                  cliff.sprites.size > summitFlakes.sprites.size &&
                  cliff.box.radius < summitFlakes.box.radius,
              "alpine flurries increase below the summit and stop in warm air");
        const auto leaves = tour::ProceduralProgram::Compile(
            tour::ProceduralGraph::Read(nlohmann::json::parse(R"({"version":1,"nodes":[
            {"id":1,"type":"SurfaceContact","name":"grass","values":{"minSpeed":18,"perMeter":2,"burst":7}},
            {"id":2,"type":"GpuLeaves"}],"links":[[1,1,2,"source"]]})")));
        std::array<tour::ProceduralFrame::Contact, 4> hits{
            {{"grass", {1, 2, 3}, {17, 0, 0}, 2, 8},
             {"sand", {}, {30, 0, 0}, 1, 5},
             {"grass", {4, 5, 6}, {25, 0, 0}, 2, 3},
             {"grass", {7, 8, 9}, {25, 0, 0}, 1, 0}}};
        const auto leafEmitter = frame.spriteCount;
        Check(frame.Append(leaves, {}, {}, {}, 4, hits) && frame.spriteCount == leafEmitter + 1 &&
                  frame.spawnCount == 2 && frame.spawns[0].position.x == 4 &&
                  frame.spawns[0].count == 11 && frame.spawns[1].count == 2 &&
                  frame.spawns[0].emitter == leafEmitter &&
                  frame.spawns[1].emitter == leafEmitter &&
                  frame.sprites[leafEmitter].tail.y == smvk::kParticleRender_Leaf,
              "effects.high-speed-grass-hits-share-stable-emitter");
        frame.Clear();
        Check(frame.Append(leaves, {}, {}, {}) && !frame.spawnCount && frame.sprites[0].life.z == 0,
              "effects.no-stale-or-ambient-contact-emission");
        auto malformed = nlohmann::json::from_cbor(bytes);
        auto rejects = [](const auto& data) {
            try {
                (void)Fx::Decode(nlohmann::json::to_cbor(data));
            } catch (const std::exception&) {
                return true;
            }
            return false;
        };
        using Clouds = tour::worldchannels::CloudCoverChannel;
        tour::worldchannels::WorldChannels channels(1);
        Check(fx.cloud && Clouds::Install(channels, 0, 0, 100, *fx.cloud),
              "weather cloud channel installs");
        const auto* sky = channels.Get<Clouds>(Clouds::Id);
        Check(sky && Near(sky->Coverage(0, 50), .5f) && Near(sky->Convection(50, 0), .5f) &&
                  Near(sky->Convection(200, 200), 0.f),
              "cloud coverage and convection interpolate independently");
        auto invalidClouds = malformed;
        invalidClouds["definition"]["clouds"]["convection"][1].push_back(256);
        Check(rejects(invalidClouds), "effects.reject-mismatched-cloud-grids");
        invalidClouds = malformed;
        invalidClouds["definition"]["clouds"]["convection"][1][1] = -1;
        Check(rejects(invalidClouds), "effects.reject-negative-convection");
        auto invalidHorizon = malformed;
        invalidHorizon["definition"]["daylightHorizon"] = {.5, .5};
        Check(rejects(invalidHorizon), "effects.reject-missing-horizon-blue");
        invalidHorizon["definition"]["daylightHorizon"] = {.5, .5, 1.1};
        Check(rejects(invalidHorizon), "effects.reject-overbright-horizon");
        auto invalidWeather = malformed;
        invalidWeather["definition"]["weather"]["ecotopes"]["ocean"] = {{"temperatureC", 10}};
        Check(rejects(invalidWeather), "effects.reject-unknown-weather-ecotope");
        invalidWeather = malformed;
        invalidWeather["definition"]["weather"]["ecotopes"]["cliff"]["fogDensityScale"] = -1;
        Check(rejects(invalidWeather), "effects.reject-negative-fog-scale");
        invalidWeather = malformed;
        invalidWeather["definition"]["weather"]["ecotopes"]["dunes"]["openFogDensityScale"] = 4.2;
        Check(rejects(invalidWeather), "effects.reject-excessive-clearing-fog");
        invalidWeather = malformed;
        invalidWeather["definition"]["weather"]["stormStrength"] = 1.5;
        Check(rejects(invalidWeather), "effects.reject-out-of-range-weather");
        invalidWeather = malformed;
        invalidWeather["definition"]["weather"]["ecotopes"]["cliff"]["profile"] = "hail";
        Check(rejects(invalidWeather), "effects.reject-unknown-weather-profile");
        auto fixedWeather = malformed;
        fixedWeather["definition"]["weather"]["active"] = "storm";
        auto fixed = Fx::Decode(nlohmann::json::to_cbor(fixedWeather));
        const tour::worldchannels::WeatherChannel fixedChannel(1, 100, 256, *fixed.weather);
        const auto dry = fixedChannel.Sample({0, 1, 0, 0}, 1, 100, air);
        Check(dry.state == tour::worldchannels::WeatherState::Storm && dry.storm == .55f &&
                  dry.temperatureC == 38,
              "effects.fixed-weather-preserves-ecotope-temperature");
        malformed["version"] = 2;
        Check(rejects(malformed), "effects.reject-unknown-format");
        malformed["version"] = 1;
        malformed["assets"].clear();
        Check(rejects(malformed), "effects.reject-missing-graph");
    }

    std::cout << "checks=" << g_checks << " failures=" << g_failures << "\n";
    return g_failures == 0 ? 0 : 1;
}
