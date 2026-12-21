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

#include "../editor/src/scene_terrain.h"
#include "../engine/src/Renderer/CloudNoise.h"
#include "../tools/pak_cooker/terrain_channels.h"
#include <Engine/App/world.h>
#include <Engine/Asset/pak.h>
#include <Engine/Graph/world_effects.h>
#include <Engine/Placement/placement_terrain.h>
#include <Engine/Rendergraph/terrain_blocks.h>
#include <Engine/Rendergraph/terrain_hfield.h>
#include <Engine/Rendergraph/terrain_meta.h>
#include <Engine/Rendergraph/terrain_quadtree.h>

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
        Check(tour::snow::AlpineWeight(0, 4000) == 0 && tour::snow::AlpineWeight(1650, 1200) == 0 &&
                  tour::snow::AlpineWeight(1650, 1500) > 0 &&
                  tour::snow::AlpineWeight(1650, 1770) == 1,
              "alpine cover fades below the cliff and leaves lowland grass clear");
        Check(std::abs(tour::snow::PowderDepth(1650, 2500) - 1.27f) < 1e-5f &&
                  std::abs(tour::snow::PowderDepth(1650, 4200) - .98f) < 1e-5f &&
                  tour::snow::PowderDepth(1650, 3700) > tour::snow::PowderDepth(1650, 4200),
              "sheltered powder is thicker and fits signed track centimetres");
        Check(tour::snow::TerrainSnowCover(1650, 2500, .50f) == 1 &&
                  tour::snow::TerrainSnowCover(1650, 2500, .10f) == 0 &&
                  tour::snow::TerrainSnowCover(1650, 4100, .50f) < .6f,
              "sheltered slopes retain snow while vertical faces and summit stay exposed");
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
        const auto old = SceneTerrain::set(field, 32, 65535);
        Check(old == 0 && Near(smvk::terrain::GlobalH01At(field, 32, 0), 1) &&
                  Near(smvk::terrain::GlobalH01At(field, 31, 0), 0),
              "R16 stamp crosses height tile boundary");
        Check(SceneTerrain::set(field, 32, old) == 65535 &&
                  Near(smvk::terrain::GlobalH01At(field, 32, 0), 0),
              "restoring a terrain stroke is exact");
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
                                    "palette.water.meadow=0000FF,0.5\n"
                                    "palette.water.heath=FF0000,1.5\n"
                                    "palette.water.wetland=00FF00,2\n"
                                    "palette.simulation.wetland=0.9,0.1,0.5,0.75\n";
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
            for (auto k : {K::Meadow, K::Heath, K::Wetland})
                uniform.Set(B::Water, k, {.5f, .5f, .5f, 1.f});
            Check(!uniform.Varies(B::Water) &&
                      Near(uniform.Blend(B::Water, {1, 0, 0}).r, .21586f) &&
                      !uniform.Set(B::Grass, K::Heath, {0, 0, 1, 3}),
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
            for (const auto* bad : {"water.meadow=123456,1",
                                    "water.heath=0000GG,1",
                                    "soil.meadow=123456,1",
                                    "water.other=232323,1",
                                    "grass.heath=778899,nan",
                                    "ground.heath=AABBCC,1.1",
                                    "simulation.heath=0.1,0.2,0.3",
                                    "simulation.heath=1,0,0,1,2",
                                    "grass.meadow=123456,0.5x"})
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
            "moonIntensity":7500,
            "atmosphereScale":{"heightScale":2,"referenceY":100,"distanceScale":1.5},
            "ssr":true,"ssgi":true,"diffuseProbes":true,
            "weather":{"ecotopes":{"cliff":{"profile":"heavyStorm","temperatureC":4,"fogDensityScale":0.2,"sunScatterScale":0.5},"dunes":{"temperatureC":38}},
                       "heatPixels":4,"lapseRate":10,"nightCooling":8},
            "ecotopes":{"dunes":{"assets":"sand","mask":"heath"},"cliff":{"assets":"powder","mask":"snow"}},
            "assetPalettes":{"powder":{"snowLine":1650},"sand":{}},
            "clouds":{"coverage":[[0,128],[255,128]],"convection":[[255,0],[128,0]]},
            "wind":{"grid":[[[0,5],[0,5]],[[0,5],[0,5]]]},
            "procedurals":["bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"]})");
        auto bytes = Fx::Encode(definition, [&](const std::string& id) {
            Check(id == guid, "effects.resolve-by-guid");
            return tour::ProceduralGraph::Read(nlohmann::json::parse(R"({
                "version":1,"nodes":[
                    {"id":1,"type":"WaveSpray","xy":[0,0],"values":{"rate":450,"swell":1.75}},
                    {"id":2,"type":"GpuSprites","xy":[200,0]}],
                "links":[[1,1,2,"source"]]})"));
        });
        tour::PakWriter writer;
        Check(writer.AddBlob(tour::PakAssetKind::Terrain, Fx::Blob, bytes), "effects.write");
        auto image = writer.Finalize();
        std::string error;
        auto pak = tour::PakReader::Open(image, error);
        auto fx = Fx::Decode(pak->Payload(*pak->Find(tour::PakAssetKind::Terrain, Fx::Blob)));
        Check(fx.cloud && fx.cloud->coverage == std::vector<uint8_t>{0, 128, 255, 128} &&
                  fx.cloud->convection == std::vector<uint8_t>{255, 0, 128, 0},
              "effects.cloud-coverage-and-convection-roundtrip");
        Check(fx.wind && fx.water == 29 && fx.ecotopes.snowLine == 1650 && fx.daySeconds == 312,
              "effects.weather-roundtrip");
        Check(fx.ecotopes.Weights({0, 0, 0, 1}, 2400)[tour::MapEcotopes::Alpine] == 1.f,
              "effects.alpine-weight");
        Check(fx.weather.has_value(), "effects.weather-present");
        tour::worldchannels::WeatherChannel weather(1, 100, 256, fx.weather.value());
        auto air = fx.atmosphere;
        Check(air.distanceScale == 1.5f && air.referenceY == 100 && air.heightScale == 2,
              "effects.atmosphere-scale-cooked");
        const auto mixed = weather.Sample({0, .5f, 0, .5f}, 1, 600, air);
        Check(mixed.state == tour::worldchannels::WeatherState::Storm && mixed.storm == .55f &&
                  Near(mixed.temperatureC, 11.f) && mixed.extinction > 0 && mixed.windScale > 1,
              "effects.ecotope-temperature-and-vertical-scale");
        Check(Near(mixed.fogDensityScale, .6f) && Near(mixed.sunScatterScale, .75f),
              "effects.ecotope-shaft-blend");
        const auto summit = weather.Sample({0, 0, 0, 1}, 1, 600, air);
        const auto moving = weather.Sample({0, 0, 0, 1}, 1, 600, air, 0.f, .2f);
        Check(summit.storm == 1.f && moving.state == summit.state && moving.storm > 0 &&
                  moving.storm < summit.storm && fx.ssr.value() && fx.ssgi.value() &&
                  fx.diffuseProbes.value(),
              "effects.fixed-bake-and-weather-transition");
        auto night = weather.Sample({0, 1, 0, 0}, 0, 100, air);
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
                  frame.spriteCount == 1 && frame.sprites[0].life.z == 450 &&
                  frame.sprites[0].life.w == smvk::kParticleShape_Shore,
              "effects.standalone-gpu-shore-emitter");
        Check(frame.Waves().y == 1.75f, "effects.wave-surface-parameters");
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
        Check(frame.Append(leaves, {}, {}, {}, 4, hits) && frame.spriteCount == 2 &&
                  frame.spawnCount == 2 && frame.spawns[0].position.x == 4 &&
                  frame.spawns[0].count == 11 && frame.spawns[1].count == 2 &&
                  frame.spawns[0].emitter == 1 && frame.sprites[1].tail.y > 2.f,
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
        auto invalidWeather = malformed;
        invalidWeather["definition"]["weather"]["ecotopes"]["ocean"] = {{"temperatureC", 10}};
        Check(rejects(invalidWeather), "effects.reject-unknown-weather-ecotope");
        invalidWeather = malformed;
        invalidWeather["definition"]["weather"]["ecotopes"]["cliff"]["fogDensityScale"] = -1;
        Check(rejects(invalidWeather), "effects.reject-negative-fog-scale");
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
