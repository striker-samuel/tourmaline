// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"
#include <Engine/Memory/alloc_config.h>
#include <Engine/RHI/resource_manager.h>
#include <Engine/Renderer/texture_streamer.h>

namespace editor {
tcp::MemoryInfo EditorApp::ReadGpuMemory() {
    const auto& config = tour::config::Runtime();
    tcp::MemoryInfo info{};
    info.editorProfile = m_editorGpuProfile;
    info.geometry = config.GeometryBytes();
    info.textures = config.textureHeap;
    info.workingSet = config.TextureWorkingSet();
    if (m_context) {
        for (const auto& heap : m_context->GetGpuMemoryInfo()) {
            if (!heap.deviceLocal || heap.heapSizeBytes <= info.capacity)
                continue;
            info.capacity = heap.heapSizeBytes;
            info.budget = heap.budgetBytes;
            info.usage = heap.usageBytes;
        }
    }
    if (m_textureStreamer) {
        const auto stats = m_textureStreamer->GetStats();
        info.streaming = true;
        info.resident = stats.residentBytes;
        info.full = stats.fullBytes;
        info.workingSet = m_textureStreamer->GetConfig().budgetBytes;
    }
    return info;
}

void EditorApp::DrawGpuMemoryPanel() {
    if (!m_tcpOwner && !ImGui::GetIO().WantTextInput && !ImGui::IsAnyItemActive() &&
        !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup) &&
        ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_M)) {
        for (const auto& panel : WorkspacePanels())
            if (std::string_view(panel.key) == "memory")
                SetPanelOpen(panel, !m_showGpuMemory);
    }
    if (!m_showGpuMemory)
        return;

    constexpr auto title = "GPU Memory";
    ImGui::SetNextWindowSize(ImVec2(408, 424), ImGuiCond_FirstUseEver);
    m_panelWindows.prepare(title, true);
    if (m_requestedPanel == title)
        ImGui::SetNextWindowFocus();
    if (ImGui::Begin(title, &m_showGpuMemory)) {
        // GetStats inspects the resident mip tails. Keep that traversal off the idle path.
        if (ImGui::IsWindowAppearing() || ImGui::GetTime() >= m_nextMemorySample) {
            m_memorySample = ReadGpuMemory();
            m_nextMemorySample = ImGui::GetTime() + 0.5;
        }
        const auto& m = m_memorySample;
        constexpr double mib = 1024.0 * 1024.0;
        auto meter = [](uint64_t used, uint64_t limit) {
            if (!limit)
                return;
            char label[80];
            std::snprintf(label,
                          sizeof(label),
                          "%.0f / %.0f MiB   (%.0f%%)",
                          used / mib,
                          limit / mib,
                          100.0 * double(used) / double(limit));
            ImGui::TextWrapped("%s", label);
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram,
                                  ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
            ImGui::ProgressBar(float(double(used) / double(limit)), ImVec2(-1, 6), "");
            ImGui::PopStyleColor();
        };
        ImGui::SeparatorText("Device usage / budget");
        if (m.budget) {
            meter(m.usage, m.budget);
            const double remaining = (double(m.budget) - double(m.usage)) / mib;
            ImGui::TextWrapped("%.0f MiB %s on a %.0f MiB heap",
                               remaining < 0 ? -remaining : remaining,
                               remaining < 0 ? "over budget" : "available",
                               m.capacity / mib);
        } else
            ImGui::TextDisabled("Device budget unavailable");

        ImGui::SeparatorText("Streamed textures / target");
        if (m.streaming) {
            meter(m.resident, m.workingSet);
            ImGui::TextWrapped("Full resolution would use %.0f MiB", m.full / mib);
        } else
            ImGui::TextDisabled("Streaming inactive");

        ImGui::SeparatorText("Startup limits");
        ImGui::Text("Profile    %s", m.editorProfile ? "Editor" : "Runtime");
        if (ImGui::BeginTable(
                "Limits", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchSame)) {
            auto row = [](const char* name, uint64_t bytes) {
                ImGui::TableNextColumn();
                ImGui::TextWrapped("%s", name);
                ImGui::TableNextColumn();
                ImGui::Text("%.0f MiB", bytes / mib);
            };
            row("Static geometry", m.geometry);
            row("Texture pool", m.textures);
            row("Texture target", m.workingSet);
            ImGui::EndTable();
        }
        ImGui::TextWrapped("The texture target is inside the pool. The remaining space covers mip "
                           "replacements and alignment.");
        if (m.editorProfile && m.capacity && m.capacity <= 8192 * uint64_t(mib))
            ImGui::TextWrapped(
                "For smaller budgets set TOURMALINE_EDITOR_GPU_PROFILE=runtime before launch.");
    }
    ImGui::End();
}
} // namespace editor
