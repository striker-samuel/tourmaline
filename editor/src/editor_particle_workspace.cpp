// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"
#include "editor_asset_creation.h"
#include "editor_change_ui.h"
#include <artifact_cache/assetdb.h>

namespace editor {
namespace {
namespace fs = std::filesystem;
using particles::FileOp;

bool contentPath(const fs::path& project, const fs::path& file) {
    if (project.empty() || file.empty())
        return false;
    std::error_code ec;
    const auto root = fs::weakly_canonical(project, ec);
    if (ec || root.empty())
        return false;
    const auto content = fs::weakly_canonical(root / "content", ec);
    if (ec || content != root / "content")
        return false;
    auto canonical = fs::weakly_canonical(file, ec);
    if (ec)
        return false;
    const auto relative = canonical.lexically_relative(content);
    return !relative.empty() && !relative.is_absolute() && *relative.begin() != "..";
}
} // namespace

bool EditorApp::OpenParticleAsset(const std::string& path) {
    const fs::path file(path);
    if (file.extension() != ".tourfx" || !contentPath(m_projectRoot, file))
        return false;
    std::string id, actual, error;
    if (!m_assetDb.IsOpen() || !m_assetDb.GuidForPath(file.generic_string(), id) ||
        !smvk::cache::ReadAssetMeta(path, actual, error) || id != actual) {
        Log("Rescan project assets before opening this effect.");
        return false;
    }
    if (m_effect.path != file || id != m_effect.guid) {
        if (m_effect.dirty) {
            Log("Save or discard the current particle effect before opening another.");
            return false;
        }
        particles::Effect incoming;
        if (!incoming.open(file)) {
            Log(incoming.error);
            return false;
        }
        if (!SetWorkspace(Workspace::Particles))
            return false;
        // A new document must retire old sprite rows even if its numbers match.
        incoming.guid = id;
        incoming.lab.revision = m_effect.lab.revision + 1;
        m_effect = std::move(incoming);
        ++m_tcpScene;
    } else {
        if (!SetWorkspace(Workspace::Particles))
            return false;
        // An explicit reopen is also a refresh when the watcher is disabled.
        if (!m_effect.dirty && !m_effect.open(file))
            return false;
        ++m_tcpScene;
    }
    m_assetsSel = m_assetsAnchor = path;
    m_assetsSelSet = {path};
    return true;
}

const char* EditorApp::EffectAction(FileOp op) {
    auto& fx = m_effect;
    if (op == FileOp::Status)
        return nullptr;
    auto fail = [&](const char* reason, const char* message) {
        fx.error = message;
        return reason;
    };
    if (op == FileOp::New || op == FileOp::Reload || op == FileOp::Discard) {
        if (fx.dirty && op != FileOp::Discard)
            return fail("dirty_effect", "Save or discard your draft first.");
        if (op == FileOp::New || (op == FileOp::Discard && fx.path.empty()))
            fx.blank();
        else if (fx.path.empty() || !contentPath(m_projectRoot, fx.path))
            return fail("invalid_asset", "No saved effect to reload.");
        else {
            // Reload is explicit. Never rebind a draft to another identity on Save.
            const auto path = fx.path.generic_string();
            std::string id, actual, error;
            if (!m_assetDb.GuidForPath(path, id) ||
                !smvk::cache::ReadAssetMeta(path, actual, error) || id != actual)
                return fail("asset_changed",
                            "Check the effect identity and rescan project assets.");
            if (!fx.open(fx.path, true))
                return "invalid_asset";
            fx.guid = id;
            NotifyAssetChanged(path,
                               AssetUpdates::Kind::Effect,
                               AssetUpdates::Source::Watcher,
                               AssetUpdates::revision(fx.source));
        }
        ++m_tcpScene;
        return nullptr;
    }
    if (m_cookRunning || m_projectRoot.empty() || !m_assetDb.IsOpen())
        return fail("registry_unavailable", "Open a writable project and finish any running cook.");
    const bool create = fx.path.empty() || op == FileOp::Copy;
    auto file = fx.path;
    if (create) {
        const auto dir = AssetCreateDirectory(m_projectRoot, m_assetsDir, "effects");
        if (!contentPath(m_projectRoot, dir))
            return fail("invalid_folder", "Choose a directory under project content.");
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (ec)
            return fail("invalid_folder", "Cannot create the effects folder.");
        file = UniqueAssetCreatePath(dir, "Particle Effect", ".tourfx");
    }
    if (!contentPath(m_projectRoot, file))
        return fail("invalid_asset", "Choose a file inside project content.");
    const auto path = file.generic_string();
    std::string guid, actual, error;
    if (!create && (!m_assetDb.GuidForPath(path, guid) || guid != fx.guid ||
                    !smvk::cache::ReadAssetMeta(path, actual, error) || guid != actual)) {
        fx.external = true;
        return fail("asset_changed", "The asset identity changed on disk. Save a copy.");
    }
    if (!fx.write(file, create))
        return fx.external ? "asset_changed" : "save_failed";
    AdoptProjectAsset(path, "particle");
    if (!m_assetDb.GuidForPath(path, guid) || !smvk::cache::IsValidAssetGuid(guid))
        return fail("registry_failed",
                    "The file was saved, but registry publication failed. Try Save copy.");
    fx.guid = guid;
    m_assetsSel = m_assetsAnchor = path;
    m_assetsSelSet = {path};
    m_assetsDir = file.parent_path().generic_string();
    NotifyAssetChanged(path,
                       AssetUpdates::Kind::Effect,
                       AssetUpdates::Source::Editor,
                       AssetUpdates::revision(fx.source));
    return nullptr;
}

void EditorApp::DrawEffectWorkspace() {
    auto& fx = m_effect;
    auto& lab = fx.lab;
    auto& io = ImGui::GetIO();
    const bool keys = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
                      !io.WantTextInput && !ImGui::IsAnyItemActive() &&
                      !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup);
    if (keys && io.KeyCtrl && !io.KeyAlt) {
        if (ImGui::IsKeyPressed(ImGuiKey_S, false))
            EffectAction(io.KeyShift ? FileOp::Copy : FileOp::Save);
        if (ImGui::IsKeyPressed(ImGuiKey_Z, false))
            ParticleShortcut(io.KeyShift ? particles::Op::Redo : particles::Op::Undo);
        if (ImGui::IsKeyPressed(ImGuiKey_Y, false))
            ParticleShortcut(particles::Op::Redo);
    }
    if (keys && ImGui::IsKeyPressed(ImGuiKey_Delete, false))
        ParticleShortcut(particles::Op::Remove);
    ImGui::PushID("projectEffect");
    if (ImGui::Button("New effect"))
        EffectAction(FileOp::New);
    ImGui::SameLine();
    if (ui::SaveChanges(fx.dirty, "Save effect", true))
        EffectAction(FileOp::Save);
    ImGui::SameLine();
    if (ImGui::Button("Save copy"))
        EffectAction(FileOp::Copy);
    ImGui::SameLine();
    if (fx.dirty) {
        if (ImGui::Button("Discard..."))
            ImGui::OpenPopup("Discard particle changes?");
        if (ImGui::BeginPopup("Discard particle changes?")) {
            ImGui::TextUnformatted("Discard unsaved effect edits?");
            if (ImGui::Button("Discard")) {
                EffectAction(FileOp::Discard);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Keep draft"))
                ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
    } else {
        ImGui::BeginDisabled(fx.path.empty());
        if (ImGui::Button("Reload"))
            EffectAction(FileOp::Reload);
        ImGui::EndDisabled();
    }
    if (ImGui::GetContentRegionAvail().x > 630)
        ImGui::SameLine();
    auto name = fx.path.empty() ? std::string("Untitled effect") : fx.path.filename().string();
    {
        ui::PendingChange mark(fx.dirty);
        ImGui::TextUnformatted(mark.label(name).c_str());
    }
    if (fx.external)
        ImGui::TextColored(ui::changeColors.conflict,
                           "Source changed on disk. Save a copy or discard edits.");
    else if (!fx.error.empty())
        ImGui::TextColored(ui::changeColors.conflict, "%s", fx.error.c_str());
    auto preview = tour::Evaluate(
        lab.graph,
        [](const std::string& type, int, std::vector<tour::Point>& points, std::string& error) {
            if (type != particles::anchor) {
                error =
                    "Scene point sources require a world. Solo a billboard to audition it here.";
                return false;
            }
            points.emplace_back();
            return true;
        },
        11);
    lab.update(preview);
    ImGui::Separator();
    DrawParticleGraphBody();
    ImGui::PopID();
}
} // namespace editor
