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
    MotionSamples motion;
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
class EcotopeProcedurals final : public tour::IAppElement {
  public:
    EcotopeProcedurals(tour::WorldRenderer& renderer,
                       std::shared_ptr<tour::World*> world,
                       const MapEcotopes& map,
                       const MotionSamples& motion)
        : renderer_(renderer), world_(std::move(world)), map_(map), motion_(motion) {}
    const char* ElementName() const override {
        return "EcotopeProcedurals";
    }
    void onRender(tour::ElementFrame&) override {}
    void onDetach() override {
        if (map_.meshCount || map_.foamCount)
            renderer_.SetProceduralSurfaces(std::nullopt);
        if (map_.fieldCount)
            renderer_.SetWindVolumes({});
        if (map_.spriteCount)
            renderer_.SetWeatherEmitters({});
    }
    void onUpdate(float dt) override {
        if (!*world_ || map_.procedurals.empty())
            return;
        using Wind = tour::worldchannels::WindChannel;
        using Program = tour::ProceduralProgram;
        const auto& channels = (*world_)->channels;
        const auto* wind = channels ? channels->Get<Wind>(Wind::Id) : nullptr;
        elapsed_ += dt;
        const auto& src = (*world_)->terrainSource;
        const auto& m = src.hfield.meta;
        const smvk::terrain::MaskSet masks{&src.masks,
                                           smvk::terrain::BlocksPerAxis(m),
                                           smvk::terrain::kMaskTileRes,
                                           src.maskPages};
        const auto eye = renderer_.CameraPositioner().cameraPosition_;
        const auto bodies = std::span(motion_.bodies).first(motion_.count);
        // A stable source for a single moving box regardless of body count.
        const auto anchor = std::max_element(
            bodies.begin(), bodies.end(), [](auto& a, auto& b) { return a.radius < b.radius; });
        const float speed = bodies.empty() ? 0.f : glm::length(anchor->velocity);
        struct Sample {
            glm::vec3 center;
            Program::Inputs inputs;
            std::array<float, MapEcotopes::Count> weights{};
        };
        auto sample = [&](glm::vec3 p) {
            Sample s{p,
                     {elapsed_,
                      1.f,
                      wind ? wind->Velocity(p.x, p.z, elapsed_) : glm::vec2(0),
                      speed,
                      0}};
            if (p.x >= m.originX && p.x < m.originX + m.worldSize && p.z >= m.originZ &&
                p.z < m.originZ + m.worldSize) {
                s.inputs.height = smvk::terrain::SampleHeight(src.hfield, p.x, p.z);
                s.weights =
                    map_.Weights(smvk::terrain::SampleMaskRGBA(masks, m, m.worldSize, p.x, p.z),
                                 s.inputs.height);
            }
            return s;
        };
        const auto camera = sample(eye);
        const auto moving = bodies.empty() ? camera : sample(anchor->center);
        frame_.Clear();
        for (const auto& binding : map_.procedurals) {
            auto site = [&](const Sample& s) {
                tour::ProceduralFrame::Site result{s.center, s.inputs};
                if (binding.slot != MapEcotopes::Count)
                    result.inputs.weight = s.weights[binding.slot];
                return result;
            };
            if (!frame_.Append(binding.program, site(camera), site(moving), bodies, binding.slot))
                throw std::runtime_error("invalid procedural frame budget");
        }
        if (map_.meshCount || map_.foamCount)
            renderer_.SetProceduralSurfaces(frame_.surfaces);
        if (map_.fieldCount)
            renderer_.SetWindLayers(frame_.wind);
        if (map_.spriteCount)
            renderer_.SetWeatherEmitters(frame_.Emitters());
        if (!logged_ && (!map_.fieldCount || !bodies.empty())) {
            std::fprintf(stderr,
                         "[Procedurals] %zu graphs, %zu GPU sprite rows, %u wind layers, %zu mesh "
                         "streams, %zu foam streams, %zu "
                         "motion sources\n",
                         map_.procedurals.size(),
                         frame_.spriteCount,
                         frame_.wind.Count(),
                         frame_.surfaces.meshCount,
                         frame_.surfaces.foamCount,
                         bodies.size());
            logged_ = true;
        }
    }

  private:
    tour::WorldRenderer& renderer_;
    std::shared_ptr<tour::World*> world_;
    const MapEcotopes& map_;
    const MotionSamples& motion_;
    tour::ProceduralFrame frame_;
    float elapsed_ = 0.f;
    bool logged_ = false;
};

} // namespace app::bistro
