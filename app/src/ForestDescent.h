// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "BistroValley.h"
#include "MountainDescent.h"
#include <Engine/App/Element.h>
#include <Engine/App/world.h>
#include <Engine/Placement/placement_canopy.h>
#include <Engine/Renderer/WorldRenderer.h>
#include <Engine/Rendergraph/terrain_blocks.h>
#include <Engine/WorldPartition/CloudCoverChannel.h>
#include <Engine/WorldPartition/EcotopeCollections.h>
#include <SDL3/SDL_keyboard.h>
#include <filesystem>
#include <fstream>
#include <map>

namespace app::bistro {

inline nlohmann::json ReadDescent(const std::string& path) {
    std::ifstream in(path);
    if (!in)
        throw std::runtime_error("cannot open forest descent settings " + path);
    auto config = nlohmann::json::parse(in);
    auto& camera = config.at("descent").at("camera");
    const auto graph =
        std::filesystem::path(path).parent_path() / camera.at("graph").get<std::string>();
    std::ifstream source(graph);
    if (!source)
        throw std::runtime_error("cannot open descent camera " + graph.string());
    camera["source"] = std::string(std::istreambuf_iterator<char>(source), {});
    return config;
}

inline void DescentLight(tour::World& world, const nlohmann::json& map) {
    auto& scene = world.m_hierarchy;
    if (map.contains("clouds")) {
        tour::worldchannels::CloudCover clouds;
        const auto& config = map.at("clouds");
        if (!config.is_object())
            throw std::runtime_error("expected a clouds object");
        for (const auto& [key, value] : config.items()) {
            if (key == "coverage")
                continue;
            if (!value.is_number())
                throw std::runtime_error("expected numeric cloud setting " + key);
            if (key == "lowerY")
                clouds.lowerY = value.get<float>();
            else if (key == "upperY")
                clouds.upperY = value.get<float>();
            else if (key == "windX")
                clouds.windX = value.get<float>();
            else if (key == "windZ")
                clouds.windZ = value.get<float>();
            else
                throw std::runtime_error("unknown cloud setting " + key);
        }
        const auto grid = config.find("coverage");
        if (grid == config.end() || !grid->is_array() || grid->size() < 2 || grid->size() > 256)
            throw std::runtime_error("expected a square cloud coverage grid with 2 to 256 rows");
        clouds.side = uint32_t(grid->size());
        for (const auto& row : *grid) {
            if (!row.is_array() || row.size() != clouds.side)
                throw std::runtime_error("cloud coverage must be square");
            for (const auto& weight : row) {
                if (!weight.is_number_integer() || weight < 0 || weight > 255)
                    throw std::runtime_error("expected byte cloud coverage");
                clouds.coverage.push_back(weight.get<uint8_t>());
            }
        }
        if (!clouds.Valid())
            throw std::runtime_error("invalid cloud elevations or wind");
        if (!world.channels)
            world.channels = std::make_unique<tour::worldchannels::WorldChannels>(1);
        const auto& meta = world.terrainSource.hfield.meta;
        if (!tour::worldchannels::CloudCoverChannel::Install(
                *world.channels, meta.originX, meta.originZ, meta.worldSize, std::move(clouds)))
            throw std::runtime_error("cannot install cloud coverage");
    }
    auto light = map.at("daylight");
    auto& settings = scene.renderSettings;
    settings.autoExposure = light.at("autoExposure");
    settings.bloomEnabled = light.at("bloomEnabled");
    settings.bloomThreshold = light.at("bloomThreshold");
    settings.exposureEvBias = light.at("exposureEvBias");
    settings.exposureMin = light.at("exposureMin");
    settings.exposureMax = light.at("exposureMax");
    for (auto key : {"autoExposure",
                     "bloomEnabled",
                     "bloomThreshold",
                     "exposureEvBias",
                     "exposureMin",
                     "exposureMax"})
        light.erase(key);
    auto& env = scene.defaultEnvironment;
    env.fogQuality = 2;
    env.volumetricSteps = 56;
    env.volumetricMaxDistance = 1450.f;
    env.volumetricUseSun = true;
    ApplyAtmosphere(env, light, &settings);
    // Keep the authored sun through bind-time light election. The scene
    // resolver seeds volumetrics and exposure only for authored environments.
    scene.environment = env;
    scene.envAuthored = true;
}

// The course solver runs independently of graphics (including when seeking).
// Cache only terrain windows touched by the pack. No visibility readback or
// camera-dependent simulation and no collision bodies for distant trees.
class LocalForest {
  public:
    void Update(const tour::World& world, glm::vec2 center) {
        const auto& src = world.terrainSource;
        const auto count = src.ecotopeCollections ? src.ecotopeCollections->canopy.size() : 0;
        if (!count)
            return;
        if (shapes_.empty()) {
            for (auto id : src.ecotopeCollections->canopy) {
                const auto& uri = src.ecotopeCollections->assets[id].uri;
                const auto entry = std::find_if(
                    world.drawItems.begin(), world.drawItems.end(), [&](const auto& item) {
                        if (item.mesh >= world.meshLocations.size())
                            return false;
                        const auto& loc = world.meshLocations[item.mesh];
                        return loc.cluster && loc.cluster->FindMeshByUri(uri) == loc.handle;
                    });
                if (entry == world.drawItems.end() || !world.GetMesh(entry->mesh))
                    throw std::runtime_error("missing canopy prototype " + uri);
                const auto& geo = world.GetMesh(entry->mesh)->geometry;
                // Approximate the woody core of each species. Exclude the
                // flexible crown and scale the shape with the instance.
                const float height = geo.aabbMax.y - geo.aabbMin.y;
                shapes_.push_back({std::clamp(height * .016f, .11f, .47f), height * .60f});
            }
        }
        if (valid_ && glm::distance(center, anchor_) < 16.f)
            return;
        anchor_ = center;
        valid_ = true;
        const auto& field = src.hfield;
        const auto& meta = field.meta;
        const float size = tour::CanopyConfig::TileSize(meta);
        const tour::WorldMaskGrid masks{
            &src.masks, smvk::terrain::BlocksPerAxis(meta), 256, src.maskPages, meta.resolution};
        const auto lo = center - glm::vec2(80), hi = center + glm::vec2(80);
        const auto first = glm::ivec2(glm::floor(lo / size));
        const auto last = glm::ivec2(glm::floor(hi / size));
        std::erase_if(windows_, [&](const auto& entry) {
            const auto [x, z] = entry.first;
            return x < first.x || z < first.y || x > last.x || z > last.y;
        });
        trunks.clear();
        for (int z = first.y; z <= last.y; ++z)
            for (int x = first.x; x <= last.x; ++x) {
                auto [it, fresh] = windows_.try_emplace({x, z});
                auto& tile = it->second;
                if (fresh && !tour::BuildWorldTileDomain(
                                 field,
                                 masks,
                                 size,
                                 x,
                                 z,
                                 tour::WorldTileHaloMeters(0, meta.hTileSize / float(meta.hRes)),
                                 tile,
                                 tour::CanopyConfig::Stride(meta))) {
                    windows_.erase(it);
                    continue;
                }
                tour::QueryCanopy(tile, {x, 0, z}, shapes_, lo, hi, trunks);
            }
    }
    std::vector<tour::TreeCylinder> trunks;

  private:
    std::vector<tour::TrunkShape> shapes_;
    std::map<std::pair<int, int>, tour::WorldTileData> windows_;
    glm::vec2 anchor_{};
    bool valid_ = false;
};

class ForestDescent final : public tour::IAppElement {
  public:
    ForestDescent(tour::WorldRenderer& renderer,
                  std::shared_ptr<tour::World*> world,
                  const std::string& path,
                  float seek,
                  bool fixed)
        : renderer_(renderer), world_(std::move(world)), config_(ReadDescent(path)),
          run_(config_.at("descent")), seek_(unsigned(120 * seek)), fixed_(fixed) {
        run_.bumps.heightCm = config_.value("snowBumpsCm", 0);
        tracks_->bumpHeight = run_.bumps.heightCm * .01f;
        tracks_->snowLine = config_.at("assetPalettes").at("powder").at("snowLine");
    }
    const char* ElementName() const override {
        return "ForestDescent";
    }
    void onRender(tour::ElementFrame&) override {}
    void onResize(smvk::Extent2D extent) override {
        if (extent.width && extent.height)
            aspect_ = float(extent.width) / extent.height;
    }
    void onDetach() override {
        renderer_.SetTerrainTracks({});
        std::fprintf(stderr,
                     "[Descent] elapsed=%.2f station=%.1f ballHits=%u treeHits=%u\n",
                     run_.elapsed,
                     run_.station,
                     run_.impacts,
                     run_.treeHits);
    }
    void onUpdate(float dt) override {
        if (!*world_)
            return;
        auto& world = **world_;
        if (nodes_.empty())
            Bind(world);
        const bool j = SDL_GetKeyboardState(nullptr)[SDL_SCANCODE_J];
        if (j && !jDown_)
            run_.TogglePanorama();
        jDown_ = j;
        const auto& src = world.terrainSource;
        const auto& meta = src.hfield.meta;
        const smvk::terrain::MaskSet masks{
            &src.masks, smvk::terrain::BlocksPerAxis(meta), 256, src.maskPages};
        auto ground = [&](float x, float z) {
            return smvk::terrain::SampleHeight(src.hfield, x, z);
        };
        auto paint = [&](float x, float z) {
            return smvk::terrain::SampleMaskRGBA(masks, meta, meta.worldSize, x, z);
        };
        auto step = [&] {
            const float u = float(run_.station);
            forest_.Update(world, {run_.CourseX(u), run_.summit.z - u});
            if (run_.Step(ground, paint, forest_.trunks)) {
                std::fprintf(stderr,
                             "[Descent] water reached. %zu bodies, %u trunk impacts\n",
                             run_.bodies.size(),
                             run_.treeHits);
                run_.Reset();
                tracks_->Clear();
                last_ = {};
                canopyLift_ = 0;
                run_.Step(ground, paint);
            }
            StampContacts();
        };
        for (; seek_; --seek_) {
            step();
            if (!(seek_ & 1))
                (void)Camera(2 * MountainDescent::StepSeconds, ground);
        }
        ticks_ += fixed_ ? 2. : std::clamp(double(dt), 0., .05) * 120.;
        const int steps = int(ticks_);
        if (!steps)
            return;
        ticks_ -= steps;
        for (int i = 0; i < steps; ++i)
            step();
        auto& scene = world.m_hierarchy;
        for (size_t i = 0; i < nodes_.size(); ++i) {
            const auto& body = run_.bodies[i];
            auto model =
                glm::scale(glm::mat4_cast(body.DisplayRotation()), glm::vec3(run_.group[i].radius));
            model[3] = glm::vec4(run_.subjects[i].center, 1);
            scene.localTransform[nodes_[i]] = model;
            tour::markAsChanged(scene, int(nodes_[i]));
        }
        for (const auto& [node, body] : lights_) {
            scene.localTransform[node][3] = glm::vec4(run_.subjects[body].center, 1);
            tour::markAsChanged(scene, int(node));
        }
        tour::recalculateGlobalTransforms(scene);
        const auto frame = Camera(steps * MountainDescent::StepSeconds, ground);
        renderer_.CameraPositioner().lookAt(
            frame.eye, frame.target, tour::ResolveLookAtUp(frame.eye, frame.target));
        renderer_.SetSceneFovY(frame.fovY);
        if (frame.cut)
            renderer_.NotifyCameraCut();
        if (frame.cut || !frames_ || frames_ % 120 == 0)
            std::fprintf(
                stderr,
                "[Descent] t=%.2f shot=%s station=%.1f y=%.1f trunks=%zu hits=%u trackPages=%zu\n",
                run_.elapsed,
                run_.Shot().data(),
                run_.station,
                run_.subjects[1].center.y,
                forest_.trunks.size(),
                run_.treeHits,
                tracks_->Pages());
        ++frames_;
    }

  private:
    template <class Ground> tour::CinematicFrame Camera(float dt, Ground& ground) {
        auto frame = run_.Frame(dt, aspect_, ground);
        // Avoid cutting through nearby crowns. Allow branches farther down
        // the sight line to frame the pack. Ease back down after leaving a grove.
        float need = 0;
        const glm::vec2 eye(frame.eye.x, frame.eye.z);
        const glm::vec2 ray = glm::vec2(frame.target.x, frame.target.z) - eye;
        const float inv = 1.f / std::max(glm::dot(ray, ray), .01f);
        // Wide shots can put the eye outside the collision query.
        const float u = float(run_.station);
        const glm::vec2 pack(run_.CourseX(u), run_.summit.z - u);
        const bool remote = glm::distance(eye, pack) > 40.f;
        if (remote)
            viewForest_.Update(**world_, eye);
        for (const auto& tree : remote ? viewForest_.trunks : forest_.trunks) {
            const glm::vec2 delta = glm::vec2(tree.root.x, tree.root.z) - eye;
            const float t = std::clamp(glm::dot(delta, ray) * inv, 0.f, .42f);
            const float height = tree.height / .60f;
            const float radius = std::clamp(.19f * height, 1.5f, 4.f);
            const float distance = glm::length(delta - t * ray);
            if (distance > radius + 10.f)
                continue;
            const float y = glm::mix(frame.eye.y, frame.target.y, t);
            const float clearance = (tree.root.y + height + 1.f - y) / (1.f - t);
            const float weight = 1.f - glm::smoothstep(radius, radius + 10.f, distance);
            need = std::max(need, weight * clearance);
        }
        canopyLift_ = frame.cut ? need : std::max(need, canopyLift_ - 9.f * dt);
        frame.eye.y += canopyLift_;
        return frame;
    }

    void StampContacts() {
        for (size_t i = 0; i < run_.bodies.size(); ++i) {
            const auto& body = run_.bodies[i];
            const auto& ball = run_.group[i];
            const auto& center = run_.subjects[i].center;
            auto& prev = last_[i];
            const float depth = body.penetration - body.air;
            if (depth < .005f || body.waterAge >= 0) {
                prev.reset();
                continue;
            }
            const glm::vec2 p(center.x, center.z - body.contactOffset);
            if (prev && glm::distance(*prev, p) < .1f)
                continue;
            const float halfWidth =
                ball.halfLength + (ball.shape == MountainDescent::Shape::Cylinder
                                       ? 0.f
                                       : std::sqrt(depth * (2.f * ball.radius - depth)));
            tracks_->Stamp(
                prev.value_or(p), p, halfWidth, depth, center.y > tracks_->snowLine ? 1.f : .35f);
            prev = p;
        }
    }
    void Bind(tour::World& world) {
        renderer_.SeedAtmosphere(ReadAtmosphereScale(config_));
        renderer_.SetTerrainTracks(tracks_);
        auto& scene = world.m_hierarchy;
        for (size_t i = 0; i < run_.group.size(); ++i) {
            const glm::vec3 spawn(-879.f + 4.f * float(i), 3265.f, -113.f);
            const auto matches = [&](const auto& r) {
                return glm::length(glm::vec3(scene.globalTransform[r.node][3]) - spawn) < .01f;
            };
            auto it = std::find_if(world.drawItems.begin(), world.drawItems.end(), matches);
            if (it == world.drawItems.end() || scene.hierarchy[it->node].parent != -1)
                throw std::runtime_error("ForestDescent is missing a rolling body root");
            nodes_.push_back(it->node);
            for (const auto& light : scene.tables.lights)
                if (matches(light) && light.node != it->node &&
                    scene.hierarchy[light.node].parent == -1)
                    lights_.emplace_back(light.node, i);
        }
    }
    tour::WorldRenderer& renderer_;
    std::shared_ptr<tour::World*> world_;
    nlohmann::json config_;
    MountainDescent run_;
    LocalForest forest_, viewForest_;
    std::shared_ptr<tour::TerrainTracks> tracks_ = std::make_shared<tour::TerrainTracks>();
    std::array<std::optional<glm::vec2>, MountainDescent::MaxBalls> last_{};
    std::vector<tour::NodeId> nodes_;
    std::vector<std::pair<tour::NodeId, size_t>> lights_;
    unsigned seek_, frames_ = 0;
    bool fixed_, jDown_ = false;
    float aspect_ = 16.f / 9;
    float canopyLift_ = 0;
    double ticks_ = 0;
};
} // namespace app::bistro
