// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "BistroValley.h"
#include "MountainDescent.h"
#include "SnowTrackStamps.h"
#include <Engine/App/Element.h>
#include <Engine/App/world.h>
#include <Engine/Graph/world_effects.h>
#include <Engine/Placement/placement_canopy.h>
#include <Engine/Renderer/WorldRenderer.h>
#include <Engine/Rendergraph/terrain_blocks.h>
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
        const tour::WorldMaskGrid masks{&src.masks,
                                        smvk::terrain::BlocksPerAxis(meta),
                                        256,
                                        src.maskPages,
                                        meta.resolution,
                                        src.ecotopeCollections};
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
                  bool fixed,
                  bool stress500)
        : renderer_(renderer), world_(std::move(world)), config_(ReadDescent(path)),
          run_(config_.at("descent"), stress500), seek_(unsigned(120 * seek)), fixed_(fixed) {
        const auto& balls = config_.at("descent").at("balls");
        for (size_t i = 0; i < balls.size(); ++i)
            if (balls[i].value("finish", "") == "Chrome")
                reflectionSubject_ = i;
    }
    // Finish spawning before the renderer allocates scene tables and registers
    // GPU instances. Keep the durable handles across the single page merge.
    void PrepareStress(tour::World& world) {
        if (run_.stressSources.empty())
            return;
        extra_.clear();
        const auto roots = AuthoredRoots(world);
        for (size_t source : run_.stressSources) {
            const auto& b = run_.group[roots.size() + extra_.size()];
            glm::mat4 transform(b.radius);
            transform[3] = glm::vec4(run_.summit + glm::vec3(b.lane, b.radius, -b.advance), 1);
            auto mesh = world.SpawnMeshFromNode(roots[source], transform, UINT32_MAX);
            if (!mesh)
                throw std::runtime_error("cannot instance a rolling sphere");
            extra_.push_back(mesh);
        }
        world.ResolveAndFixup_pages();
        std::fprintf(stderr,
                     "[Descent] CPU stress: %zu authored + %zu spawned = %zu bodies at 120 Hz\n",
                     roots.size(),
                     extra_.size(),
                     run_.group.size());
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
        renderer_.SetReflectionProbeFocus(std::nullopt);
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
        // Release last run's CPU pages in small batches away from the
        // teleport, when terrain and vegetation also have to change tiles.
        tracks_->ReleaseRetiredPages(16);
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
        if (src.effects)
            src.effects->contactCount = 0;
        auto step = [&] {
            const float u = float(run_.station);
            forest_.Update(world, {run_.CourseX(u), run_.summit.z - u});
            if (run_.Step(ground, paint, forest_.trunks)) {
                std::fprintf(stderr,
                             "[Descent] water reached. %zu bodies, %u trunk impacts\n",
                             run_.bodies.size(),
                             run_.treeHits);
                run_.Reset();
                haveMotion_ = false;
                tracks_->RetirePages();
                last_ = {};
                strokes_ = {};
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
        // Seeking replays physics and stamps but never emits historical hits.
        for (auto& body : run_.bodies)
            body.contact = {};
        for (int i = 0; i < steps; ++i)
            step();
        if (const auto& effects = src.effects) {
            // All bodies solve contacts and leave tracks. Preserve the authored
            // pack's priority in the bounded particle and wind inputs.
            static_assert(MountainDescent::MaxAuthored <= tour::WindVolumes::Capacity);
            effects->bodyCount = 0;
            for (size_t i = 0; i < run_.subjects.size(); ++i) {
                const auto& hit = run_.bodies[i].contact;
                if (hit.surface && (hit.distance > 0 || hit.impact > 0))
                    effects->AddContact(
                        {hit.surface, hit.point, hit.velocity, hit.distance, hit.impact});
                const auto p = run_.subjects[i].center;
                if (haveMotion_ && effects->bodyCount < effects->motion.size()) {
                    auto v = (p - previous_[i]) / (float(steps) * MountainDescent::StepSeconds);
                    if (glm::dot(v, v) > .01f)
                        effects->motion[effects->bodyCount++] = {p, v, run_.group[i].radius};
                }
                previous_[i] = p;
            }
            haveMotion_ = true;
        }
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
        if (reflectionSubject_ && *reflectionSubject_ < run_.subjects.size())
            renderer_.SetReflectionProbeFocus(run_.subjects[*reflectionSubject_].center);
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
                strokes_[i] = {};
                continue;
            }
            const glm::vec2 p(center.x, center.z - body.contactOffset);
            if (prev && glm::distance(*prev, p) < .1f)
                continue;
            const float halfWidth =
                ball.halfLength + (ball.shape == MountainDescent::Shape::Cylinder
                                       ? 0.f
                                       : std::sqrt(depth * (2.f * ball.radius - depth)));
            if (tour::snow::AlpineWeight(tracks_->snowLine, center.y) > 0.f) {
                snowStamps_.Sweep(
                    *tracks_, strokes_[i], i, ball.shape, prev.value_or(p), p, halfWidth, depth);
            } else {
                tracks_->Stamp(prev.value_or(p), p, halfWidth, depth, .35f);
            }
            prev = p;
        }
    }
    std::vector<tour::NodeId> AuthoredRoots(const tour::World& world) const {
        std::vector<tour::NodeId> roots;
        const auto& scene = world.m_hierarchy;
        for (size_t i = 0; i < config_.at("descent").at("balls").size(); ++i) {
            const glm::vec3 spawn(-879.f + 4.f * float(i), 3265.f, -113.f);
            const auto matches = [&](const auto& r) {
                return glm::length(glm::vec3(scene.globalTransform[r.node][3]) - spawn) < .01f;
            };
            auto it = std::find_if(world.drawItems.begin(), world.drawItems.end(), matches);
            if (it == world.drawItems.end() || scene.hierarchy[it->node].parent != -1)
                throw std::runtime_error("ForestDescent is missing a rolling body root");
            roots.push_back(it->node);
        }
        return roots;
    }
    void Bind(tour::World& world) {
        const auto& fx = world.terrainSource.effects;
        if (!fx)
            throw std::runtime_error("ForestDescent requires a cooked world.effects definition");
        tracks_->bumpHeight = fx->bumps;
        run_.bumps.heightCm = uint8_t(std::lround(100.f * fx->bumps));
        tracks_->snowLine = fx->ecotopes.snowLine;
        run_.snowLine = tracks_->snowLine;
        renderer_.SetTerrainTracks(tracks_);
        auto& scene = world.m_hierarchy;
        nodes_ = AuthoredRoots(world);
        for (size_t i = 0; i < nodes_.size(); ++i) {
            const auto p = glm::vec3(scene.globalTransform[nodes_[i]][3]);
            for (const auto& light : scene.tables.lights)
                if (light.node != nodes_[i] && scene.hierarchy[light.node].parent == -1 &&
                    glm::length(glm::vec3(scene.globalTransform[light.node][3]) - p) < .01f)
                    lights_.emplace_back(light.node, i);
        }
        for (auto handle : extra_) {
            const auto node = world.MeshEntityNode(handle);
            if (node == UINT32_MAX || tour::IsStaticNode(scene, int(node)) ||
                std::none_of(world.drawItems.begin(), world.drawItems.end(), [&](const auto& draw) {
                    return draw.node == node;
                }))
                throw std::runtime_error("missing dynamic stress mesh after world merge");
            nodes_.push_back(node);
        }
        if (nodes_.size() != run_.group.size())
            throw std::runtime_error("descent render and simulation counts differ");
    }
    std::vector<smvk::MeshEntityHandle> extra_;
    tour::WorldRenderer& renderer_;
    std::shared_ptr<tour::World*> world_;
    nlohmann::json config_;
    MountainDescent run_;
    LocalForest forest_, viewForest_;
    std::shared_ptr<tour::TerrainTracks> tracks_ = std::make_shared<tour::TerrainTracks>();
    std::array<std::optional<glm::vec2>, MountainDescent::MaxBalls> last_{};
    SnowTrackStamps snowStamps_;
    std::array<SnowTrackStamps::Stroke, MountainDescent::MaxBalls> strokes_{};
    std::vector<tour::NodeId> nodes_;
    std::vector<std::pair<tour::NodeId, size_t>> lights_;
    std::array<glm::vec3, MountainDescent::MaxBalls> previous_{};
    bool haveMotion_ = false;
    std::optional<size_t> reflectionSubject_;
    unsigned seek_, frames_ = 0;
    bool fixed_, jDown_ = false;
    float aspect_ = 16.f / 9;
    float canopyLift_ = 0;
    double ticks_ = 0;
};
} // namespace app::bistro
