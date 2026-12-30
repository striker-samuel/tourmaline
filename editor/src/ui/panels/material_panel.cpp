// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Editor UI: menu bar, outliner (hierarchy), inspector (transform /
// material / flags), cook panel, console, viewport overlay.
//
// Every edit goes through the CRUD command stack (Do/Undo/Redo); drags
// coalesce into one command per gesture via m_pending.

#include "editor_app.h"
#include "editor_asset_browser_nav.h" // collection folders belong at root
#include "editor_asset_creation.h"
#include "editor_asset_dcc.h"     // DCC source link + export build stage
#include "editor_asset_inspect.h" // generic file/directory inspector
#include "editor_attr_ui.h"       // the attribute-widget stubs (attr::Bool/...)
#include "editor_brush_presets.h"
#include "modal_bindings.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <unordered_map>

#include <glm/gtc/type_ptr.hpp>

#include <Engine/Asset/mesh_optimizer.h>
#include <Engine/Asset/pak.h>
#include <Engine/Asset/shape_asset.h>
#include <Engine/Profile/profile.h>

#include <Engine/Asset/spriteset.h>
#include <SDL3/SDL_filesystem.h> // SDL_GetBasePath (staged export scripts)
#include <SDL3/SDL_misc.h>       // SDL_OpenURL: launch the local asset history UI
#include <imgui.h>
#include <imgui_impl_vulkan.h> // ImGui_ImplVulkan_AddTexture (TextureThumb)
#include <imgui_internal.h>    // DockBuilder: initial workspace graph + user reset
#include <stb_image.h>         // stbi_load (AssetSidecarThumb; impl in editor_branding)

#include "editor_texture_preview.h"
#include <ktx.h>

#include <cmath>
#include <cstdint>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <shellapi.h> // ShellExecuteA (reveal-in-explorer)
#include <windows.h>
#endif

namespace editor {
EditorApp::MaterialThumb EditorApp::TextureThumb(smvk::TextureHandle h) {
    if (h.empty() || !m_context || !m_imgui)
        return {};
    const void* view = m_context->GetTextureVkImageView(h);
    if (!view)
        return {};
    for (auto it = m_matThumbs.begin(); it != m_matThumbs.end(); ++it) {
        if (it->texture != h)
            continue;
        if (it->view == view)
            return *it;
        // A streamed mip promotion changed the image view. A previous frame
        // can still be sampling the old binding.
        m_imgui->RetireUserTexture(it->id);
        m_matThumbs.erase(it);
        break;
    }
    MaterialThumb thumb{h, view};
    for (const auto& info : m_context->ListTextureInfos()) {
        if (info.handle == h && info.type == smvk::ImageType::Image2D && !info.isCubemap &&
            info.arrayLayers == 1) {
            thumb.width = info.extent.width;
            thumb.height = info.extent.height;
            break;
        }
    }
    if (!thumb.width || !thumb.height)
        return {};
    if (m_cubeFaceSampler == UINT32_MAX) {
        m_cubeFaceSampler = m_context->GetOrCreateSampler(
            smvk::SamplerCreateInfo{.magFilter = smvk::Filter::Linear,
                                    .minFilter = smvk::Filter::Linear,
                                    .mipmapMode = smvk::MipmapMode::Nearest,
                                    .addressU = smvk::AddressMode::ClampToEdge,
                                    .addressV = smvk::AddressMode::ClampToEdge,
                                    .addressW = smvk::AddressMode::ClampToEdge,
                                    .maxAnisotropy = 1.0f});
    }
    thumb.id = smvk::ui::AddTexture(*m_context, h, m_cubeFaceSampler);
    if (!thumb.id)
        return {};
    constexpr size_t maxMaterialThumbs = 128;
    if (m_matThumbs.size() >= maxMaterialThumbs) {
        m_imgui->RetireUserTexture(m_matThumbs.front().id);
        m_matThumbs.erase(m_matThumbs.begin());
    }
    m_matThumbs.push_back(thumb);
    return thumb;
}

void EditorApp::DropTextureThumbs() {
    CloseMaterialPreview();
    if (m_imgui)
        for (const auto& thumb : m_matThumbs)
            m_imgui->RetireUserTexture(thumb.id);
    m_matThumbs.clear();
}

// Browser thumbnail cache: material-ball sidecars and regular source images
// share one path+mtime keyed GPU texture path. Decode is bounded to prevent
// a huge source image from turning the asset explorer into a GPU memory sink.
ImTextureID EditorApp::AssetSidecarThumb(const std::string& imagePath) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!m_context || !m_imgui)
        return 0;
    constexpr int side = 128;
    const auto now = ImGui::GetTime();
    // Decode at most one source at a time. Never pass an editor or GPU pointer to the worker.
    if (m_thumbnailDecode.valid() &&
        m_thumbnailDecode.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        auto result = m_thumbnailDecode.get();
        if (m_thumbnailCheck.size() >= 512)
            m_thumbnailCheck.clear();
        m_thumbnailCheck[result.path] = now + (result.rgba.empty() ? 5. : 1.);
        if (!result.rgba.empty()) {
            auto& rgba = result.rgba;
            auto publish = [&] {
                smvk::ImageCreateInfo ci{};
                ci.extent = smvk::Extent3D{side, side, 1};
                ci.format = smvk::Format::RGBA8_SRGB;
                ci.mipLevels = 1;
                ci.arrayLayers = 1;
                ci.name = "asset browser thumbnail";
                AssetThumb t;
                t.tex = m_context->CreateTexture(ci, rgba.data());
                if (t.tex.empty())
                    return;
                const void* vkView = m_context->GetTextureVkImageView(t.tex);
                if (vkView) {
                    if (m_cubeFaceSampler == UINT32_MAX) {
                        m_cubeFaceSampler = m_context->GetOrCreateSampler(
                            smvk::SamplerCreateInfo{.magFilter = smvk::Filter::Linear,
                                                    .minFilter = smvk::Filter::Linear,
                                                    .mipmapMode = smvk::MipmapMode::Nearest,
                                                    .addressU = smvk::AddressMode::ClampToEdge,
                                                    .addressV = smvk::AddressMode::ClampToEdge,
                                                    .addressW = smvk::AddressMode::ClampToEdge,
                                                    .maxAnisotropy = 1.0f});
                    }
                    const void* vkSampler = m_context->GetVkSamplerOpaque(m_cubeFaceSampler);
                    if (vkSampler) {
                        VkDescriptorSet set =
                            ImGui_ImplVulkan_AddTexture(VkSampler(const_cast<void*>(vkSampler)),
                                                        VkImageView(const_cast<void*>(vkView)),
                                                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                        if (set != VK_NULL_HANDLE)
                            t.imgui = ImTextureID(reinterpret_cast<ImU64>(set));
                    }
                }
                if (t.imgui == 0)
                    return;
                // A fixed-size LRU-like FIFO bounds descriptor and GPU resource count.
                constexpr size_t maxThumbs = 128;
                if (m_assetThumbs.size() >= maxThumbs) {
                    AssetThumb& oldest = m_assetThumbs.front();
                    if (oldest.imgui)
                        m_imgui->RetireUserTexture(oldest.imgui);
                    oldest.tex = {};
                    m_assetThumbs.erase(m_assetThumbs.begin());
                }
                t.path = result.path;
                t.mtime = result.mtime;
                t.hasMtime = true;
                m_assetThumbs.push_back(std::move(t));
            };
            publish();
        }
    }
    auto it = std::find_if(m_assetThumbs.begin(), m_assetThumbs.end(), [&](const AssetThumb& t) {
        return t.path == imagePath;
    });
    const auto cached = it == m_assetThumbs.end() ? ImTextureID{} : it->imgui;
    const auto poll = m_thumbnailCheck.find(imagePath);
    if (m_thumbnailDecode.valid() || (poll != m_thumbnailCheck.end() && now < poll->second))
        return cached;
    if (m_thumbnailCheck.size() >= 512)
        m_thumbnailCheck.clear();
    auto& check = m_thumbnailCheck[imagePath];
    check = now + 1.;
    const auto mt = fs::last_write_time(imagePath, ec);
    if (it != m_assetThumbs.end()) {
        if (!ec && it->hasMtime && mt == it->mtime && cached)
            return cached;
        if (cached)
            m_imgui->RetireUserTexture(cached);
        m_assetThumbs.erase(it);
    }
    if (ec)
        return 0;
    m_thumbnailDecode = std::async(std::launch::async, [imagePath, mt] {
        ThumbnailPixels result{imagePath, mt};
        std::error_code ec;
        // Prefer a small KTX mip. Keep PNG/JPEG originals for editing and
        // for projects whose texture collection has not been built yet.
        int w = 0, h = 0, comp = 0;
        std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> bitmap(nullptr, stbi_image_free);
        const auto pixels = ReadTexturePreview(imagePath, mt, w, h);
        if (pixels.empty()) {
            if (fs::path(imagePath).extension() == ".ktx2")
                return result;
            const auto bytes = fs::file_size(imagePath, ec);
            if (ec || bytes > 32ull * 1024ull * 1024ull)
                return result;
            if (!stbi_info(imagePath.c_str(), &w, &h, &comp) || w <= 0 || h <= 0 || w > 8192 ||
                h > 8192 || uint64_t(w) * uint64_t(h) > 16000000ull)
                return result;
            bitmap.reset(stbi_load(imagePath.c_str(), &w, &h, &comp, 4));
            if (!bitmap)
                return result;
        }
        const auto* data = bitmap ? bitmap.get() : pixels.data();
        // Letterbox into a fixed-size RGBA tile, preserving aspect ratio.
        const float scale = std::min(float(side) / float(w), float(side) / float(h));
        const int dw = std::max(1, int(float(w) * scale));
        const int dh = std::max(1, int(float(h) * scale));
        const int ox = (side - dw) / 2, oy = (side - dh) / 2;
        result.rgba.resize(size_t(side) * side * 4);
        auto& rgba = result.rgba;
        for (int y = 0; y < dh; ++y) {
            const int sy = std::min(h - 1, y * h / dh);
            for (int x = 0; x < dw; ++x) {
                const int sx = std::min(w - 1, x * w / dw);
                const size_t from = (size_t(sy) * size_t(w) + size_t(sx)) * 4;
                const size_t to = (size_t(y + oy) * side + size_t(x + ox)) * 4;
                for (int c = 0; c < 4; ++c)
                    rgba[to + c] = data[from + c];
            }
        }

        return result;
    });
    return 0;
}

// ---- THE SHARED MATERIAL BODY (one surface, three hosts) ---------
// Everything a material can author, in ONE function: the texture
// slots (the project registry picker + thumbnails), the scalar
// look (base/metal/rough/emissive, the shared-drag command path),
// the attribute flags (chips) + alpha, the vertex-color layers, the
// diffuse preview + the ball-preview sidecar button + the layer
// travel. The hosts own ONLY their headers:
//   - the Inspector's node block: the assignment combo + travel
//   - the Inspector's focus page: the breadcrumb + trail
//   - the right column's Material tab: the picker (auto-follow)
// (Before the consolidation the three each carried a subset — the
// tab had slots+layers but no scalars, the node page had scalars+
// flags but no slots, the focus page had scalars+layers in the old
// pre-revamp presentation. Now one body, the attr stubs everywhere.)
void EditorApp::DrawMaterialBody(uint32_t mat) {
    const attr::ScopedID materialScope("material_body");
    const attr::ScopedID materialId{int(mat)};
    const tour::World* world = m_world.get();
    const auto* m = world ? world->GetMaterial(mat) : nullptr;
    if (!m) {
        ImGui::TextDisabled("Material resolve failed.");
        return;
    }
    const auto* cl = m_world->materialLocations[mat].cluster;
    const auto texList = cl ? cl->ListTextureUris()
                            : std::vector<std::pair<smvk::StringViewT, smvk::TextureHandle>>{};
    auto findTexture = [&](int slot) {
        return std::find_if(texList.begin(), texList.end(), [slot](const auto& t) {
            return slot >= 0 && int(t.second.index()) == slot;
        });
    };

    // Preview the same streamed image used by the material. Decoding the
    // complete source KTX on a selection change stalls the UI thread.
    ImGui::Separator();
    const int base = m->values.textures.x;
    const auto diffuse = findTexture(base);
    const auto previewThumb =
        diffuse == texList.end() ? MaterialThumb{} : TextureThumb(diffuse->second);
    DrawDiffusePreview(previewThumb, m->values.diffuse);
    ImGui::SameLine();
    ImGui::BeginGroup();
    {
        if (diffuse != texList.end())
            ImGui::TextWrapped("map: %s", std::string(diffuse->first.Str()).c_str());
        else
            ImGui::TextDisabled("%s", base < 0 ? "No diffuse texture" : "Texture unavailable");
        if (ImGui::IsItemHovered()) {
            const glm::ivec4& t0 = m->values.textures;
            const glm::ivec4& t1 = m->values.textures2;
            ImGui::SetTooltip("slots: base %d | mr %d | normal %d "
                              "| occ %d | emis %d\nbase %.2f %.2f %.2f a %.2f | "
                              "metal %.2f rough %.2f | emis x %.2f",
                              t0.x,
                              t0.y,
                              t0.z,
                              t0.w,
                              t1.x,
                              m->values.diffuse.x,
                              m->values.diffuse.y,
                              m->values.diffuse.z,
                              m->values.diffuse.w,
                              m->values.params.y,
                              m->values.params.z,
                              m->values.params2.z);
        }
    }
    ImGui::EndGroup();
    // Actions obey the same name/value gutter as material properties.
    // A free-floating button beside the preview breaks the inspector
    // alignment in narrow and docked panels.
    attr::LabelCell("Preview", "Open the live primitive material preview.");
    ImGui::PushID("material_preview");
    if (ImGui::Button("Open preview", ImVec2(-1.0f, 0.0f))) {
        OpenMaterialPreview(mat);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Preview this material on a sphere, cube or plane.");
    ImGui::PopID();

    // ---- The scalar look (shared edit, the drag command path) ----
    ImGui::Separator();
    {
        glm::vec4 bc = m->values.diffuse;
        if (attr::Color(
                "Base color",
                &bc.x,
                ("Shared edit — affects every node using mat." + std::to_string(mat)).c_str())) {
            if (m_pending.active &&
                (m_pending.cmd.verb != EditVerb::SetMatAttr || m_pending.cmd.matWorld != mat ||
                 m_pending.cmd.attr != "baseColor"))
                FinalizePending();
            if (!m_pending.active) {
                m_pending.active = true;
                m_pending.cmd = EditCmd{};
                m_pending.cmd.verb = EditVerb::SetMatAttr;
                m_pending.cmd.matWorld = mat;
                m_pending.cmd.attr = "baseColor";
                ReadSharedMatAttr(
                    mat, "baseColor", m_pending.cmd.beforeVec4, m_pending.cmd.beforeNum);
            }
            WriteSharedMatAttr(mat, "baseColor", bc, 0.0);
            m_pending.cmd.vec4 = bc;
        }
        if (ImGui::IsItemDeactivatedAfterEdit() && m_pending.active &&
            m_pending.cmd.attr == "baseColor")
            FinishDrag();
        float metallic = m->values.params.y;
        if (attr::Slider("Metallic",
                         &metallic,
                         0.0f,
                         1.0f,
                         "%.2f",
                         "Metallic factor (0 dielectric .. 1 metal)")) {
            if (m_pending.active &&
                (m_pending.cmd.verb != EditVerb::SetMatAttr || m_pending.cmd.matWorld != mat ||
                 m_pending.cmd.attr != "metallic"))
                FinalizePending();
            if (!m_pending.active) {
                m_pending.active = true;
                m_pending.cmd = EditCmd{};
                m_pending.cmd.verb = EditVerb::SetMatAttr;
                m_pending.cmd.matWorld = mat;
                m_pending.cmd.attr = "metallic";
                ReadSharedMatAttr(
                    mat, "metallic", m_pending.cmd.beforeVec4, m_pending.cmd.beforeNum);
            }
            WriteSharedMatAttr(mat, "metallic", glm::vec4(0), metallic);
            m_pending.cmd.number = metallic;
        }
        if (ImGui::IsItemDeactivatedAfterEdit() && m_pending.active &&
            m_pending.cmd.attr == "metallic")
            FinishDrag();
        float rough = m->values.params.z;
        if (attr::Slider("Roughness",
                         &rough,
                         0.04f,
                         1.0f,
                         "%.2f",
                         "Perceptual roughness (0.04 mirror .. 1 diffuse)")) {
            if (m_pending.active &&
                (m_pending.cmd.verb != EditVerb::SetMatAttr || m_pending.cmd.matWorld != mat ||
                 m_pending.cmd.attr != "roughness"))
                FinalizePending();
            if (!m_pending.active) {
                m_pending.active = true;
                m_pending.cmd = EditCmd{};
                m_pending.cmd.verb = EditVerb::SetMatAttr;
                m_pending.cmd.matWorld = mat;
                m_pending.cmd.attr = "roughness";
                ReadSharedMatAttr(
                    mat, "roughness", m_pending.cmd.beforeVec4, m_pending.cmd.beforeNum);
            }
            WriteSharedMatAttr(mat, "roughness", glm::vec4(0), rough);
            m_pending.cmd.number = rough;
        }
        if (ImGui::IsItemDeactivatedAfterEdit() && m_pending.active &&
            m_pending.cmd.attr == "roughness")
            FinishDrag();
        // ---- Fine-scale cavity strength (indirect lighting only) ----
        float cavityStrength =
            m->values.textures2.z < 0 ? 1.0f : float(m->values.textures2.z) / 1000.0f;
        if (attr::Slider("Cavity strength",
                         &cavityStrength,
                         0.0f,
                         1.0f,
                         "%.2f",
                         "Fine-scale cavity map strength on indirect lighting")) {
            if (m_pending.active &&
                (m_pending.cmd.verb != EditVerb::SetMatAttr || m_pending.cmd.matWorld != mat ||
                 m_pending.cmd.attr != "cavityStrength"))
                FinalizePending();
            if (!m_pending.active) {
                m_pending.active = true;
                m_pending.cmd = EditCmd{};
                m_pending.cmd.verb = EditVerb::SetMatAttr;
                m_pending.cmd.matWorld = mat;
                m_pending.cmd.attr = "cavityStrength";
                ReadSharedMatAttr(
                    mat, "cavityStrength", m_pending.cmd.beforeVec4, m_pending.cmd.beforeNum);
            }
            WriteSharedMatAttr(mat, "cavityStrength", glm::vec4(0), cavityStrength);
            m_pending.cmd.number = cavityStrength;
        }
        if (ImGui::IsItemDeactivatedAfterEdit() && m_pending.active &&
            m_pending.cmd.attr == "cavityStrength")
            FinishDrag();
        // ---- EMISSIVE COLOR + STRENGTH (HDR — the BLOOM link) ----
        // The strength is the HDR radiance multiplier, the SAME
        // scale the bloom threshold thresholds (pre-exposure HDR;
        // the sunlit default thr=400, the panel slider to 4000):
        // emissive * strength must CROSS the threshold for the glow
        // to bloom (the bloom pass prefilters at threshold/knee —
        // the exposure-relative scaling is the renderer's). The OLD
        // combined control rode the strength on ColorEdit4's A
        // slider — capped at 1.0, an emissive could NEVER cross a
        // 400-threshold: "emissive not considered in lit view" —
        // it read as a faint additive tint and never glowed.
        glm::vec4 em(m->values.emissiveFactor.x,
                     m->values.emissiveFactor.y,
                     m->values.emissiveFactor.z,
                     1.0f);
        if (attr::Color("Emissive color",
                        &em.x,
                        "The emissive TINT (RGB); the intensity is the "
                        "strength row")) {
            if (m_pending.active &&
                (m_pending.cmd.verb != EditVerb::SetMatAttr || m_pending.cmd.matWorld != mat ||
                 m_pending.cmd.attr != "emissive"))
                FinalizePending();
            if (!m_pending.active) {
                m_pending.active = true;
                m_pending.cmd = EditCmd{};
                m_pending.cmd.verb = EditVerb::SetMatAttr;
                m_pending.cmd.matWorld = mat;
                m_pending.cmd.attr = "emissive";
                ReadSharedMatAttr(
                    mat, "emissive", m_pending.cmd.beforeVec4, m_pending.cmd.beforeNum);
            }
            // The color edit PRESERVES the current strength: the
            // picker's own A slider (0..1) would clobber an HDR
            // strength back to a faint tint — the strength row owns
            // that field; write the picker's RGB with the live
            // strength as the w.
            WriteSharedMatAttr(
                mat, "emissive", glm::vec4(em.x, em.y, em.z, m->values.params2.z), 0.0);
            m_pending.cmd.vec4 = glm::vec4(em.x, em.y, em.z, m->values.params2.z);
        }
        if (ImGui::IsItemDeactivatedAfterEdit() && m_pending.active &&
            m_pending.cmd.attr == "emissive")
            FinishDrag();
        {
            float strength = m->values.params2.z;
            if (attr::Float("Emissive strength",
                            &strength,
                            5.0f,
                            0.0f,
                            4000.0f,
                            "%.1f",
                            "HDR radiance multiplier — same HDR scale as the "
                            "bloom threshold: past it, the emissive BLOOMS "
                            "(sunlit scenes read ~400; 1.0 is a faint tint)")) {
                if (m_pending.active &&
                    (m_pending.cmd.verb != EditVerb::SetMatAttr || m_pending.cmd.matWorld != mat ||
                     m_pending.cmd.attr != "emissiveStrength"))
                    FinalizePending();
                if (!m_pending.active) {
                    m_pending.active = true;
                    m_pending.cmd = EditCmd{};
                    m_pending.cmd.verb = EditVerb::SetMatAttr;
                    m_pending.cmd.matWorld = mat;
                    m_pending.cmd.attr = "emissiveStrength";
                    ReadSharedMatAttr(
                        mat, "emissiveStrength", m_pending.cmd.beforeVec4, m_pending.cmd.beforeNum);
                }
                WriteSharedMatAttr(mat, "emissiveStrength", glm::vec4(0), strength);
                m_pending.cmd.number = strength;
            }
            if (ImGui::IsItemDeactivatedAfterEdit() && m_pending.active &&
                m_pending.cmd.attr == "emissiveStrength")
                FinishDrag();
        }
    }

    // ---- Attribute flags + alpha ------------------------------------
    ImGui::SeparatorText("Material flags");
    {
        if (attr::Bool("DS", m->doubleSided, "DOUBLE SIDED — both faces shade")) {
            EditCmd c{};
            c.verb = EditVerb::SetMatAttr;
            c.matWorld = mat;
            c.attr = "doubleSided";
            c.number = m->doubleSided ? 0.0 : 1.0;
            ReadSharedMatAttr(mat, "doubleSided", c.beforeVec4, c.beforeNum);
            Do(c);
        }
        if (attr::Bool("Shadow",
                       m->castsShadows,
                       "CASTS SHADOWS — off excludes it from the shadow "
                       "passes (decal-style)")) {
            EditCmd c{};
            c.verb = EditVerb::SetMatAttr;
            c.matWorld = mat;
            c.attr = "castsShadows";
            c.number = m->castsShadows ? 0.0 : 1.0;
            ReadSharedMatAttr(mat, "castsShadows", c.beforeVec4, c.beforeNum);
            Do(c);
        }
        // Sun contact-shadow receive gate (the emissiveFactor.w flags
        // word - see mesh.h); a NEW row (the one above is three wide).
        {
            const bool recvContact = (tour::MaterialFlagsFromWord(m->values.emissiveFactor.w) &
                                      tour::kMaterialFlagReceiveContactShadows) != 0;
            if (attr::Bool("Contact",
                           recvContact,
                           "RECEIVES SUN CONTACT SHADOWS — off excludes this "
                           "material from the contact march's visibility (the "
                           "cascade shadow stays)")) {
                EditCmd c{};
                c.verb = EditVerb::SetMatAttr;
                c.matWorld = mat;
                c.attr = "contactShadows";
                c.number = recvContact ? 0.0 : 1.0;
                ReadSharedMatAttr(mat, "contactShadows", c.beforeVec4, c.beforeNum);
                Do(c);
            }
        }
        {
            const bool interior = (tour::MaterialFlagsFromWord(m->values.emissiveFactor.w) &
                                   tour::kMaterialFlagWindowInterior) != 0;
            if (attr::Bool("Window interior",
                           interior,
                           "Use a baked day/night room atlas in Emissive. One UV tile per pane. "
                           "Use a dark opaque lit material with white emissive tint.")) {
                EditCmd c{};
                c.verb = EditVerb::SetMatAttr;
                c.matWorld = mat;
                c.attr = "windowInterior";
                c.number = interior ? 0.0 : 1.0;
                ReadSharedMatAttr(mat, c.attr, c.beforeVec4, c.beforeNum);
                Do(c);
            }
            if (interior) {
                if (m->values.layerMaterials.w > 1)
                    ImGui::TextDisabled("Window interiors require a single material layer.");
                if (m->values.textures2.x < 0)
                    ImGui::TextDisabled("Assign a window atlas to Emissive.");
                if (m->values.params2.z <= 0.0f ||
                    glm::length(glm::vec3(m->values.emissiveFactor)) == 0.0f)
                    ImGui::TextDisabled("Set emissive color and strength above zero.");
                ImGui::TextDisabled("Preview day/night with the environment sun elevation.");
            }
        }
        {
            const bool cloth = (tour::MaterialFlagsFromWord(m->values.emissiveFactor.w) &
                                tour::kMaterialFlagClothSheen) != 0;
            if (attr::Bool(
                    "Cloth sheen",
                    cloth,
                    "The Order: 1886 velvet microfiber BRDF; roughness controls fuzz width")) {
                EditCmd c{};
                c.verb = EditVerb::SetMatAttr;
                c.matWorld = mat;
                c.attr = "clothSheen";
                c.number = cloth ? 0.0 : 1.0;
                ReadSharedMatAttr(mat, "clothSheen", c.beforeVec4, c.beforeNum);
                Do(c);
            }
        }
        {
            const bool skin = (tour::MaterialFlagsFromWord(m->values.emissiveFactor.w) &
                               tour::kMaterialFlagSkinDualLobe) != 0;
            if (attr::Bool("Skin dual-lobe GGX",
                           skin,
                           "Roughness controls both direct highlights. Disable Cloth sheen to use "
                           "skin.")) {
                EditCmd c{};
                c.verb = EditVerb::SetMatAttr;
                c.matWorld = mat;
                c.attr = "skinDualLobe";
                c.number = skin ? 0.0 : 1.0;
                ReadSharedMatAttr(mat, "skinDualLobe", c.beforeVec4, c.beforeNum);
                Do(c);
            }
        }
        int alpha = int(m->alphaMode);
        if (attr::Enum("Alpha",
                       &alpha,
                       "Opaque\0Mask (cutout)\0Blend\0",
                       "Alpha: the blend/cutout mode (the cut value reads "
                       "here once the Mask editor lands)")) {
            EditCmd c{};
            c.verb = EditVerb::SetMatAttr;
            c.matWorld = mat;
            c.attr = "alphaMode";
            c.number = double(alpha);
            ReadSharedMatAttr(mat, "alphaMode", c.beforeVec4, c.beforeNum);
            Do(c);
        }
    }

    // ---- PBR texture slots (the registry picker + thumbnails) -----
    ImGui::SeparatorText("Texture slots");
    struct SlotDef {
        const char* label;
        const char* attr;
        int* slot;
    };
    int tBC = m->values.textures.x, tMR = m->values.textures.y;
    int tN = m->values.textures.z, tO = m->values.textures.w;
    int tE = m->values.textures2.x, tC = m->values.textures2.y;
    const SlotDef slots[] = {
        {"Base color", "baseColorTex", &tBC},
        {"Metallic-rough", "metallicRoughTex", &tMR},
        {"Normal", "normalTex", &tN},
        {"Occlusion", "occlusionTex", &tO},
        {"Cavity", "cavityTex", &tC},
        {"Emissive", "emissiveTex", &tE},
    };
    for (const SlotDef& s : slots) {
        ImGui::PushID(s.attr);
        std::string preview =
            *s.slot >= 0 ? ("tex." + std::to_string(*s.slot)) : std::string("(none)");
        const auto texture = findTexture(*s.slot);
        if (texture != texList.end())
            preview = std::filesystem::path(texture->first.Str()).filename().generic_string();
        // Texture slots follow the same name/value columns as all
        // other inspector properties. Keep the thumbnail in the
        // value cell, not to the left of the label.
        attr::LabelCell(s.label, nullptr);
        if (texture != texList.end()) {
            const ImTextureID tid = TextureThumb(texture->second).id;
            if (tid != 0) {
                ImGui::Image(tid, ImVec2(28, 28));
                ImGui::SameLine();
            }
        }
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::BeginCombo("##value", preview.c_str())) {
            m_assetIndex.refresh(m_assetDb);
            const auto& texAssets = m_assetIndex.textures;
            if (ImGui::Selectable("(none)", *s.slot < 0)) {
                EditCmd c{};
                c.verb = EditVerb::SetMatAttr;
                c.matWorld = mat;
                c.attr = s.attr;
                c.number = -1.0;
                ReadSharedMatAttr(mat, s.attr, c.beforeVec4, c.beforeNum);
                Do(c);
            }
            if (texAssets.empty())
                ImGui::TextDisabled("(no texture assets in the project"
                                    " — import or create them in the asset browser)");
            for (const auto& ta : texAssets) {
                if (ImGui::Selectable(ta.name.c_str(), preview == ta.name)) {
                    int poolIdx = -1;
                    for (const auto& [uri, th] : texList)
                        if (uri.Str() == ta.abs) {
                            poolIdx = int(th.index());
                            break;
                        }
                    if (poolIdx < 0)
                        poolIdx = AddTextureFromFile(ta.abs);
                    if (poolIdx < 0)
                        continue;
                    EditCmd c{};
                    c.verb = EditVerb::SetMatAttr;
                    c.matWorld = mat;
                    c.attr = s.attr;
                    c.number = double(poolIdx);
                    ReadSharedMatAttr(mat, s.attr, c.beforeVec4, c.beforeNum);
                    Do(c);
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s\n%s", ta.abs.c_str(), ta.guid.c_str());
            }
            ImGui::EndCombo();
        }
        ImGui::PopID();
    }

    // Each scalar property can address any channel of the same
    // packed texture. The slot picker above can reuse the same image.
    ImGui::SeparatorText("Packed texture channels");
    struct ChannelDef {
        const char* label;
        const char* attr;
        int shift;
        int legacy;
    };
    const ChannelDef channelDefs[] = {
        {"AO", "aoChannel", 0, 0},
        {"Cavity", "cavityChannel", 2, 0},
        {"Roughness", "roughnessChannel", 4, 1},
        {"Metallic", "metallicChannel", 6, 2},
    };
    const char* channelNames[] = {"R", "G", "B", "A"};
    for (const ChannelDef& c : channelDefs) {
        ImGui::PushID(c.attr);
        const int packed = m->values.textures2.w;
        const int selected = packed < 0 ? c.legacy : ((packed >> c.shift) & 3);
        if (ImGui::BeginCombo(c.label, channelNames[selected])) {
            for (int channel = 0; channel < 4; ++channel) {
                if (!ImGui::Selectable(channelNames[channel], channel == selected))
                    continue;
                EditCmd cmd{};
                cmd.verb = EditVerb::SetMatAttr;
                cmd.matWorld = mat;
                cmd.attr = c.attr;
                cmd.number = double(channel);
                ReadSharedMatAttr(mat, c.attr, cmd.beforeVec4, cmd.beforeNum);
                Do(cmd);
            }
            ImGui::EndCombo();
        }
        ImGui::PopID();
    }

    // Layered materials are a distinct editor presentation. Plain
    // materials never expose inactive layer slots.
    const bool layered = m->values.layerMaterials.w > 0;
    if (ImGui::Button(layered ? "Save layered asset as..." : "New layered material..."))
        ImGui::OpenPopup("Layered asset");
    if (ImGui::BeginPopup("Layered asset")) {
        static char name[49] = "Blend";
        static std::string error;
        if (ImGui::IsWindowAppearing())
            error.clear();
        ImGui::InputText("Asset name", name, sizeof name);
        ImGui::TextDisabled("Creates a copy in content/materials for the selected node.");
        if (ImGui::Button("Create and assign") && CreateLayeredMaterial(mat, name, error)) {
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            return;
        }
        if (!error.empty())
            ImGui::TextWrapped("%s", error.c_str());
        ImGui::EndPopup();
    }
    if (layered) {
        ImGui::SeparatorText("Layered material");
        ImGui::TextDisabled("Vertex-color layer weights");

        glm::ivec4 lm = m->values.layerMaterials;
        const uint32_t count = uint32_t(m_world->materialLocations.size());
        for (int slot = 0; slot < 3; ++slot) {
            ImGui::PushID(slot);
            int cur = lm[slot];
            std::string preview = (cur >= 0 && uint32_t(cur) < count)
                                      ? ("mat." + std::to_string(cur))
                                      : std::string("(none)");
            char comboLabel[32];
            std::snprintf(comboLabel, sizeof(comboLabel), "Layer %d", slot + 1);
            if (ImGui::BeginCombo(comboLabel, preview.c_str())) {
                if (ImGui::Selectable("(none)", cur < 0))
                    cur = -1;
                for (uint32_t i = 0; i < count; ++i) {
                    if (i == mat || !world->GetMaterial(i) ||
                        world->GetMaterial(i)->values.layerMaterials.w > 0)
                        continue;
                    const auto& loc = m_world->materialLocations[i];
                    std::string uri =
                        loc.cluster ? std::string(loc.cluster->GetMaterialUri(loc.handle).Str())
                                    : "";
                    char item[320];
                    std::snprintf(
                        item, sizeof(item), "%u: %s", i, uri.empty() ? "(unnamed)" : uri.c_str());
                    if (ImGui::Selectable(item, cur == int(i)))
                        cur = int(i);
                }
                ImGui::EndCombo();
            }
            ImGui::PopID();
            if (cur != lm[slot]) {
                glm::ivec4 nl = lm;
                nl[slot] = cur;
                if (cur >= 0)
                    nl.w = std::max(nl.w, slot + 2);
                EditCmd c{};
                c.verb = EditVerb::SetMatAttr;
                c.matWorld = mat;
                c.attr = "layers";
                glm::vec4 v4;
                double num = 0.0;
                ReadSharedMatAttr(mat, "layers", v4, num);
                c.beforeVec4 = v4;
                c.beforeNum = num;
                c.vec4 = glm::vec4(float(nl.x), float(nl.y), float(nl.z), float(nl.w));
                c.number = double(nl.w);
                Do(c);
            }
        }
        int layerCount = lm.w;
        if (attr::Int("Active layers",
                      &layerCount,
                      1,
                      4,
                      "RGBA vertex weights blend layers 1..3 over this "
                      "material (layer 0)")) {
            glm::ivec4 nl = lm;
            nl.w = layerCount;
            EditCmd c{};
            c.verb = EditVerb::SetMatAttr;
            c.matWorld = mat;
            c.attr = "layers";
            glm::vec4 v4;
            double num = 0.0;
            ReadSharedMatAttr(mat, "layers", v4, num);
            c.beforeVec4 = v4;
            c.beforeNum = num;
            c.vec4 = glm::vec4(float(nl.x), float(nl.y), float(nl.z), float(nl.w));
            c.number = double(nl.w);
            Do(c);
        }
        // Travel: jump to a layer material (the trail keeps the way
        // back; the jump raises the Inspector's focus page).
        for (int slot = 0; slot < 3; ++slot) {
            const int target = m->values.layerMaterials[slot];
            if (target < 0 || uint32_t(target) >= m_world->materialLocations.size())
                continue;
            ImGui::PushID(100 + slot);
            if (ImGui::SmallButton("Go to layer material >>")) {
                m_materialTrail.push_back(m_materialFocus);
                m_materialFocus = uint32_t(target);
            }
            ImGui::PopID();
        }
    }
}

void EditorApp::DrawMaterialEditor() {
    if (!m_world || m_world->materialLocations.empty()) {
        ImGui::TextDisabled("No materials (open a scene).");
        return;
    }
    // AUTO-FOLLOW THE SELECTION: the tab positions itself on the
    // CURRENT SELECTION's material — picking a node in the viewport
    // (or the outliner) lands its material here (the manual combo
    // still works between selections: the follow only fires when the
    // SELECTION's material CHANGED, not on every frame).
    {
        uint32_t selMat = UINT32_MAX;
        if (m_selected != UINT32_MAX) {
            if (const ::tour::MaterialRow* row = FindMaterial(m_world->m_hierarchy, m_selected))
                selMat = row->material;
        }
        if (selMat != m_matEditorSelFromSel) {
            m_matEditorSelFromSel = selMat;
            if (selMat != UINT32_MAX && selMat < m_world->materialLocations.size())
                m_matEditorSel = selMat;
        }
    }
    // Material picker.
    if (m_matEditorSel == UINT32_MAX || m_matEditorSel >= m_world->materialLocations.size())
        m_matEditorSel = m_defaultMatWorld != UINT32_MAX ? m_defaultMatWorld : 0;
    {
        const auto& loc = m_world->materialLocations[m_matEditorSel];
        std::string preview = "mat." + std::to_string(m_matEditorSel);
        if (loc.cluster) {
            const std::string uri = std::string(loc.cluster->GetMaterialUri(loc.handle).Str());
            if (!uri.empty())
                preview += " " + uri;
        }
        const float focusWidth =
            ImGui::CalcTextSize("Focus >>").x + 2 * ImGui::GetStyle().FramePadding.x;
        const bool inlineFocus = ImGui::GetContentRegionAvail().x > focusWidth + 120;
        ImGui::SetNextItemWidth(inlineFocus ? -focusWidth - ImGui::GetStyle().ItemSpacing.x : -1.f);
        if (ImGui::BeginCombo("##Material", preview.c_str())) {
            for (uint32_t i = 0; i < m_world->materialLocations.size(); ++i) {
                const auto& l2 = m_world->materialLocations[i];
                std::string uri =
                    l2.cluster ? std::string(l2.cluster->GetMaterialUri(l2.handle).Str()) : "";
                char item[320];
                std::snprintf(
                    item, sizeof(item), "%u: %s", i, uri.empty() ? "(unnamed)" : uri.c_str());
                if (ImGui::Selectable(item, m_matEditorSel == i))
                    m_matEditorSel = i;
            }
            ImGui::EndCombo();
        }
        if (inlineFocus)
            ImGui::SameLine();
        if (ImGui::SmallButton("Focus >>")) {
            m_showInspectorPanel = true;
            m_requestedPanel = "Inspector";
            m_materialTrail.push_back(m_materialFocus);
            m_materialFocus = m_matEditorSel;
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Opens the full material page in the "
                              "Inspector (emissive, alpha, flags, layer travel).");
    }
    // THE SHARED BODY: slots + scalars + flags + layers + previews —
    // the same surface the node page and the focus page render.
    DrawMaterialBody(m_matEditorSel);
}

} // namespace editor
