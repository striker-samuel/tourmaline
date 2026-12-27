// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "editor_animation.h"
#include "editor_graph_canvas.h"
#include <Engine/Asset/state_machine.h>
#include <array>
#include <artifact_cache/assetdb.h>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace editor {

// Independent document editor: no dependency on a loaded .tour, World,
// renderer, or the placement graph. The window can edit an external
// .statemachine source selected in the content browser.
class StateMachineGraphEditor {
  public:
    // The host supplies project defaults. Standalone source files still work.
    std::function<std::string()> newPath;
    std::function<void(const std::string&)> published;
    bool Open(const std::string& file, bool discard = false);
    void New(bool discard = false);
    bool Save();
    void Undo();
    void Redo();
    void StopPreview();
    bool Wiring() const {
        return m_canvas.pendingFrom >= 0;
    }
    const tour::StateMachineAsset& Document() const {
        return m_doc;
    }
    bool AddState(std::string_view name);
    bool AddParameter(std::string_view name, std::string_view type);
    bool Connect(std::string_view from,
                 std::string_view to,
                 std::string_view parameter,
                 std::string_view compare = {},
                 double threshold = 0);
    bool Move(std::string_view name, graphui::CanvasPosition dst, bool begin = true);
    bool SelectTransition(size_t index);
    bool SetPriority(size_t index, size_t destination);
    std::string TransitionLabel(size_t index) const;
    bool HasDocument() const {
        return m_hasDoc;
    }
    void DrawBody(smvk::cache::AssetDatabase* registry = nullptr,
                  const std::string& asset = {},
                  int clip = 0);
    struct Take {
        std::string name;
        double duration{}, fps{};
        size_t tracks{}, cues{};
        bool playable() const {
            return duration > 0 && std::isfinite(duration);
        }
        bool operator==(const Take&) const = default;
    };
    static bool ReadTakes(smvk::cache::AssetDatabase& registry,
                          const std::string& guid,
                          std::vector<Take>& takes,
                          std::string& error);
    bool BindMotion(smvk::cache::AssetDatabase& registry,
                    std::string_view state,
                    const tour::StateMotion* binding,
                    const Take* expected = nullptr,
                    bool playbackOnly = false);
    bool RefreshTakes(smvk::cache::AssetDatabase& registry);
    bool SetInput(std::string_view parameter, double value);
    bool Preview(smvk::cache::AssetDatabase& registry, bool reset, bool tick);
    const tour::StateMachineInstance* Player() const {
        return m_player ? &*m_player : nullptr;
    }
    const tour::Clip* PreviewClip() const {
        return m_motionClip ? &*m_motionClip : nullptr;
    }
    ClipTimeline& Timeline() {
        return m_timeline;
    }
    [[nodiscard]] bool Dirty() const {
        return m_dirty;
    }
    [[nodiscard]] bool Focused() const {
        return m_focused;
    }
    [[nodiscard]] const std::string& Path() const {
        return m_path;
    }
    std::string_view SavedSource() const {
        return m_original;
    }
    [[nodiscard]] const std::string& Error() const {
        return m_error;
    }

  private:
    // Only takes with a unique source name can be tracked across exports.
    // Keep this editor annotation separate from the runtime index binding.
    using TakeNames = std::map<std::string, std::string, std::less<>>;
    TakeNames m_takeNames;
    struct Snapshot {
        tour::StateMachineAsset doc;
        graphui::CanvasState canvas;
        TakeNames takeNames;
        bool dirty;
    };
    void PushUndo();
    void StepHistory(std::vector<Snapshot>& source, std::vector<Snapshot>& destination);

    void ResetHistory();
    void RemoveState(uint32_t index);
    void RemoveParameter(uint32_t index);
    void DrawParams();
    void DrawSelection();
    void DrawPreview(smvk::cache::AssetDatabase& registry, const std::string& asset, int clip);

    tour::StateMachineAsset m_doc;
    std::optional<tour::StateMachineInstance> m_player;
    std::vector<double> m_inputs;
    struct PreviewSource {
        std::string bytes;
        tour::AnimDoc parsed;
    };
    bool LoadPreview(smvk::cache::AssetDatabase& registry,
                     const tour::StateMotion& motion,
                     std::string_view expectedName);
    std::array<PreviewSource, 2> m_previewSources;
    std::optional<tour::Clip> m_motionClip;
    ClipTimeline m_timeline;
    int m_track = 0;
    std::string m_motionError, m_refreshStatus;
    // Keep only the menu rows between frames. Binding rechecks the source.
    std::vector<Take> m_takes;
    std::string m_takeGuid;
    ImGuiTextFilter m_takeFilter;
    int m_preferredTake = 0;
    graphui::CanvasState m_canvas;
    std::string m_path, m_error, m_original;
    std::array<char, 1024> m_pathField{};
    std::array<char, 96> m_newState{'i', 'd', 'l', 'e', '\0'};
    std::array<char, 96> m_newParam{'s', 'p', 'e', 'e', 'd', '\0'};
    std::array<char, 96> m_renameField{};
    int m_renameTarget = -1;
    int m_newParamKind = 2; // float
    bool m_dirty = false;
    bool m_focused = false;
    bool m_hasDoc = false;
    std::vector<Snapshot> m_undo, m_redo;
};

} // namespace editor
