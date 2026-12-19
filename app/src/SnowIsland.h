// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "SnowRun.h"

#include <Engine/App/Element.h>
#include <Engine/App/world.h>
#include <Engine/Renderer/WorldRenderer.h>
#include <Engine/WorldFields/SurfaceCompression.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>

namespace app::bistro {

// The terrain generator grades one sloping landing and embeds its edges in
// the banks. Only this patch needs centimetre-scale dynamic displacement.
class SnowIsland final : public tour::IAppElement {
  public:
    SnowIsland(tour::WorldRenderer& renderer,
               std::shared_ptr<tour::World*> world,
               bool fixedStep,
               const tour::SurfaceBumps& bumps)
        : renderer_(renderer), world_(std::move(world)), fixedStep_(fixedStep), bumps_(bumps) {}
    const char* ElementName() const override {
        return "SnowIsland";
    }
    void onRender(tour::ElementFrame&) override {}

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
        bool moved = false;
        while (ticks_ >= 1.) {
            ticks_ -= 1.;
            const bool fresh = tick_ == 0;
            if (fresh) {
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
        if (!moved)
            return;
        const auto slope = snow_->Surface().rotation;
        for (size_t i = 0; i < rolls_.size(); ++i) {
            const float radius = SnowRun::Balls[i].radius;
            const auto local = rolls_[i].bottom + glm::vec3(0, .72f * radius, 0);
            auto model = glm::scale(glm::mat4_cast(slope * rolls_[i].rotation), glm::vec3(radius));
            model[3] = glm::vec4(glm::vec3(center_) + slope * local, 1);
            scene.localTransform[nodes_[i]] = model;
            tour::markAsChanged(scene, int(nodes_[i]));
        }
        tour::recalculateGlobalTransforms(scene);
    }

  private:
    static constexpr glm::dvec3 center_{-875, 3260, -125};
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
        // Cooked static pages strip names. Match exactly the three reserved
        // spawn points, never an arbitrary nearby mesh or the placement shell.
        auto& scene = world.m_hierarchy;
        tour::SurfaceCompressionDesc desc;
        for (size_t i = 0; i < SnowRun::Balls.size(); ++i) {
            const auto spawn = glm::vec3(center_) + glm::vec3(SnowRun::Balls[i].lane, 5, 12);
            const auto it =
                std::find_if(world.drawItems.begin(), world.drawItems.end(), [&](const auto& item) {
                    return glm::length(glm::vec3(scene.globalTransform[item.node][3]) - spawn) <
                           .01f;
                });
            if (it == world.drawItems.end() || scene.hierarchy[it->node].parent != -1)
                throw std::runtime_error("snow island requires the three cooked ball roots");
            nodes_[i] = it->node;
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
    tour::StampPalette::Id drift_{};
    const tour::SurfaceBumps& bumps_;
    std::array<SnowRun, 3> rolls_{};
    std::array<int, 3> nextClump_{};
    std::array<tour::NodeId, 3> nodes_{};
    double ticks_ = 0;
    unsigned tick_ = 0;
};
} // namespace app::bistro
