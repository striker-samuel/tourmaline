// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "BistroNavigation.h"
#include "BistroValley.h"
#include <Engine/App/Element.h>
#include <Engine/Renderer/WorldRenderer.h>
#include <Engine/Rendergraph/placement_pass.h>
#include <Engine/Scene/surface_bumps.h>
#include <algorithm>
#include <optional>
#include <stdexcept>

namespace app::bistro {

// A mixed terrain pak can also contain ordinary, ray-traceable streets.
// Only the origin prototype is hidden and handed to the scatter layer.
// Placement owns the instances. WorldPartition streams the camera window
// and keeps the prototype's static heap ranges shared across its tiles.
struct TerrainPlacement {
    tour::WorldMaskGrid masks;
    tour::PlacementSystem::LayerBinding layer;
    tour::PlacementWorldRuntime runtime;
    tour::SurfaceBumps snowBumps{18};
    MapEcotopes ecotopes;
    nlohmann::json descent;

    void Attach(tour::World& world,
                tour::WorldRenderer& renderer,
                bool shadows,
                std::optional<float> waterLevel,
                const std::string& zoneMap) {
        const auto& src = world.terrainSource;
        const auto& meta = src.hfield.meta;
        if (!src.hasTerrain || !src.hfield.valid() || meta.worldSize != 40000 ||
            meta.gBlock != 1000 || world.drawItems.empty())
            throw std::runtime_error("Bistro terrain requires the 40 km terrain and a shell");
        auto& scene = world.m_hierarchy;
        auto prototype = world.drawItems.begin();
        if (world.drawItems.size() > 1) {
            // Cooked static pages flatten the hierarchy and strip node names.
            // The scene generator reserves the world origin for the shell.
            const auto atOrigin = [&](const auto& draw) {
                return glm::vec3(scene.globalTransform[draw.node][3]) == glm::vec3(0.0f);
            };
            prototype = std::find_if(prototype, world.drawItems.end(), atOrigin);
            if (prototype == world.drawItems.end() ||
                scene.hierarchy[prototype->node].firstChild >= 0 ||
                std::find_if(prototype + 1, world.drawItems.end(), atOrigin) !=
                    world.drawItems.end())
                throw std::runtime_error("expected one origin shell leaf in mixed terrain");
        }
        const auto& item = *prototype;
        const auto* mesh = world.GetMesh(item.mesh);
        if (!mesh || mesh->skinned || mesh->geometry.surfaces.size() != 1)
            throw std::runtime_error("Bistro terrain requires a single-surface static prototype");
        const auto& geo = mesh->geometry;
        const auto& surface = geo.surfaces.front();
        masks = {
            &src.masks, smvk::terrain::BlocksPerAxis(meta), 256, src.maskPages, meta.resolution};
        if (!surface.indexCount || !masks.Valid())
            throw std::runtime_error("Bistro prototype or terrain mask is missing");

        layer.programId = 0x425354524full;
        layer.program.graphSeed = 0x40b15720ull;
        layer.program.nodeId = 1;
        // The generator paints building suitability into G.
        layer.program.instrs = {
            tour::FieldInstr{.op = tour::FieldOp::EcotopeMask, .params = {1.0f, 0.0f, 0.0f, 0.0f}}};
        layer.program.acceptIndex = 0;
        if (waterLevel) {
            // Also handle a changed water level or a pre-river pak. Test
            // actual placement height before spacing and shadow binning.
            layer.program.instrs.push_back({.op = tour::FieldOp::PosY});
            layer.program.instrs.push_back({.op = tour::FieldOp::Smoothstep,
                                            .a = 1,
                                            .params = {*waterLevel + 0.75f, *waterLevel + 2.0f}});
            layer.program.instrs.push_back({.op = tour::FieldOp::Mul, .a = 0, .b = 2});
            layer.program.acceptIndex = 3;
        }
        auto& env = scene.defaultEnvironment;
        env.sunAzimuth = 72.0f;
        env.sunElevation = 14.0f;
        env.fogQuality = 1;
        env.fogDensity = .000115f;
        if (!zoneMap.empty()) {
            auto map = InstallValley(scene, zoneMap);
            ecotopes = std::move(map.ecotopes);
            ecotopes.ApplyPlacement(layer.program);
            renderer.SetTerrainSnowLine(ecotopes.snowLine);
            ecotopes.ApplyMaterials(world.terrainSource.hfield.meta.palette);
            descent = std::move(map.descent);
            world.terrainSource.basalt = map.basalt;
            snowBumps.heightCm = map.snowBumpsCm;
            renderer.SeedAtmosphere(map.air);
            if (map.navigation)
                InstallNavigation(world, renderer, *map.navigation, waterLevel);
            if ((map.clouds || map.wind) && !world.channels)
                world.channels = std::make_unique<tour::worldchannels::WorldChannels>(
                    renderer.ActiveMapId() ? renderer.ActiveMapId() : 1, meta.resolution);
            if (map.wind && !tour::worldchannels::WindChannel::Install(*world.channels,
                                                                       meta.originX,
                                                                       meta.originZ,
                                                                       meta.worldSize,
                                                                       std::move(*map.wind)))
                throw std::runtime_error("cannot install surface wind");
            if (map.clouds) {
                if (!tour::worldchannels::CloudCoverChannel::Install(*world.channels,
                                                                     meta.originX,
                                                                     meta.originZ,
                                                                     meta.worldSize,
                                                                     std::move(*map.clouds)))
                    throw std::runtime_error("cannot install cloud coverage");
            }
        }
        layer.domainKind = tour::DomainKind::Heightfield;
        layer.config.candidatesPerTile = 320;
        layer.config.densityScale = 1.0f;
        layer.config.minScale = 0.7f;
        layer.config.maxScale = 0.9f;
        layer.config.minSpacing = 75.0f;
        tour::Prototype shell{};
        shell.boundsMin = geo.aabbMin;
        shell.boundsMax = geo.aabbMax;
        shell.weight = 1.0f;
        shell.maxDrawDistance = 900.0f;
        layer.prototypes.add(shell);

        runtime.layer = &layer;
        runtime.hfield = &src.hfield;
        runtime.masks = &masks;
        runtime.tileSize = meta.gBlock;
        runtime.haloMeters =
            tour::WorldTileHaloMeters(layer.config.minSpacing, meta.hTileSize / float(meta.hRes));
        runtime.slotBudget = 9; // a 2 km interest square touches at most 3 x 3 tiles
        // A candidate can emit at most one instance. Keep the four extra
        // cascade culls bounded by this layer's actual population.
        runtime.maxInstancesPerTile = layer.config.candidatesPerTile;
        runtime.castDirectionalShadows = shadows;
        tour::PlacementIndirectCmd seed{};
        seed.indexCount = surface.indexCount;
        seed.firstIndex = surface.firstIndex;
        seed.vertexOffset = surface.baseVertex;
        renderer.SetGpuPlacementRuntime(&runtime, &seed, 1, 1000.0f, item.material);

        // Keep the source resident for the indirect draws, with no extra
        // full-size building drawn at the authored origin.
        scene.environment = env;
        scene.envAuthored = true;
        // Keep the original valley benchmark lighting. The prepass now
        // supplies terrain and opaque shell depth for explicit AO runs.
        scene.renderSettings.aoMode = 0;
        auto& model = scene.localTransform[item.node];
        model = glm::mat4(1.0f);
        model[0] = model[1] = model[2] = glm::vec4(0.0f);
        tour::markAsChanged(scene, int(item.node));
        tour::recalculateGlobalTransforms(scene);
        std::fprintf(stderr,
                     "[BistroTerrain] %u x %u tiles, %u candidates/tile, %u slots, %u tris/shell\n",
                     masks.tilesPerAxis,
                     masks.tilesPerAxis,
                     layer.config.candidatesPerTile,
                     runtime.slotBudget,
                     seed.indexCount / 3);
    }
};

// Runs after the camera owner and before the host submits its existing
// particle step. This works with a free camera or a cinematic one.
class EcotopeWeather final : public tour::IAppElement {
  public:
    EcotopeWeather(tour::WorldRenderer& renderer,
                   std::shared_ptr<tour::World*> world,
                   const MapEcotopes& map)
        : renderer_(renderer), world_(std::move(world)), map_(map) {}
    const char* ElementName() const override {
        return "EcotopeWeather";
    }
    void onRender(tour::ElementFrame&) override {}
    void onUpdate(float dt) override {
        if (!*world_)
            return;
        if (!initialized_) {
            for (unsigned i = 0; i < MapEcotopes::Count; ++i) {
                const auto& snow = map_.habitats[i].flakes;
                if (snow.rate == 0)
                    continue;
                slots_[count_] = i;
                auto& row = rows_[count_++];
                row.color = {.52f, .62f, .80f, 11500.f};
                row.size = {snow.size, snow.size * .58f, 1.f, float(6101 + i)};
                row.life = {1.6f, 2.8f, 0.f, float(smvk::kParticleShape_Box)};
                row.fade = {.12f, .26f, .16f, snow.radius};
            }
            initialized_ = true;
            if (count_)
                std::fprintf(stderr, "[Ecotopes] %u ambient snow emitter(s)\n", count_);
        }
        if (!count_)
            return;
        const auto eye = renderer_.CameraPositioner().cameraPosition_;
        using Wind = tour::worldchannels::WindChannel;
        const auto& channels = (*world_)->channels;
        const auto* wind = channels ? channels->Get<Wind>(Wind::Id) : nullptr;
        elapsed_ += dt;
        const auto drift = wind ? wind->Velocity(eye.x, eye.z, elapsed_) : glm::vec2(0.f);
        const auto& src = (*world_)->terrainSource;
        const auto& m = src.hfield.meta;
        std::array<float, MapEcotopes::Count> weights{};
        if (eye.x >= m.originX && eye.x < m.originX + m.worldSize && eye.z >= m.originZ &&
            eye.z < m.originZ + m.worldSize) {
            const smvk::terrain::MaskSet masks{&src.masks,
                                               smvk::terrain::BlocksPerAxis(m),
                                               smvk::terrain::kMaskTileRes,
                                               src.maskPages};
            const auto paint = smvk::terrain::SampleMaskRGBA(masks, m, m.worldSize, eye.x, eye.z);
            weights = map_.Weights(paint, smvk::terrain::SampleHeight(src.hfield, eye.x, eye.z));
        }
        for (unsigned i = 0; i < count_; ++i) {
            const auto slot = slots_[i];
            const auto& snow = map_.habitats[slot].flakes;
            const auto v = snow.velocity + glm::vec3(drift.x, 0.f, drift.y);
            const float speed = glm::length(v);
            rows_[i].direction = glm::vec4(speed > 0.f ? v : glm::vec3(0, -1, 0), .28f);
            rows_[i].velocity = {.75f * speed, 1.25f * speed, .04f, .045f};
            rows_[i].position = glm::vec4(eye, snow.radius);
            rows_[i].life.z = snow.rate * weights[slot];
            rows_[i].tail.z = weights[slot];
        }
        renderer_.SetWeatherEmitters({rows_.data(), count_});
    }

  private:
    tour::WorldRenderer& renderer_;
    std::shared_ptr<tour::World*> world_;
    const MapEcotopes& map_;
    std::array<smvk::ParticleEmitterGpu, MapEcotopes::Count> rows_{};
    std::array<unsigned, MapEcotopes::Count> slots_{};
    unsigned count_ = 0;
    float elapsed_ = 0.f;
    bool initialized_ = false;
};

} // namespace app::bistro
