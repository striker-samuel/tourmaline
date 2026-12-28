// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"

#include <algorithm>
#include <filesystem>
#include <imgui_impl_vulkan.h>
#include <stb_image_write.h>

namespace editor {

ImTextureID EditorApp::MaterialPreviewTexture() {
    if (!m_imgui || !m_context || !m_rendergraph ||
        !m_thumbnails.Prepare(*m_context, *m_rendergraph))
        return 0;
    if (m_matBallPreviewTex)
        return m_matBallPreviewTex;
    const void* view = m_context->GetImageViewVkImageView(m_thumbnails.View());
    const uint32_t sampler = m_context->GetOrCreateSampler(
        smvk::SamplerCreateInfo{.magFilter = smvk::Filter::Linear,
                                .minFilter = smvk::Filter::Linear,
                                .mipmapMode = smvk::MipmapMode::Nearest,
                                .addressU = smvk::AddressMode::ClampToEdge,
                                .addressV = smvk::AddressMode::ClampToEdge,
                                .addressW = smvk::AddressMode::ClampToEdge,
                                .maxAnisotropy = 1.0f});
    const void* vkSampler = m_context->GetVkSamplerOpaque(sampler);
    if (!view || !vkSampler)
        return 0;
    const VkDescriptorSet set =
        ImGui_ImplVulkan_AddTexture(VkSampler(const_cast<void*>(vkSampler)),
                                    VkImageView(const_cast<void*>(view)),
                                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (set == VK_NULL_HANDLE)
        return 0;
    m_matBallPreviewTex = ImTextureID(reinterpret_cast<ImU64>(set));
    return m_matBallPreviewTex;
}

void EditorApp::DrawMaterialPreview() {
    if (!m_showMaterialPreview)
        return;
    ImGui::SetNextWindowSize(ImVec2(360, 410), ImGuiCond_FirstUseEver);
    m_panelWindows.prepare("Material preview");
    if (!ImGui::Begin("Material preview", &m_showMaterialPreview)) {
        ImGui::End();
        return;
    }
    const char* names[] = {"Sphere", "Cube"};
    ImGui::SetNextItemWidth(150.0f);
    ImGui::Combo("Primitive", &m_materialPreviewPrimitive, names, 2);
    if (m_world && m_matBallQueuedMat != UINT32_MAX && m_world->GetMaterial(m_matBallQueuedMat)) {
        if (const ImTextureID tex = MaterialPreviewTexture()) {
            if (ImGui::Button("Save thumbnail...")) {
                std::string path;
                if (NativeSaveThumbnail(path) && !path.empty()) {
                    auto ext = std::filesystem::path(path).extension();
                    if (ext == ".png" || ext == ".PNG")
                        m_matBallOutPath = path;
                    else
                        Log("Choose a filename ending in .png.");
                }
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Save beside a material as <name>.material.png for the Assets panel.");
            const float side = std::min(ImGui::GetContentRegionAvail().x, 320.0f);
            ImGui::Image(tex, ImVec2(side, side));
        } else
            ImGui::TextDisabled("Preview renderer unavailable");
    } else
        ImGui::TextDisabled("Select a material to preview");
    ImGui::End();
}

void EditorApp::ExportMatBallPng() {
    std::string path;
    path.swap(m_matBallOutPath);
    std::vector<uint8_t> pixels;
    constexpr int size = app::ThumbnailGenerator::Size;
    if (!m_thumbnails.Readback(pixels))
        Log("Thumbnail readback failed.");
    else if (!stbi_write_png(path.c_str(), size, size, 4, pixels.data(), size * 4))
        Log("Thumbnail write failed: " + path);
    else
        Log("Saved thumbnail: " + path);
}

} // namespace editor
