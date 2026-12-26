// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"
#include <algorithm>
#include <imgui.h>

namespace editor {
void EditorApp::DrawDiffusePreview(const MaterialThumb& preview, const glm::vec4& tint) {
    if (!preview.id) {
        ImGui::ColorButton("##matPreview",
                           ImVec4(tint.x, tint.y, tint.z, tint.w),
                           ImGuiColorEditFlags_NoPicker | ImGuiColorEditFlags_NoTooltip,
                           {64, 64});
        return;
    }
    const float scale = 120.f / float(std::max(preview.width, preview.height));
    const ImVec2 size(preview.width * scale, preview.height * scale);
    const auto origin = ImGui::GetCursorScreenPos();
    ImGui::Dummy(size);
    if (!ImGui::IsItemVisible())
        return;
    auto* dl = ImGui::GetWindowDrawList();
    const ImVec2 end(origin.x + size.x, origin.y + size.y);
    // Keep transparent texels legible against either theme.
    constexpr float tile = 12.f;
    for (int y = 0; y * tile < size.y; ++y)
        for (int x = 0; x * tile < size.x; ++x) {
            const ImVec2 p(origin.x + x * tile, origin.y + y * tile);
            const float shade = (x + y) % 2 ? .3f : .65f;
            dl->AddRectFilled(p,
                              {std::min(p.x + tile, end.x), std::min(p.y + tile, end.y)},
                              ImGui::GetColorU32(ImVec4(shade, shade, shade, 1.f)));
        }
    dl->AddImage(preview.id,
                 origin,
                 end,
                 {0, 0},
                 {1, 1},
                 ImGui::GetColorU32(ImVec4(tint.x, tint.y, tint.z, tint.w)));
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Resident texture %u x %u", preview.width, preview.height);
}

// ---- material editor page (inspector travel) -------------------------
// m_materialFocus switches the Inspector to a material editor: full
// attribute set + layer slots + preview, with a back-trail to the node
// page ("travel between inspectors": layer slots jump focus too).
void EditorApp::DrawMaterialFocusPage() {
    if (!m_world || m_materialFocus >= m_world->materialLocations.size()) {
        m_materialFocus = UINT32_MAX;
        return;
    }
    const uint32_t mat = m_materialFocus;
    // Breadcrumb: Back to node | the trail of visited materials.
    if (ImGui::Button("< Back to node")) {
        m_materialFocus = UINT32_MAX;
        if (!m_materialTrail.empty()) {
            m_materialFocus = m_materialTrail.back();
            m_materialTrail.pop_back();
        }
    }
    ImGui::SameLine();
    ImGui::Text("Material mat.%u", mat);
    if (!m_materialTrail.empty()) {
        ImGui::TextDisabled("trail:");
        ImGui::SameLine();
        for (size_t i = 0; i < m_materialTrail.size() && i < 6; ++i) {
            ImGui::Text("mat.%u%s", m_materialTrail[i], i + 1 < m_materialTrail.size() ? " >" : "");
            ImGui::SameLine();
        }
        ImGui::Text("");
    }
    // THE SHARED BODY: the same material surface the Material tab and
    // the node page render (the consolidation — this page used to
    // carry its own old-presentation copy).
    DrawMaterialBody(mat);
}

} // namespace editor
