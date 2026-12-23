// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "MapNodes.h"
#include "MountainDescent.h"
#include <Engine/Scene/scene.h>
#include <map>

namespace app::bistro {
inline MountainDescent::Settings ReadDescent(const tour::TransformHierarchy& scene) {
    MountainDescent::Settings result;
    const tour::SchemaAssocRow* course = nullptr;
    const tour::SchemaAssocRow* camera = nullptr;
    for (const auto& row : scene.tables.schemaAssocs) {
        if (row.schemaId != Course && row.schemaId != DescentCamera)
            continue;
        auto& slot = row.schemaId == Course ? course : camera;
        if (slot)
            throw std::runtime_error("ambiguous descent course or camera");
        slot = &row;
    }
    if (!course || !camera)
        throw std::runtime_error("missing descent nodes, recook ForestDescent.tour");
    const auto c = MapFields<11>(*course);
    result.origin = {c[0], c[1], c[2]};
    result.length = c[3];
    result.side = c[4];
    result.spacing = c[5];
    result.sandStart = c[6];
    result.halfRateDistance = c[7];
    result.panoramic = MapIndex(c[8], 2) != 0;
    result.lateral.resize(MapIndex(c[9], 65537));
    result.balls.resize(MapIndex(c[10], MountainDescent::MaxAuthored + 1));
    std::vector<bool> chunks((result.lateral.size() + 31) / 32), actors(result.balls.size());
    std::string source, err;
    const auto rig = MapFields<2>(*camera, &source);
    result.camera.clearance = rig[0];
    result.camera.distanceScale = rig[1];
    std::string graph;
    for (size_t i = 0; i < source.size(); ++i) {
        if (source[i] != '%') {
            graph += source[i];
            continue;
        }
        const auto token = source.substr(i, 3);
        if (token != "%25" && token != "%0A" && token != "%3B")
            throw std::runtime_error("bad camera graph escape");
        graph += token == "%25" ? '%' : token == "%0A" ? '\n' : ';';
        i += 2;
    }
    if (!tour::ParseStateMachineText(graph, result.camera.machine, err))
        throw std::runtime_error(err);
    std::array<std::map<std::string, tour::CinematicShot>, 2> banks;
    for (const auto& row : scene.tables.schemaAssocs) {
        if (row.schemaId == CourseSamples) {
            const auto v = MapFields<33>(row);
            const auto first = MapIndex(v[0], unsigned(result.lateral.size()));
            if (first % 32 || chunks[first / 32])
                throw std::runtime_error("overlapping course samples");
            chunks[first / 32] = true;
            std::copy_n(v.begin() + 1, std::min<size_t>(32, result.lateral.size() - first),
                        result.lateral.begin() + first);
        } else if (row.schemaId == RollingBody) {
            const auto v = MapFields<12>(row);
            const auto index = MapIndex(v[0], unsigned(actors.size()));
            if (actors[index])
                throw std::runtime_error("duplicate rolling body");
            actors[index] = true;
            result.balls[index] = {v[1], v[2], v[3], v[4], v[5],
                                   MountainDescent::Shape(MapIndex(v[6], 3)), v[7], v[8],
                                   {v[9], v[10]}};
            if (MapIndex(v[11], 2))
                result.reflectionSubject = index;
        } else if (row.schemaId == DescentShot) {
            std::string state;
            const auto v = MapFields<17>(row, &state);
            auto& bank = banks[MapIndex(v[0], 2)];
            auto [it, fresh] = bank.try_emplace(state);
            if (!fresh)
                throw std::runtime_error("duplicate camera shot " + state);
            auto& shot = it->second;
            shot.offset = {v[1], v[2], v[3]};
            shot.fovY = v[4];
            shot.lead = v[5];
            shot.response = v[6];
            shot.endOffset = {v[7], v[8], v[9]};
            shot.moveSeconds = v[10];
            shot.speedPullback = v[11];
            shot.minHold = v[12];
            if (MapIndex(v[13], 2))
                shot.screenFollow = tour::ScreenSpaceFollow{{v[14], v[15]}, v[16]};
        }
    }
    if (std::find(chunks.begin(), chunks.end(), false) != chunks.end() ||
        std::find(actors.begin(), actors.end(), false) != actors.end())
        throw std::runtime_error("incomplete descent course");
    for (const auto& state : result.camera.machine.states) {
        if (!banks[0].contains(state) || !banks[1].contains(state))
            throw std::runtime_error("missing camera shot " + state);
        result.camera.shots.push_back(banks[0].at(state));
        result.camera.alternateShots.push_back(banks[1].at(state));
    }
    return result;
}
} // namespace app::bistro
