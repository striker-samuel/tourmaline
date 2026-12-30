// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <string_view>

namespace editor::orientation {
enum class Target { Scene, Prefab, Particles };
enum class Command {
    Inspect,
    Right,
    Left,
    Top,
    Bottom,
    Front,
    Back,
    Iso,
    Ortho,
    Perspective,
    Toggle
};
constexpr std::array<std::string_view, 11> names{"status",
                                                 "right",
                                                 "left",
                                                 "top",
                                                 "bottom",
                                                 "front",
                                                 "back",
                                                 "iso",
                                                 "ortho",
                                                 "perspective",
                                                 "toggle"};
constexpr std::array<std::string_view, 3> targets{"scene", "prefab", "particles"};
// Azimuth is measured from +Z towards +X. Elevation is positive above
// the pivot. Adapters keep the editor and stage angle conventions local.
struct Lens {
    float yaw = 0, elevation = 0, distance = 1, fov = 45, halfHeight = 1;
    bool ortho = false;

    float tangent() const {
        return std::tan(std::clamp(fov, 1.f, 179.f) * std::numbers::pi_v<float> / 360.f);
    }
    void apply(Command action) {
        constexpr float pi = std::numbers::pi_v<float>;
        bool next = ortho;
        switch (action) {
        case Command::Right:
            yaw = pi / 2;
            elevation = 0;
            break;
        case Command::Left:
            yaw = -pi / 2;
            elevation = 0;
            break;
        case Command::Top:
            yaw = 0;
            elevation = pi / 2;
            break;
        case Command::Bottom:
            yaw = 0;
            elevation = -pi / 2;
            break;
        case Command::Front:
            yaw = 0;
            elevation = 0;
            break;
        case Command::Back:
            yaw = pi;
            elevation = 0;
            break;
        case Command::Iso:
            yaw = pi / 4;
            elevation = std::atan(std::sqrt(.5f));
            break;
        case Command::Toggle:
            next = !ortho;
            break;
        case Command::Ortho:
            next = true;
            break;
        case Command::Perspective:
            next = false;
            break;
        case Command::Inspect:
            break;
        }
        // Preserve the pivot's scale, including zoom changes made in ortho.
        if (ortho != next) {
            if (next)
                halfHeight = std::max(.01f, distance * tangent());
            else
                distance = std::max(.01f, halfHeight / tangent());
            ortho = next;
        }
    }
};
} // namespace editor::orientation
