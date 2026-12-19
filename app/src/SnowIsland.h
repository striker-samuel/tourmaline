// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "MapEcotopes.h"
#include "MountainDescent.h"

#include <Engine/App/Element.h>
#include <Engine/App/world.h>
#include <Engine/Renderer/WorldRenderer.h>
#include <Engine/Rendergraph/terrain_blocks.h>
#include <Engine/Rendergraph/terrain_hfield.h>
#include <Engine/WorldFields/SurfaceCompression.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>

namespace app::bistro {

// The short test uses a standalone landing. The descent applies compression
// directly to the streamed terrain, following the lead sphere with detail.
class SnowIsland final : public tour::IAppElement {
  public:
    SnowIsland(tour::WorldRenderer& renderer,
               std::shared_ptr<tour::World*> world,
               bool fixedStep,
               const tour::SurfaceBumps& bumps,
               const nlohmann::json& descent,
               MotionSamples& motion)
        : renderer_(renderer), world_(std::move(world)), fixedStep_(fixedStep), bumps_(bumps),
          descentConfig_(descent), motion_(motion) {}
    const char* ElementName() const override {
        return "SnowIsland";
    }
    void onRender(tour::ElementFrame&) override {}
    void onDetach() override {
        motion_.count = 0;
        if (descent_)
            renderer_.SetDdgiFocus(std::nullopt);
        if (reflectionSubject_)
            renderer_.SetReflectionProbeFocus(std::nullopt);
    }
    bool TogglePanorama() {
        if (!descent_)
            return false;
        std::fprintf(
            stderr, "[Descent] camera=%s\n", descent_->TogglePanorama() ? "panoramic" : "follow");
        return true;
    }
    void onResize(smvk::Extent2D extent) override {
        if (extent.width && extent.height)
            aspect_ = float(extent.width) / extent.height;
    }

    void onUpdate(float dt) override {
        if (!*world_)
            return;
        auto& world = **world_;
        if (!snow_)
            Bind(world);
        auto& scene = world.m_hierarchy;
        // Accumulate in ticks so an irregular viewport cadence generates
        // exactly the same contacts as a fixed-rate benchmark.
        ticks_ += fixedStep_ ? 2. : std::clamp(double(dt), 0., .05) * 120.;
        if (descent_) {
            Follow(world);
            return;
        }
        bool moved = false;
        int steps = 0;
        while (ticks_ >= 1.) {
            ticks_ -= 1.;
            ++steps;
            const bool fresh = tick_ == 0;
            if (fresh) {
                motionValid_ = false;
                snow_->Reset();
                if (!snow_->StampTexture(drift_,
                                         center_,
                                         snow_->Surface().rotation * glm::vec3(0, 0, -1),
                                         {46, 46},
                                         -(.038f + bumps_.heightCm * .01f)))
                    throw std::runtime_error("snow run could not seed the powder surface");
                nextClump_.fill(0);
            }
            for (size_t i = 0; i < rolls_.size(); ++i) {
                auto& roll = rolls_[i];
                const auto& ball = SnowRun::Balls[i];
                if (fresh)
                    roll.Reset(ball, bumps_);
                if (!roll.Advance(ball, bumps_, tick_) && !fresh)
                    continue;
                moved = true;
                Stamp(i);
            }
            tick_ = (tick_ + 1) % SnowRun::LoopTicks;
        }
        if (!steps)
            return;
        motion_.count = 0;
        if (!moved)
            return;
        const auto slope = snow_->Surface().rotation;
        for (size_t i = 0; i < rolls_.size(); ++i) {
            const float radius = SnowRun::Balls[i].radius;
            const auto local = rolls_[i].bottom + glm::vec3(0, .72f * radius, 0);
            auto model = glm::scale(glm::mat4_cast(slope * rolls_[i].rotation), glm::vec3(radius));
            model[3] = glm::vec4(glm::vec3(center_) + slope * local, 1);
            TrackMotion(i, glm::vec3(model[3]), radius, steps);
            scene.localTransform[nodes_[i]] = model;
            tour::markAsChanged(scene, int(nodes_[i]));
        }
        motionValid_ = true;
        tour::recalculateGlobalTransforms(scene);
    }

  private:
    static constexpr glm::dvec3 center_{-875, 3260, -125};
    void TrackMotion(size_t i, glm::vec3 center, float radius, int steps) {
        static_assert(MountainDescent::MaxBalls <= tour::WindVolumes::Capacity);
        if (motionValid_) {
            auto v = (center - previous_[i]) / (float(steps) * SnowRun::Step);
            if (glm::dot(v, v) > .01f)
                motion_.bodies[motion_.count++] = {center, v, radius};
        }
        previous_[i] = center;
    }
    void Follow(tour::World& world) {
        auto& run = *descent_;
        auto ground = [&](float x, float z) {
            return smvk::terrain::SampleHeight(world.terrainSource.hfield, x, z);
        };
        const auto& src = world.terrainSource;
        const auto& meta = src.hfield.meta;
        const smvk::terrain::MaskSet masks{
            &src.masks, smvk::terrain::BlocksPerAxis(meta), 256, src.maskPages};
        auto paint = [&](float x, float z) {
            return smvk::terrain::SampleMaskRGBA(masks, meta, meta.worldSize, x, z);
        };
        int steps = 0;
        while (ticks_ >= 1.) {
            ticks_ -= 1.;
            ++steps;
            if (run.Step(ground, paint)) {
                const auto arrived = std::count_if(run.bodies.begin(),
                                                   run.bodies.end(),
                                                   [](const auto& b) { return b.waterAge >= 0; });
                std::fprintf(stderr,
                             "[Descent] loop water=%zu/%zu sand strokes=%u impacts=%u\n",
                             size_t(arrived),
                             run.bodies.size(),
                             sandStrokes_,
                             run.impacts);
                sandStrokes_ = 0;
                run.Reset();
                for (auto* tile : slopeTiles_) {
                    tile->Reset();
                }
                tracks_ = {};
                motionValid_ = false;
                run.Step(ground, paint);
            }
        }
        if (!steps)
            return;
        auto& scene = world.m_hierarchy;
        motion_.count = 0;
        unsigned halfRate = 0;
        glm::vec3 center{};
        for (size_t i = 0; i < run.subjects.size(); ++i) {
            const auto& sphere = run.subjects[i];
            auto& body = run.bodies[i];
            center += sphere.center;
            if (body.waterAge < 0)
                TrackMotion(i, sphere.center, sphere.radius, steps);
            halfRate += body.tick.half;
            if (body.pendingSplash) {
                renderer_.SpawnParticleBurst(
                    sphere.center, {540, 820, 1100}, 9.f * sphere.radius, .12f, 1.3f, 48);
                body.pendingSplash = false;
            }
            StampTrack(run, i);
            // A featureless, isotropic chrome sphere has no visible spin.
            // Keep the physics rotation, but don't smear world reflections
            // with tangential motion vectors from the rotating tessellation.
            const auto rotation =
                reflectionSubject_ == i ? glm::mat4(1.f) : glm::mat4_cast(body.DisplayRotation());
            auto model = glm::scale(rotation, glm::vec3(run.group[i].radius));
            model[3] = glm::vec4(sphere.center, 1);
            scene.localTransform[nodes_[i]] = model;
            tour::markAsChanged(scene, int(nodes_[i]));
        }
        motionValid_ = true;
        for (const auto& [node, body] : lightFollowers_) {
            scene.localTransform[node][3] = glm::vec4(run.subjects[body].center, 1);
            tour::markAsChanged(scene, int(node));
        }
        tour::recalculateGlobalTransforms(scene);
        renderer_.SetTerrainDetailFocus(run.subjects[1].center, bumps_.heightCm);
        renderer_.SetDdgiFocus(center / float(run.subjects.size()));
        if (reflectionSubject_)
            renderer_.SetReflectionProbeFocus(run.subjects[*reflectionSubject_].center);
        const auto frame = run.Frame(steps * SnowRun::Step, aspect_, ground);
        renderer_.CameraPositioner().lookAt(
            frame.eye, frame.target, tour::ResolveLookAtUp(frame.eye, frame.target));
        renderer_.SetSceneFovY(frame.fovY);
        if (frame.cut) {
            renderer_.NotifyCameraCut();
            std::fprintf(stderr,
                         "[Descent] t=%.2f shot=%s station=%.1f speed=%.1f air=%.2f y=%.1f "
                         "eye=(%.1f,%.1f,%.1f) half=%u/%zu meadow=%.2f sand=%.2f\n",
                         run.elapsed,
                         run.Shot().data(),
                         run.station,
                         run.motion.speed,
                         run.motion.airHeight,
                         run.subjects[1].center.y,
                         frame.eye.x,
                         frame.eye.y,
                         frame.eye.z,
                         halfRate,
                         run.subjects.size(),
                         run.surface.grass,
                         run.surface.sand);
        }
    }

    // Sweep one texture stamp between consecutive contact points, even if
    // the renderer consumes several fixed ticks. Repeat across patch edges.
    struct Track {
        glm::vec2 point{};
        int shoulder = -1;
        bool active = false;
    };
    void StampTrack(const MountainDescent& run, size_t i) {
        const auto& sphere = run.subjects[i];
        const float u = run.summit.z - sphere.center.z;
        auto& track = tracks_[i];
        const auto& ball = run.group[i];
        const auto& body = run.bodies[i];
        const float depth = body.penetration;
        if (depth < .005f || body.air > .2f || body.waterAge >= 0) {
            track.active = false;
            return;
        }
        const glm::vec2 p(sphere.center.x, u + body.contactOffset);
        const auto prev = track.active ? track.point : p;
        const float distance = glm::length(p - prev);
        if (track.active && distance < .15f)
            return;
        const auto mid = .5f * (p + prev);
        const auto axis = distance > .001f ? (p - prev) / distance : glm::vec2(0, 1);
        const float diameter = 2 * std::sqrt(depth * (2 * ball.radius - depth));
        const bool cylinder = ball.shape == MountainDescent::Shape::Cylinder;
        const float width = 2 * ball.halfLength + (cylinder ? 0.f : diameter);
        const auto stamp = cylinder ? roller_ : (ball.halfLength > 0 ? pill_ : groove_);
        const int shoulder = int(p.y / 1.6f);
        const bool deposit = shoulder != track.shoulder;
        const float reach = distance + width + 2;
        for (auto* tile : slopeTiles_) {
            const auto& d = tile->Surface();
            const float top = run.summit.z - float(d.origin.z);
            if (mid.y + reach < top - d.width || mid.y - reach > top)
                continue;
            // Views that did not submit the previous frame may still own
            // their queued stamps. Never overwrite an in-flight batch.
            if (tile->Pending(0).count + 1u + deposit > tour::SurfaceCompression::MaxStamps)
                continue;
            auto pos = [&](glm::vec2 local) {
                return glm::dvec3(local.x, 0, run.summit.z - local.y);
            };
            const auto heading = glm::vec3(axis.x, 0, -axis.y);
            if (!tile->StampTexture(
                    stamp, pos(mid), heading, {width, distance * 1.2f + diameter}, depth))
                throw std::runtime_error("invalid descent track");
            if (u >= run.sandStart)
                ++sandStrokes_;
            if (deposit) {
                const auto edge =
                    p + glm::vec2(axis.y, -axis.x) * ((shoulder & 1) ? .62f : -.62f) * width;
                if (!tile->StampTexture(clumps_[(shoulder + i) % clumps_.size()],
                                        pos(edge),
                                        heading,
                                        {.64f * width, std::max(1.8f, .55f * diameter)},
                                        -.65f * depth,
                                        shoulder & 1))
                    throw std::runtime_error("invalid descent shoulder");
            }
        }
        track = {p, shoulder, true};
    }
    void Stamp(size_t i) {
        const auto& p = rolls_[i].bottom;
        const float radius = SnowRun::Balls[i].radius;
        const float sink = .28f * radius - p.y;
        // A hop leaves a shallower track or a gap. The centre of the ball
        // follows the firm layer, never the loose ridge it just deposited.
        if (sink <= 0)
            return;
        const float contact = std::sqrt(sink * (2 * radius - sink));
        if (!snow_->StampLocal({32. + p.x, 32. + p.z}, contact, sink))
            throw std::runtime_error("snow run exceeded the surface contact queue");

        // Seed both shoulders by distance, independent of presentation rate.
        const int k = int((13.f - p.z) / .32f);
        if (k < nextClump_[i])
            return;
        nextClump_[i] = k + 1;
        const auto slope = snow_->Surface().rotation;
        std::minstd_rand rng(unsigned(13241 + 9187 * k + 76157 * i));
        auto unit = [&] { return float(rng()) / float(rng.max()); };
        for (int side : {-1, 1}) {
            const auto id = clumps_[rng() % clumps_.size()];
            const double x = p.x + side * (contact + .06 + .24 * unit());
            const double z = p.z + .15 * (unit() - .5);
            const auto pos = center_ + glm::dquat(slope) * glm::dvec3(x, 0, z);
            const float turn = 6.2831853f * unit();
            const auto heading = slope * glm::vec3(std::cos(turn), 0, std::sin(turn));
            const float size = radius * (.52f + .64f * unit());
            const float rise =
                bumps_.At({float(x), float(z)}).height + sink * (.25f + .44f * unit());
            if (!snow_->StampTexture(id, pos, heading, {size, size}, -rise, side < 0))
                throw std::runtime_error("snow run exceeded the clump stamp budget");
        }
    }
    // Generate the small R8 palette once. Shapes are clusters of overlapping
    // lobes with a transparent perimeter so a rotated stamp has no box edge.
    std::shared_ptr<tour::StampPalette> PowderPalette() {
        auto palette = std::make_shared<tour::StampPalette>();
        std::minstd_rand rng(73538);
        auto unit = [&] { return float(rng()) / float(rng.max()); };
        for (size_t i = 0; i < clumps_.size(); ++i) {
            std::array<uint8_t, 32 * 32> mask{};
            for (int lobe = 0; lobe < 13; ++lobe) {
                const float angle = 6.2831853f * unit(), r = lobe ? 11 * unit() : 0;
                const float cx = 15.5f + std::cos(angle) * r, cy = 15.5f + std::sin(angle) * r;
                const float radius = lobe ? 2 + 4 * unit() : 8;
                const float height = lobe ? .32f + .68f * unit() : 1;
                for (int y = 1; y < 31; ++y)
                    for (int x = 1; x < 31; ++x) {
                        const float dx = x - cx, dy = y - cy;
                        const float w = std::max(0.f, 1 - (dx * dx + dy * dy) / (radius * radius));
                        auto& pixel = mask[y * 32 + x];
                        pixel = std::max(pixel, uint8_t(255 * height * w));
                    }
            }
            clumps_[i] = palette->Add("clump" + std::to_string(i), 32, 32, mask);
        }
        if (descent_) {
            std::array<uint8_t, 32 * 32> mask{}, roller{}, pill{};
            for (int j = 0; j < 32; ++j)
                for (int i = 0; i < 32; ++i) {
                    const float x = (i - 15.5f) / 15.5f;
                    const float end = std::min(1.f, std::min(j, 31 - j) / 3.f);
                    mask[j * 32 + i] = uint8_t(255 * (1 - x * x) * end);
                    roller[j * 32 + i] =
                        uint8_t(255 * end * (1 - glm::smoothstep(.88f, 1.f, std::abs(x))));
                    pill[j * 32 + i] =
                        uint8_t(255 * end * (1 - glm::smoothstep(.52f, 1.f, std::abs(x))));
                }
            groove_ = palette->Add("groove", 32, 32, mask);
            roller_ = palette->Add("roller", 32, 32, roller);
            pill_ = palette->Add("pill", 32, 32, pill);
            return palette;
        }
        std::array<uint8_t, 192 * 192> drift{};
        for (int y = 0; y < 192; ++y)
            for (int x = 0; x < 192; ++x) {
                const float ridge =
                    .5f + .5f * std::sin(.55f * y + .16f * x + 1.7f * std::cos(.27f * x));
                const glm::vec2 p = (glm::vec2(x, y) / 191.f - .5f) * 46.f;
                const float hard = bumps_.At(p).height;
                const float loose = .038f * (.67f * ridge + .33f * unit());
                drift[192 * y + x] =
                    uint8_t(255 * std::min(1.f, (hard + loose) / (.038f + bumps_.heightCm * .01f)));
            }
        drift_ = palette->Add("wind", 192, 192, drift);
        return palette;
    }

    void Bind(tour::World& world) {
        // Cooked static pages strip names. Match only the reserved
        // spawn points, never an arbitrary nearby mesh or the placement shell.
        auto& scene = world.m_hierarchy;
        tour::SurfaceCompressionDesc desc;
        if (!descentConfig_.is_null())
            descent_ = std::make_unique<MountainDescent>(descentConfig_);
        const auto size = descent_ ? descent_->group.size() : SnowRun::Balls.size();
        for (size_t i = 0; i < size; ++i) {
            if (descent_ && descentConfig_["balls"][i].value("finish", "") == "Chrome")
                reflectionSubject_ = i;
            const auto spawn = glm::vec3(center_) + glm::vec3(4.f * float(i) - 4, 5, 12);
            const auto it =
                std::find_if(world.drawItems.begin(), world.drawItems.end(), [&](const auto& item) {
                    return glm::length(glm::vec3(scene.globalTransform[item.node][3]) - spawn) <
                           .01f;
                });
            if (it == world.drawItems.end() || scene.hierarchy[it->node].parent != -1)
                throw std::runtime_error("snow island is missing a cooked ball root");
            nodes_[i] = it->node;
            // The cooker flattens the glTF group light and mesh primitive
            // into separate roots. Bind both through the reserved spawn.
            if (descent_ && descentConfig_["balls"][i].value("finish", "") == "Violet") {
                const auto& lights = scene.tables.lights;
                const auto light = std::find_if(lights.begin(), lights.end(), [&](const auto& row) {
                    return glm::length(glm::vec3(scene.globalTransform[row.node][3]) - spawn) <
                           .01f;
                });
                if (light == lights.end())
                    throw std::runtime_error("Violet sphere is missing its cooked light");
                if (light->node != it->node && scene.hierarchy[light->node].parent == -1)
                    lightFollowers_.emplace_back(light->node, i);
            }
            if (!descent_ && i == 0)
                desc.material = it->material;
        }
        desc.width = 64;
        desc.texels = 512;
        desc.rotation = glm::angleAxis(-std::atan(SnowRun::Grade), glm::vec3(1, 0, 0));
        desc.origin = center_ - glm::dquat(desc.rotation) * glm::dvec3(32, 0, 32);
        desc.maxDepth = .4f;
        desc.maxRise = .26f + bumps_.heightCm * .01f;
        desc.palette = PowderPalette();
        desc.tessellation = tour::SurfaceTessellation::AdaptiveMesh;
        if (descent_) {
            descent_->bumps = bumps_;
            const auto& run = *descent_;
            desc.width = run.side;
            desc.maxDepth = 1.35f;
            desc.tessellation = tour::SurfaceTessellation::Terrain;
            desc.rotation = {1, 0, 0, 0};
            auto addField = [&](float x, float start, float width) {
                desc.texels = 512;
                desc.width = width;
                desc.origin = {std::round(x) - .5 * width, 0, run.summit.z - (start + width)};
                desc.id = tour::SurfaceCompression::Id + slopeTiles_.size();
                auto* tile = renderer_.CreateSurfaceCompression(desc);
                if (!tile)
                    throw std::runtime_error("could not create terrain compression field");
                slopeTiles_.push_back(tile);
            };
            for (int i = 0; i < run.count; ++i)
                addField(run.summit.x, i * run.side, run.side);
            for (float s = run.sandStart; s < run.length; s += 256.f)
                addField(run.CourseX(s + 128.f), s, 256.f);
            snow_ = slopeTiles_.front();
            return;
        }
        desc.collision = true;
        snow_ = renderer_.CreateSurfaceCompression(desc);
        if (!snow_)
            throw std::runtime_error("snow island needs GPU Scene and a Forward+ depth prepass");
        std::fprintf(stderr,
                     "[SnowIsland] 3 balls, %u cells, bumps=%u cm, grade %.2f\n",
                     snow_->Surface().texels,
                     unsigned(bumps_.heightCm),
                     SnowRun::Grade);
    }

    tour::WorldRenderer& renderer_;
    std::shared_ptr<tour::World*> world_;
    bool fixedStep_;
    tour::SurfaceCompression* snow_ = nullptr;
    std::array<tour::StampPalette::Id, 8> clumps_{};
    tour::StampPalette::Id drift_{}, groove_{}, roller_{}, pill_{};
    const tour::SurfaceBumps& bumps_;
    const nlohmann::json& descentConfig_;
    MotionSamples& motion_;
    bool motionValid_ = false;
    std::array<glm::vec3, MountainDescent::MaxBalls> previous_{};
    std::optional<size_t> reflectionSubject_;
    std::vector<std::pair<tour::NodeId, size_t>> lightFollowers_;
    std::unique_ptr<MountainDescent> descent_;
    std::vector<tour::SurfaceCompression*> slopeTiles_;
    float aspect_ = 16.f / 9.f;
    std::array<Track, MountainDescent::MaxBalls> tracks_{};
    uint32_t sandStrokes_ = 0;
    std::array<SnowRun, 3> rolls_{};
    std::array<int, 3> nextClump_{};
    std::array<tour::NodeId, MountainDescent::MaxBalls> nodes_{};
    double ticks_ = 0;
    unsigned tick_ = 0;
};
} // namespace app::bistro
