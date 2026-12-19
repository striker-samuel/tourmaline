// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/App/Element.h>
#include <Engine/GI/solar_probe.h>
#include <Engine/Renderer/WorldRenderer.h>
#include <Engine/Renderer/cubemap.h>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

namespace app {

// Drive the same world, placement, streaming, terrain and lit passes as the
// player. The caller supplies a static scene, with no transient actors.
class ProbeSweep final : public tour::IAppElement {
  public:
    ProbeSweep(tour::WorldRenderer& renderer, const std::string& path)
        : renderer_(renderer), folder_(std::filesystem::path(path).parent_path()) {
        std::ifstream input(path);
        auto plan = nlohmann::json::parse(input);
        for (const auto& p : plan.at("positions")) {
            const auto v = p.get<std::array<float, 3>>();
            if (!(glm::length(glm::vec3(v[0], v[1], v[2])) < 1.e7f))
                throw std::invalid_argument("invalid probe location");
            positions_.emplace_back(v[0], v[1], v[2]);
        }
        if (positions_.empty() || positions_.size() > 64)
            throw std::invalid_argument("invalid probe sweep size");
        keys_ = plan.value("keyCount", 1u);
        if (keys_ != 1 && keys_ != tour::gi::SolarKeyCount)
            throw std::invalid_argument("probe sweep must cover the complete solar schedule");
        bumps_ = plan.value("bumpsCm", uint8_t(0));
    }
    const char* ElementName() const override {
        return "ProbeSweep";
    }
    void onRender(tour::ElementFrame&) override {}
    void onUpdate(float) override {
        if (face_ >= positions_.size() * keys_ * 6)
            return;
        const auto center = positions_[face_ / (6 * keys_)];
        renderer_.SetProbeSweepKey(uint8_t(face_ / 6 % keys_));
        const auto face = smvk::CubemapFace(face_ % 6);
        auto direction = [face](float v) {
            const auto d = smvk::FaceUvToDirection(face, .5f, v);
            return glm::vec3(d.x, d.y, d.z);
        };
        const auto forward = direction(.5f);
        renderer_.SetTerrainDetailFocus(center, bumps_);
        renderer_.SetSceneFovY(90);
        renderer_.CameraPositioner().lookAt(center, center + forward, direction(0) - forward);
        if (tick_ == 0)
            renderer_.NotifyCameraCut();
        // Let terrain pages, GPU placement tiles and view histories settle
        // after teleporting. Subsequent faces keep the same streaming origin.
        if (++tick_ == (face_ % (6 * keys_) == 0 ? 48u : 12u)) {
            const auto file = folder_ / (std::to_string(face_) + ".rgba32f");
            if (std::filesystem::exists(file))
                throw std::runtime_error("probe sweep requires fresh face paths");
            renderer_.QueueRadianceCapture(file.string());
            ++face_;
            tick_ = 0;
        }
    }

  private:
    tour::WorldRenderer& renderer_;
    std::filesystem::path folder_;
    std::vector<glm::vec3> positions_;
    uint32_t face_ = 0, tick_ = 0, keys_ = 1;
    uint8_t bumps_ = 0;
};
} // namespace app
