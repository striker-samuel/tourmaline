// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "BistroNavigation.h"
#include "BistroValley.h"
#include <Engine/Renderer/WorldRenderer.h>
#include <Engine/Rendergraph/placement_pass.h>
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

    void Attach(tour::World& world,
                tour::WorldRenderer& renderer,
                bool shadows,
                std::optional<float> waterLevel,
                bool zones) {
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
        if (zones) {
            // Wetland B suppresses new sites before the spacing pass.
            // Keep the pre-existing footprint and water-level tests.
            auto& ops = layer.program.instrs;
            const auto wet = static_cast<uint32_t>(ops.size());
            ops.push_back({.op = tour::FieldOp::EcotopeMask, .params = {2.0f}});
            ops.push_back({.op = tour::FieldOp::Invert, .a = wet});
            ops.push_back(tour::OpMul(layer.program.acceptIndex, wet + 1));
            layer.program.acceptIndex = wet + 2;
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
        const auto* material = world.GetMaterial(item.material);
        runtime.meshSources[0] = material && material->alphaMode == tour::AlphaMode::Opaque
                                     ? tour::PlacementMeshSource::FromMesh(item.mesh, *mesh)
                                     : tour::PlacementMeshSource{};
        tour::PlacementIndirectCmd seed{};
        seed.indexCount = surface.indexCount;
        seed.firstIndex = surface.firstIndex;
        seed.vertexOffset = surface.baseVertex;
        if (!renderer.AddGpuPlacementRuntime(runtime, {&seed, 1}, 1000.0f, item.material))
            throw std::runtime_error("cannot register Bistro placement layer");

        // Keep the source resident for the indirect draws, with no extra
        // full-size building drawn at the authored origin.
        // Raking light across the valley makes distant ridge shadows visible.
        // Scope this look to the dedicated stress scene.
        auto& env = scene.defaultEnvironment;
        if (!zones) {
            env.sunAzimuth = 72.0f;
            env.sunElevation = 14.0f;
            env.fogQuality = 1;
            env.fogDensity = 0.000115f;
        }
        if (zones) {
            const auto map = ReadValley(scene);
            world.terrainSource.basalt = map.basalt;
            renderer.SeedAtmosphere(map.air);
            if (map.navigation)
                InstallNavigation(world, renderer, *map.navigation, waterLevel);
        }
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

} // namespace app::bistro
