// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "editor_tcp_names.h"
#include <Engine/ImGui/WorldNotes.h>
#include <array>
#include <chrono>

namespace editor {
struct Presence {
    using Clock = std::chrono::steady_clock;
    struct Pointer {
        uint64_t session{};
        glm::vec3 point{};
        Clock::time_point updated{};
    };
    uint64_t scene{};
    std::array<Pointer, 8> pointers{};

    void mark(uint64_t generation,
              uint64_t session,
              glm::vec3 point,
              Clock::time_point now = Clock::now()) {
        if (!session)
            return;
        if (scene != generation) {
            scene = generation;
            pointers = {};
        }
        auto* slot = &pointers.front();
        for (auto& p : pointers) {
            if (p.session == session) {
                slot = &p;
                break;
            }
            if (!p.session || p.updated < slot->updated)
                slot = &p;
        }
        *slot = {session, point, now};
    }

    // Idle collaborators keep their last location until the scene changes.
    // In a landscape overview keep just a small dot at the exact location.
    static float labelOpacity(float metres) {
        return std::clamp((240.f - metres) / 80.f, 0.f, 1.f);
    }

    void draw(ImDrawList& dl,
              const tour::notes::View& view,
              uint64_t generation,
              glm::vec3 eyePosition) const {
        if (scene != generation)
            return;
        const auto now = Clock::now();
        const float u = ImGui::GetFontSize();
        for (const auto& p : pointers) {
            if (!p.session)
                continue;
            const float age = std::chrono::duration<float>(now - p.updated).count();
            const auto tip = view.project(p.point);
            if (!tip)
                continue;
            float r, g, b;
            ImGui::ColorConvertHSVtoRGB(
                std::fmod(float(p.session % 997) * .618034f, 1.f), .68f, 1.f, r, g, b);
            const float alpha = labelOpacity(glm::distance(eyePosition, p.point));
            dl.AddCircleFilled(*tip, u * .25f, IM_COL32(13, 12, 24, 230));
            dl.AddCircleFilled(*tip, u * .17f, ImGui::ColorConvertFloat4ToU32({r, g, b, 1.f}));
            if (!alpha)
                continue;
            const auto tint = ImGui::ColorConvertFloat4ToU32({r, g, b, alpha});
            const int a = int(alpha * 255);
            const auto dark = IM_COL32(13, 12, 24, a);
            const auto white = IM_COL32(255, 255, 255, a);
            // Keep the tip exact while the little head floats on its tether.
            const float side = tip->x < view.origin.x + view.size.x * .5f ? 1.f : -1.f;
            const float up = tip->y < view.origin.y + 4 * u ? 1.f : -1.f;
            const float x = tip->x + side * 1.4f * u;
            const float y = tip->y + up * (2.f + .18f * std::sin(age * 5)) * u;
            dl.AddLine(*tip, {x, y}, dark, 5);
            dl.AddLine(*tip, {x, y}, tint, 2);
            dl.AddCircle(*tip, u * .36f, tint, 16, 2);
            dl.AddCircleFilled({x, y}, u * .82f, dark);
            dl.AddCircleFilled({x, y}, u * .70f, tint);
            for (float sign : {-1.f, 1.f}) {
                const float eye = x + sign * .25f * u;
                dl.AddCircleFilled({eye, y}, .205f * u, white);
                dl.AddCircleFilled({eye - side * .06f * u, y - up * .05f * u}, .11f * u, dark);
            }
            const auto name = tcp::sessionName(p.session);
            const auto w = ImGui::CalcTextSize(name.c_str()).x;
            const float left = side > 0 ? x + u : x - w - u;
            dl.AddRectFilled({left - 4, y - .7f * u}, {left + w + 4, y + .7f * u}, dark, 4);
            dl.AddText({left, y - .5f * u}, tint, name.c_str());
        }
    }
};
} // namespace editor
