// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"

#include <algorithm>
#include <artifact_cache/assetdb.h>
#include <cstdio>
#include <filesystem>
#include <imgui.h>
#include <source_import/asset_export.h>
#include <stb_image_write.h>

namespace editor {
namespace {
std::string PreviewGuid(const tour::World& world, uint32_t mat) {
    if (!world.GetMaterial(mat))
        return {};
    const auto& location = world.materialLocations[mat];
    const std::string uri = location.cluster->GetMaterialUri(location.handle).Str();
    // WorldPage registers asset://<guid> with collapsed separators.
    constexpr std::string_view prefix = "asset:/";
    if (!uri.starts_with(prefix))
        return {};
    auto guid = uri.substr(prefix.size());
    return smvk::cache::IsValidAssetGuid(guid) ? guid : std::string{};
}

// A preview is derived data. Only an existing in-project material can own
// the automatic target. Check the registry in both directions and the
// current source, including when a file has moved since opening the panel.
std::string Sidecar(smvk::cache::AssetDatabase& db,
                    const std::string& root,
                    const std::string& guid) {
    namespace fs = std::filesystem;
    std::string source, actual;
    if (guid.empty() || root.empty() || !db.IsOpen() || !db.PathForGuid(guid, source) ||
        !db.GuidForPath(source, actual) || actual != guid)
        return {};
    std::error_code ec;
    const auto rel = fs::relative(source, root, ec);
    if (ec || rel.empty() || rel.is_absolute() || *rel.begin() == ".." ||
        rel.extension() != ".material" || fs::is_symlink(source, ec) || ec ||
        !fs::is_regular_file(source, ec) || ec || fs::file_size(source, ec) > 1024 * 1024 || ec)
        return {};
    smvk::assets::MaterialAsset material;
    std::string error;
    if (!smvk::assets::LoadMaterialAsset(source, material, error) || material.guid != guid)
        return {};
    const auto path = source + ".png";
    const auto status = fs::symlink_status(path, ec);
    if (status.type() != fs::file_type::not_found && (ec || !fs::is_regular_file(status)))
        return {};
    return path;
}

// Do not truncate a previous thumbnail on a short write. The stage lives
// in the destination directory, so publication is one same-volume rename.
bool WriteThumbnail(const std::filesystem::path& path, const std::vector<uint8_t>& pixels) {
    namespace fs = std::filesystem;
    constexpr int size = app::ThumbnailGenerator::Size;
    if (pixels.size() != size * size * 4)
        return false;
    const auto temp = path.parent_path() / (tour::GenerateUuid() + ".tmp");
#ifdef _WIN32
    auto* out = _wfopen(temp.c_str(), L"wbx");
#else
    auto* out = std::fopen(temp.c_str(), "wbx");
#endif
    if (!out)
        return false;
    const auto write = [](void* data, void* bytes, int length) {
        std::fwrite(bytes, 1, size_t(length), static_cast<FILE*>(data));
    };
    const bool encoded =
        stbi_write_png_to_func(write, out, size, size, 4, pixels.data(), size * 4) &&
        !std::ferror(out);
    std::error_code ec;
    if (!std::fclose(out) && encoded) {
        fs::rename(temp, path, ec);
        if (!ec)
            return true;
    }
    fs::remove(temp, ec);
    return false;
}
} // namespace

const tour::Material* EditorApp::PreviewMaterial() const {
    // The mutable overload marks a material dirty and rebuilds streaming demand.
    const tour::World* world = m_world.get();
    return world && m_previewTopology == world->materialTopologyRevision
               ? world->GetMaterial(m_matBallQueuedMat)
               : nullptr;
}

void EditorApp::CloseMaterialPreview() {
    m_showMaterialPreview = false;
    m_matBallQueuedMat = UINT32_MAX;
    m_previewTopology = 0;
    m_previewGuid.clear();
    m_matBallOutPath.clear();
    m_thumbnailSave = "none";
    m_thumbnailSidecar = false;
    m_previewReady = false;
}

void EditorApp::OpenMaterialPreview(uint32_t mat) {
    CloseMaterialPreview();
    if (!m_world)
        return;
    m_matBallQueuedMat = mat;
    m_previewTopology = m_world->materialTopologyRevision;
    m_previewGuid = PreviewGuid(*m_world, mat);
    m_showMaterialPreview = PreviewMaterial() != nullptr;
    if (m_showMaterialPreview)
        m_requestedPanel = "Material preview";
}

bool EditorApp::QueueMaterialThumbnail() {
    if (!PreviewMaterial() || !m_matBallOutPath.empty())
        return false;
    m_matBallOutPath = Sidecar(m_assetDb, m_projectRoot, m_previewGuid);
    if (m_matBallOutPath.empty()) {
        m_thumbnailSave = "unavailable";
        return false;
    }
    m_thumbnailSidecar = true;
    m_thumbnailSave = "pending";
    return true;
}

tcp::Result EditorApp::TcpThumbnail(const tcp::Action& a) {
    using Op = tcp::Action::ThumbnailOp;
    const int shape = a.thumbnail == Op::Plane || a.thumbnail == Op::SavePlane ? 2
                      : a.thumbnail == Op::Cube || a.thumbnail == Op::SaveCube ? 1
                                                                               : 0;
    if (a.thumbnail != Op::Inspect) {
        if (a.mode != tcp::WorkMode::Active)
            return {"active_required"};
        if (a.thumbnail != Op::Close && m_workspace != Workspace::World)
            return {"world_required"};
        if (!m_matBallOutPath.empty() || m_cookRunning || TaskWindowBlocking())
            return {"busy"};
        if (a.thumbnail == Op::Close) {
            CloseMaterialPreview();
        } else if (a.thumbnail == Op::SaveCube || a.thumbnail == Op::SaveSphere ||
                   a.thumbnail == Op::SavePlane) {
            if (!m_tcpConfig.projectWrites)
                return {"project_read_only"};
            if (!m_showMaterialPreview || !PreviewMaterial() || !m_previewReady ||
                m_previewGuid != a.term.data() || m_materialPreviewPrimitive != shape)
                return {"stale_preview"};
            if (!QueueMaterialThumbnail())
                return {"invalid_asset"};
        } else {
            const int mat = MatWorldForUri(std::string("asset://") + a.term.data());
            if (mat < 0)
                return {"material_not_loaded"};
            OpenMaterialPreview(uint32_t(mat));
            m_materialPreviewPrimitive = shape;
        }
    }
    tcp::Result result;
    result.scene = m_tcpScene;
    auto& info = result.data.emplace<tcp::ThumbnailInfo>();
    info.open = m_showMaterialPreview;
    info.shape = m_materialPreviewPrimitive == 2   ? "plane"
                 : m_materialPreviewPrimitive == 1 ? "cube"
                                                   : "sphere";
    info.ready = info.open && m_previewReady && PreviewMaterial();
    info.save = m_thumbnailSave;
    if (info.open && PreviewMaterial())
        std::copy(m_previewGuid.begin(), m_previewGuid.end(), info.guid.begin());
    return result;
}

ImTextureID EditorApp::MaterialPreviewTexture() {
    if (!m_thumbnails)
        m_thumbnails.emplace();
    if (!m_imgui || !m_context || !m_rendergraph ||
        !m_thumbnails->Prepare(*m_context, *m_rendergraph))
        return 0;
    if (!m_matBallPreviewTex)
        m_matBallPreviewTex = RegisterPreviewImage(m_thumbnails->View());
    return m_matBallPreviewTex;
}

// UI choices, including the first click and a primitive switch, must be
// resolved before the pass is recorded and before ImGui samples the image.
bool EditorApp::RecordMaterialPreview() {
    const auto* material = m_showMaterialPreview ? PreviewMaterial() : nullptr;
    using Primitive = app::ThumbnailGenerator::Primitive;
    m_previewReady = material && m_thumbnails &&
                     m_thumbnails->Record(*material,
                                          m_materialPreviewPrimitive == 2   ? Primitive::Plane
                                          : m_materialPreviewPrimitive == 1 ? Primitive::Cube
                                                                            : Primitive::Sphere);
    if (m_matBallOutPath.empty())
        return false;
    if (m_previewReady)
        return true;
    m_matBallOutPath.clear();
    m_thumbnailSave = "failed";
    m_thumbnailSidecar = false;
    Log("Thumbnail unavailable.");
    return false;
}

void EditorApp::DrawMaterialPreview() {
    if (!m_showMaterialPreview)
        return;
    if (m_matBallQueuedMat != UINT32_MAX && !PreviewMaterial()) {
        CloseMaterialPreview();
        return;
    }
    ImGui::SetNextWindowSize(ImVec2(360, 427), ImGuiCond_FirstUseEver);
    m_panelWindows.prepare("Material preview");
    if (ImGui::Begin("Material preview", &m_showMaterialPreview)) {
        const char* names[] = {"Sphere", "Cube", "Plane"};
        ImGui::SetNextItemWidth(std::min(150.0f, ImGui::GetContentRegionAvail().x));
        ImGui::BeginDisabled(!m_matBallOutPath.empty());
        if (ImGui::Combo("Primitive", &m_materialPreviewPrimitive, names, IM_ARRAYSIZE(names))) {
            m_previewReady = false;
            m_thumbnailSave = "none";
        }
        ImGui::EndDisabled();
        if (!PreviewMaterial()) {
            ImGui::TextDisabled("Select a material and click Open preview.");
        } else if (const ImTextureID tex = MaterialPreviewTexture()) {
            ImGui::BeginDisabled(!m_previewReady || !m_matBallOutPath.empty() || m_cookRunning);
            ImGui::BeginDisabled(m_previewGuid.empty());
            if (ImGui::Button("Save thumbnail") && !QueueMaterialThumbnail())
                Log("Select a registered project material or use Save as.");
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("Update the Assets tile beside the registered material.");
            ImGui::SameLine();
            if (ImGui::Button("Save as...")) {
                std::string path;
                if (NativeSaveThumbnail(path) && !path.empty()) {
                    auto ext = std::filesystem::path(path).extension();
                    if (ext == ".png" || ext == ".PNG") {
                        m_matBallOutPath = path;
                        m_thumbnailSidecar = false;
                        m_thumbnailSave = "pending";
                    } else
                        Log("Choose a filename ending in .png.");
                }
            }
            ImGui::EndDisabled();
            if (std::string_view(m_thumbnailSave) != "none") {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", m_thumbnailSave);
            }
            const auto room = ImGui::GetContentRegionAvail();
            const float side = std::min({room.x, room.y, 320.0f});
            if (side > 0) {
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (room.x - side) * .5f);
                ImGui::Image(tex, ImVec2(side, side));
            }
        } else
            ImGui::TextDisabled("Preview renderer unavailable");
    }
    ImGui::End();
    if (!m_showMaterialPreview)
        CloseMaterialPreview();
}

void EditorApp::ExportMatBallPng() {
    std::string path;
    path.swap(m_matBallOutPath);
    m_thumbnailSave = "failed";
    std::vector<uint8_t> pixels;
    if (m_thumbnailSidecar && Sidecar(m_assetDb, m_projectRoot, m_previewGuid) != path)
        Log("Thumbnail target changed. Open the material again.");
    else if (!m_thumbnails || !m_thumbnails->Readback(pixels))
        Log("Thumbnail readback failed.");
    else if (!WriteThumbnail(path, pixels))
        Log("Thumbnail write failed: " + path);
    else {
        for (auto& tile : m_assetThumbs)
            if (tile.path == path)
                tile.hasMtime = false;
        Log("Saved thumbnail: " + path);
        m_thumbnailSave = "saved";
    }
    m_thumbnailSidecar = false;
}

} // namespace editor
