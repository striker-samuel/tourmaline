// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "BistroValley.h"
#include <Engine/Renderer/WorldRenderer.h>
#include <Engine/Rendergraph/terrain_blocks.h>
#include <Engine/WorldPartition/NavMeshChannel.h>

namespace app::bistro {

// Use the original CPU terrain, independently of the visible GPU LOD.
// The prototype has no CPU representation of GPU-placed building shells.
inline bool BuildNavigation(tour::worldchannels::NavMeshChannel& channel,
                            const tour::TerrainSource& source,
                            glm::dvec2 center,
                            std::optional<float> waterLevel) {
    using Column = tour::worldchannels::NavMeshChannel::Column;
    const auto& field = source.hfield;
    const auto& m = field.meta;
    if (!source.hasTerrain || !field.valid() || (waterLevel && !std::isfinite(*waterLevel)))
        return channel.Build(center.x, center.y, {});
    const smvk::terrain::MaskSet masks{&source.masks,
                                       smvk::terrain::BlocksPerAxis(m),
                                       smvk::terrain::kMaskTileRes,
                                       source.maskPages};
    const size_t count = size_t(masks.tilesPerAxis) * masks.tilesPerAxis;
    const size_t bytes = m.resolution.MaskBytes(masks.res);
    if (source.masks.size() != count ||
        (masks.pages ? !masks.pages->Matches(count, bytes)
                     : !std::all_of(source.masks.begin(),
                                    source.masks.end(),
                                    [bytes](const auto& t) { return t.size() == bytes; })))
        return channel.Build(center.x, center.y, {});
    return channel.Build(center.x, center.y, [&](double x, double z) -> std::optional<Column> {
        if (x < m.originX || x >= m.originX + m.worldSize || z < m.originZ ||
            z >= m.originZ + m.worldSize)
            return std::nullopt;
        const auto paint =
            smvk::terrain::SampleMaskBytes(masks, m, m.worldSize, float(x), float(z));
        if (paint.a < 128)
            return std::nullopt;
        const float h = smvk::terrain::SampleHeight(field, float(x), float(z));
        if (waterLevel && h <= *waterLevel)
            return std::nullopt;
        return Column{h};
    });
}

inline tour::DebugDrawList NavigationPreview(const tour::NavMeshAsset& mesh,
                                             const std::vector<tour::NavPoint>& route) {
    using Channel = tour::worldchannels::NavMeshChannel;
    constexpr auto overlay = tour::DebugDepthMode::Always;
    tour::DebugDrawList draw;
    auto point = [](tour::NavPoint p) { return glm::vec3(p.x, p.y, p.z); };
    for (const auto& t : mesh.triangles) {
        for (unsigned i = 0; i < 3; ++i)
            draw.Line(point(mesh.vertices[t.vertices[i]]),
                      point(mesh.vertices[t.vertices[(i + 1) % 3]]),
                      {0.05f, 0.45f, 0.55f},
                      overlay);
    }
    if (route.empty())
        return draw;
    for (size_t i = 1; i < route.size(); ++i) {
        const auto a = point(route[i - 1]), b = point(route[i]);
        const auto lateral = glm::cross(b - a, glm::vec3(0, 1, 0));
        if (glm::dot(lateral, lateral) < 1e-8f)
            continue;
        const auto step = glm::normalize(lateral) * 0.06f;
        for (int j = -2; j <= 2; ++j)
            draw.Line(a + float(j) * step, b + float(j) * step, {1, 0.55f, 0}, overlay);
    }
    for (auto foot : {point(route.front()), point(route.back())}) {
        for (int i = 0; i < 24; ++i) {
            const auto rim = [&](int j) {
                const double a = j * 6.283185307179586 / 24;
                return foot +
                       glm::vec3(Channel::Radius * std::cos(a), 0, Channel::Radius * std::sin(a));
            };
            const glm::vec3 a = rim(i), b = rim(i + 1);
            const glm::vec3 head(0, Channel::Height, 0), probe(0, -Channel::ProbeDepth, 0);
            draw.Line(a, b, {1, 1, 1}, overlay);
            draw.Line(a + head, b + head, {1, 1, 1}, overlay);
            draw.Line(a + probe, b + probe, {1, 0.2f, 0}, overlay);
            if (i % 6 == 0) {
                draw.Line(a, a + head, {1, 1, 1}, overlay);
                draw.Line(a, a + probe, {1, 0.2f, 0}, overlay);
            }
        }
    }
    return draw;
}

inline void InstallNavigation(tour::World& world,
                              tour::WorldRenderer& renderer,
                              const ValleyMap::Navigation& request,
                              std::optional<float> waterLevel) {
    using Channel = tour::worldchannels::NavMeshChannel;
    if (renderer.ActiveMapId() && renderer.ActiveMapId() != request.world)
        throw std::runtime_error("navigation world does not match the active map");
    const auto& resolution = world.terrainSource.hfield.meta.resolution;
    if (!world.channels)
        world.channels =
            std::make_unique<tour::worldchannels::WorldChannels>(request.world, resolution);
    if (!world.channels->Register(std::make_unique<Channel>(request.world, resolution)))
        throw std::runtime_error("cannot register terrain navigation channel");

    auto& channel = *world.channels->Get<Channel>(Channel::Id);
    BuildNavigation(channel, world.terrainSource, (request.start + request.goal) * 0.5, waterLevel);
    std::vector<tour::NavPoint> route;
    channel.FindPath(
        {request.start.x, 0, request.start.y}, {request.goal.x, 0, request.goal.y}, route);
    std::fprintf(stderr,
                 "[BistroTerrain] navigation world=%llu triangles=%zu route=%zu points\n",
                 static_cast<unsigned long long>(request.world),
                 channel.Mesh().triangles.size(),
                 route.size());
    if (request.debug) {
        // Keep a snapshot only. The channel may be rebuilt or removed by gameplay.
        renderer.SetDebugDrawSource([preview = NavigationPreview(channel.Mesh(), route)](
                                        tour::DebugDrawList& draw) { draw = preview; });
        renderer.SetDebugDrawEnabled(true);
    }
}

} // namespace app::bistro
