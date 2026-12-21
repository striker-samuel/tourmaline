// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Placement/brush_tip.h>
#include <imgui.h>
#include <stb_image.h>
#include <string>

namespace editor {
bool NativeOpenFile(std::string& path, bool images, bool allFiles);

namespace brush {
// Convert once on import. Average the covered source texels for large
// images so a fine line cannot disappear between point samples.
inline bool ImportAlpha(const std::string& path, tour::brush::Tip& tip) {
    using tour::brush::Alpha;
    int w, h, channels;
    if (!stbi_info(path.c_str(), &w, &h, &channels) || w < 1 || h < 1 ||
        int64_t(w) * h > 64 * 1024 * 1024)
        return false;
    std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> src(
        stbi_load(path.c_str(), &w, &h, &channels, 2), stbi_image_free);
    if (!src)
        return false;
    auto image = std::make_shared<Alpha>();
    constexpr int n = Alpha::side;
    for (int j = 0; j < n; ++j) {
        for (int i = 0; i < n; ++i) {
            const int x0 = int(int64_t(i) * w / n), y0 = int(int64_t(j) * h / n);
            const int x1 = std::max(x0 + 1, int(int64_t(i + 1) * w / n));
            const int y1 = std::max(y0 + 1, int(int64_t(j + 1) * h / n));
            uint64_t sum = 0;
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x) {
                    const auto* px = src.get() + 2 * (y * w + x);
                    sum += px[0] * px[1];
                }
            const uint64_t scale = 255ull * (x1 - x0) * (y1 - y0);
            image->pixels[j * n + i] = uint8_t((sum + scale / 2) / scale);
        }
    }
    tip.alpha = image;
    return true;
}

inline void DrawTipControls(tour::brush::Tip& tip, bool rake) {
    ImGui::PushID(&tip);
    if (ImGui::Button("Import alpha...")) {
        std::string path;
        if (NativeOpenFile(path, true, false) && !ImportAlpha(path, tip))
            ImGui::OpenPopup("Cannot read alpha");
    }
    if (ImGui::BeginPopup("Cannot read alpha")) {
        ImGui::TextUnformatted("Choose a readable PNG, JPEG or TGA up to 64 megapixels.");
        ImGui::EndPopup();
    }
    if (tip.alpha) {
        ImGui::SameLine();
        if (ImGui::Button("Clear alpha")) {
            tip.alpha.reset();
            tip.invert = false;
        }
    }
    if (rake || tip.alpha) {
        if (rake) {
            ImGui::SliderInt("Teeth", &tip.teeth, 2, 24, "%d", ImGuiSliderFlags_AlwaysClamp);
            ImGui::SliderFloat(
                "Tooth width", &tip.width, .05f, 1, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        }
        if (tip.alpha)
            ImGui::Checkbox("Invert alpha", &tip.invert);
        ImGui::Checkbox("Follow stroke", &tip.follow);
        ImGui::SliderFloat(
            "Rotation", &tip.angle, -180, 180, "%.0f deg", ImGuiSliderFlags_AlwaysClamp);
        // Small CPU preview avoids creating renderer resources per edit.
        const tour::brush::TipSampler sampler(tip);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        auto* dl = ImGui::GetWindowDrawList();
        ImGui::Dummy({96, 96});
        for (int j = 0; j < 48; ++j)
            for (int i = 0; i < 48; ++i) {
                const float x = (i + .5f) / 24 - 1, z = (j + .5f) / 24 - 1;
                const int v = x * x + z * z > 1 ? 0 : int(255 * sampler.weight(x, z, rake));
                const ImVec2 a(p.x + 2 * i, p.y + 2 * j);
                dl->AddRectFilled(a, {a.x + 2, a.y + 2}, IM_COL32(v, v, v, 255));
            }
        ImGui::SameLine();
        ImGui::TextWrapped("White applies the brush. Black protects the surface.");
    }
    ImGui::PopID();
}
} // namespace brush
} // namespace editor
