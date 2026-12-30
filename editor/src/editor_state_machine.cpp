// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_state_machine.h"
#include "editor_asset_inspect.h"
#include "editor_change_ui.h"
#include <Engine/Asset/state_machine_writer.h>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <locale>
#include <sstream>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

namespace editor {
using namespace tour;
namespace {
namespace fs = std::filesystem;

template <size_t N> void ToBuffer(std::array<char, N>& dst, const std::string& text) {
    dst.fill('\0');
    std::strncpy(dst.data(), text.c_str(), N - 1);
}
bool ValidFilename(const fs::path& p) {
    return p.extension() == ".statemachine" && p.has_filename() && !p.parent_path().empty();
}
StateCompare DefaultCompare(StateParamKind kind) {
    return kind == StateParamKind::Trigger ? StateCompare::Fired
           : kind == StateParamKind::Bool  ? StateCompare::Equal
                                           : StateCompare::Greater;
}
constexpr const char* kParamKinds[] = {"bool", "int", "float", "trigger"};
constexpr const char* kCompares[] = {"==", "!=", "<", "<=", ">", ">="};
} // namespace

void StateMachineGraphEditor::PushUndo() {
    StopPreview();
    if (m_undo.size() == 80)
        m_undo.erase(m_undo.begin());
    m_undo.push_back({m_doc, m_canvas, m_takeNames, m_dirty});
    m_redo.clear();
    m_dirty = true;
}
void StateMachineGraphEditor::StepHistory(std::vector<Snapshot>& source,
                                          std::vector<Snapshot>& destination) {
    if (source.empty())
        return;
    StopPreview();
    destination.push_back({std::move(m_doc), std::move(m_canvas), std::move(m_takeNames), m_dirty});
    auto& state = source.back();
    m_doc = std::move(state.doc);
    m_canvas = std::move(state.canvas);
    m_takeNames = std::move(state.takeNames);
    m_dirty = state.dirty;
    source.pop_back();
    m_canvas.pendingFrom = -1;
    m_canvas.selectedNode = -1;
    m_canvas.selectedLink = -1;
    m_canvas.dragNode = UINT32_MAX;
    m_renameTarget = -1;
    m_error.clear();
}
void StateMachineGraphEditor::Undo() {
    StepHistory(m_undo, m_redo);
}
void StateMachineGraphEditor::Redo() {
    StepHistory(m_redo, m_undo);
}
void StateMachineGraphEditor::ResetHistory() {
    StopPreview();
    m_undo.clear();
    m_redo.clear();
    m_canvas.selectedNode = -1;
    m_canvas.selectedLink = -1;
    m_canvas.pendingFrom = -1;
    m_renameTarget = -1;
}

bool StateMachineGraphEditor::Open(const std::string& file, bool discard) {
    if (m_dirty && !discard && m_hasDoc) {
        m_error = "Unsaved changes: save or discard before switching files.";
        return false;
    }
    std::error_code ec;
    const fs::path path(file);
    if (!ValidFilename(path) || !fs::is_regular_file(path, ec) || ec) {
        m_error = "Select an existing .statemachine file.";
        return false;
    }
    const auto length = fs::file_size(path, ec);
    if (ec || length > 1024 * 1024) {
        m_error = "State machine file is too large or unreadable (1 MiB limit).";
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        m_error = "Cannot open file for reading.";
        return false;
    }
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    StateMachineAsset parsed;
    std::string error;
    if (!ParseStateMachineText(text, parsed, error)) {
        m_error = error;
        return false;
    }
    graphui::CanvasState canvas;
    TakeNames takeNames;
    std::istringstream source(text);
    source.imbue(std::locale::classic());
    std::string line;
    while (std::getline(source, line)) {
        std::istringstream fields(line);
        fields.imbue(std::locale::classic());
        std::string marker, key, name;
        if (!(fields >> marker >> key >> name) || marker != "#")
            continue;
        if (key == "editor-take") {
            std::string guid, take;
            uint32_t index;
            const auto* motion = parsed.Motion(name);
            if (motion && fields >> guid >> index >> std::quoted(take) && !take.empty() &&
                guid == motion->guid && index == motion->clip &&
                take.find_first_of("\r\n\0", 0, 3) == std::string::npos)
                takeNames[name] = std::move(take);
            continue;
        }
        float x = 0, y = 0;
        if (key != "editor-pos" || !(fields >> x >> y) || !std::isfinite(x) || !std::isfinite(y) ||
            std::abs(x) > 100000 || std::abs(y) > 100000)
            continue;
        uint32_t id = parsed.State(name);
        if (id != UINT32_MAX)
            ++id;
        else if (name == "*")
            id = uint32_t(parsed.states.size() + 1);
        else
            continue;
        canvas.positions[id] = {x, y};
    }
    m_doc = std::move(parsed);
    m_takeNames = std::move(takeNames);
    m_canvas = std::move(canvas);
    m_path = file;
    m_original = std::move(text);
    ToBuffer(m_pathField, file);
    m_hasDoc = true;
    m_dirty = false;
    m_error.clear();
    ResetHistory();
    return true;
}

void StateMachineGraphEditor::New(bool discard) {
    if (m_dirty && !discard && m_hasDoc) {
        m_error = "Unsaved changes: save or discard before creating a new graph.";
        return;
    }
    m_doc = StateMachineAsset{};
    m_takeNames.clear();
    m_doc.states.push_back("idle");
    m_doc.entry = 0;
    m_canvas = graphui::CanvasState{};
    m_path.clear();
    m_original.clear();
    ToBuffer(m_pathField, newPath ? newPath() : std::string{});
    ToBuffer(m_newState, "new_state");
    m_hasDoc = true;
    m_dirty = true;
    m_error.clear();
    ResetHistory();
}

bool StateMachineGraphEditor::Save() {
    if (!m_hasDoc) {
        m_error = "No graph is open.";
        return false;
    }
    const fs::path target(m_pathField.data());
    if (!ValidFilename(target)) {
        m_error = "Enter a .statemachine path (including a parent directory).";
        return false;
    }
    std::error_code ec;
    if (!fs::is_directory(target.parent_path(), ec) || ec) {
        m_error = "The destination directory does not exist.";
        return false;
    }
    const bool replacing = !m_path.empty() && target == fs::path(m_path);
    if (replacing) {
        std::ifstream current(target, std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(current)), {});
        if (!current || bytes != m_original) {
            m_error = "Graph changed on disk. Reload or save to a new file.";
            return false;
        }
    } else if (fs::exists(target, ec) || ec) {
        m_error = "Choose a new file or open the existing graph before saving.";
        return false;
    }
    std::string text = SerializeStateMachineText(m_doc);
    if (text.empty()) {
        m_error = "State machine has invalid references/entry.";
        return false;
    }
    // Layout metadata is comments so the cook/runtime grammar remains
    // byte-for-byte compatible; avoid a sidecar editor asset kind.
    std::ostringstream positions;
    positions.imbue(std::locale::classic());
    positions << std::setprecision(9);
    for (const auto& [id, pos] : m_canvas.positions) {
        std::string name;
        if (id >= 1 && id <= m_doc.states.size())
            name = m_doc.states[id - 1];
        else if (id == m_doc.states.size() + 1)
            name = "*";
        if (!name.empty() && std::isfinite(pos.x) && std::isfinite(pos.y))
            positions << "# editor-pos " << name << " " << pos.x << " " << pos.y << "\n";
    }
    for (const auto& [state, name] : m_takeNames) {
        if (const auto* motion = m_doc.Motion(state))
            positions << "# editor-take " << state << ' ' << motion->guid << ' ' << motion->clip
                      << ' ' << std::quoted(name) << '\n';
    }
    text += positions.str();
    StateMachineAsset check;
    std::string reason;
    if (text.size() > 1024 * 1024) {
        m_error = "Graph exceeds the 1 MiB document limit.";
        return false;
    }
    if (!ParseStateMachineText(text, check, reason)) {
        m_error = "Save refused: " + reason;
        return false;
    }
    // Write a sibling temporary first. Failure never truncates the
    // original asset. On Windows explicitly replace the destination.
    fs::path tmp = target;
    tmp += std::string(".tmp-") +
           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out || !(out.write(text.data(), std::streamsize(text.size())))) {
            fs::remove(tmp, ec);
            m_error = "Failed to write temporary graph file.";
            return false;
        }
        out.flush();
        if (!out) {
            out.close();
            fs::remove(tmp, ec);
            m_error = "Failed to flush temporary graph file.";
            return false;
        }
    }
#ifdef _WIN32
    const bool renamed = ::MoveFileExW(tmp.c_str(),
                                       target.c_str(),
                                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    if (!renamed)
        ec = std::make_error_code(std::errc::io_error);
#else
    fs::rename(tmp, target, ec);
    const bool renamed = !ec;
#endif
    if (!renamed) {
        std::error_code cleanup;
        fs::remove(tmp, cleanup);
        m_error = "Atomic graph file replace failed: " + ec.message();
        return false;
    }
    m_path = target.generic_string();
    m_original = std::move(text);
    // Only the just-written state is clean. Preserve both directions,
    // including the redo branch if the user saved partway through undo.
    for (auto& state : m_undo)
        state.dirty = true;
    for (auto& state : m_redo)
        state.dirty = true;
    m_dirty = false;
    m_error.clear();
    if (published)
        published(m_path);
    return true;
}

bool StateMachineGraphEditor::AddState(std::string_view name) {
    if (!m_hasDoc || !state_detail::Name(name) || m_doc.State(name) != UINT32_MAX ||
        m_doc.states.size() >= 65534) {
        m_error = "State names must be unique identifiers.";
        return false;
    }
    PushUndo();
    const auto id = uint32_t(m_doc.states.size()) + 1;
    m_doc.states.emplace_back(name);
    // Keep a manually positioned wildcard in place as the state IDs grow.
    auto wildcard = m_canvas.positions.extract(id);
    if (!wildcard.empty()) {
        const auto& p = wildcard.mapped();
        if (p.x != float((id - 1) % 4) * 255.f || p.y != float((id - 1) / 4) * 152.f) {
            wildcard.key() = id + 1;
            m_canvas.positions.insert(std::move(wildcard));
        }
    }
    // Find a free grid cell even when the previous last node was dragged.
    graphui::CanvasPosition next{};
    for (uint32_t i = id - 1;; ++i) {
        next = {float(i % 4) * 255.f, float(i / 4) * 152.f};
        if (std::none_of(
                m_canvas.positions.begin(), m_canvas.positions.end(), [&](const auto& pair) {
                    const auto& p = pair.second;
                    return std::abs(next.x - p.x) < 190 && std::abs(next.y - p.y) < 90;
                }))
            break;
    }
    m_canvas.positions[id] = next;
    m_canvas.selectedNode = int(id);
    m_canvas.selectedLink = -1;
    m_canvas.pendingFrom = -1;
    m_renameTarget = -1;
    m_error.clear();
    return true;
}

bool StateMachineGraphEditor::AddParameter(std::string_view name, std::string_view type) {
    const auto* kind = std::find(std::begin(kParamKinds), std::end(kParamKinds), type);
    if (!m_hasDoc || kind == std::end(kParamKinds) || !state_detail::Name(name) ||
        m_doc.Parameter(name) != UINT32_MAX || m_doc.parameters.size() >= 65535) {
        m_error = "Choose a parameter type and a unique identifier.";
        return false;
    }
    PushUndo();
    m_doc.parameters.push_back(
        {std::string(name), StateParamKind(kind - std::begin(kParamKinds)), 0});
    m_error.clear();
    return true;
}

bool StateMachineGraphEditor::Connect(std::string_view from,
                                      std::string_view to,
                                      std::string_view parameter,
                                      std::string_view compare,
                                      double threshold) {
    StateTransition t;
    t.from = m_doc.State(from);
    t.to = m_doc.State(to);
    t.parameter = m_doc.Parameter(parameter);
    if (!m_hasDoc || (from != "*" && t.from == UINT32_MAX) || t.to == UINT32_MAX ||
        t.parameter == UINT32_MAX) {
        m_error = m_doc.parameters.empty() ? "Create a parameter before connecting two states."
                                           : "Choose existing states and a parameter.";
        return false;
    }
    const auto kind = m_doc.parameters[t.parameter].kind;
    t.compare = DefaultCompare(kind);
    t.threshold = kind == StateParamKind::Bool ? 1 : 0;
    if (!compare.empty()) {
        if (kind == StateParamKind::Trigger ||
            !state_detail::Comparison(std::string(compare), t.compare) ||
            !std::isfinite(threshold) ||
            (kind == StateParamKind::Bool &&
             ((compare != "==" && compare != "!=") || (threshold != 0 && threshold != 1))) ||
            (kind == StateParamKind::Integer && (threshold < INT32_MIN || threshold > INT32_MAX ||
                                                 std::trunc(threshold) != threshold))) {
            m_error = "The condition does not match the parameter type.";
            return false;
        }
        t.threshold = threshold;
    }
    PushUndo();
    m_doc.transitions.push_back(t);
    m_canvas.selectedLink = int(m_doc.transitions.size());
    m_canvas.selectedNode = -1;
    m_error.clear();
    return true;
}

bool StateMachineGraphEditor::Move(std::string_view name, graphui::CanvasPosition dst, bool begin) {
    const auto id = name == "*" ? uint32_t(m_doc.states.size() + 1) : m_doc.State(name) + 1;
    if (!m_hasDoc || !id || !std::isfinite(dst.x) || !std::isfinite(dst.y) ||
        std::abs(dst.x) > 100000 || std::abs(dst.y) > 100000)
        return false;
    const auto current = m_canvas.positions.find(id);
    if (current != m_canvas.positions.end() && current->second.x == dst.x &&
        current->second.y == dst.y)
        return true;
    if (begin || !m_dirty)
        PushUndo();
    m_canvas.positions[id] = dst;
    return true;
}

void StateMachineGraphEditor::RemoveState(uint32_t index) {
    if (index >= m_doc.states.size() || m_doc.states.size() <= 1)
        return;
    PushUndo();
    m_doc.motions.erase(m_doc.states[index]);
    m_takeNames.erase(m_doc.states[index]);
    m_doc.states.erase(m_doc.states.begin() + index);
    if (m_doc.entry == index)
        m_doc.entry = 0;
    else if (m_doc.entry > index)
        --m_doc.entry;
    auto& transitions = m_doc.transitions;
    transitions.erase(std::remove_if(transitions.begin(),
                                     transitions.end(),
                                     [index](const StateTransition& t) {
                                         return t.to == index || t.from == index;
                                     }),
                      transitions.end());
    for (auto& t : transitions) {
        if (t.to > index)
            --t.to;
        if (t.from != UINT32_MAX && t.from > index)
            --t.from;
    }
    // Node IDs are derived from the current state index; keep authored
    // canvas positions aligned with the states after index compaction.
    auto previous = std::move(m_canvas.positions);
    m_canvas.positions.clear();
    for (const auto& [id, pos] : previous) {
        if (id == index + 1)
            continue;
        if (id <= m_doc.states.size() + 1) {
            const uint32_t updated = id > index + 1 ? id - 1 : id;
            m_canvas.positions[updated] = pos;
        }
        // 'any' used to be N+1, now N after deleting a state.
        else if (id == m_doc.states.size() + 2)
            m_canvas.positions[uint32_t(m_doc.states.size() + 1)] = pos;
    }
    m_canvas.selectedNode = -1;
    m_canvas.selectedLink = -1;
    m_canvas.pendingFrom = -1;
}
void StateMachineGraphEditor::RemoveParameter(uint32_t index) {
    if (index >= m_doc.parameters.size())
        return;
    PushUndo();
    m_doc.parameters.erase(m_doc.parameters.begin() + index);
    auto& transitions = m_doc.transitions;
    transitions.erase(
        std::remove_if(transitions.begin(),
                       transitions.end(),
                       [index](const StateTransition& t) { return t.parameter == index; }),
        transitions.end());
    for (auto& t : transitions)
        if (t.parameter > index)
            --t.parameter;
    m_canvas.selectedLink = -1;
}

void StateMachineGraphEditor::DrawParams() {
    if (!ImGui::CollapsingHeader("Parameters", ImGuiTreeNodeFlags_DefaultOpen))
        return;
    for (size_t i = 0; i < m_doc.parameters.size(); ++i) {
        auto& p = m_doc.parameters[i];
        ImGui::PushID(int(i));
        ImGui::Text("%s (%s)", p.name.c_str(), kParamKinds[int(p.kind)]);
        if (p.kind == StateParamKind::Bool) {
            bool current = p.initial != 0;
            if (ImGui::Checkbox("Default", &current)) {
                PushUndo();
                p.initial = current ? 1 : 0;
            }
        } else if (p.kind == StateParamKind::Integer) {
            int current = int(p.initial);
            if (ImGui::InputInt("Default", &current)) {
                PushUndo();
                p.initial = current;
            }
        } else if (p.kind == StateParamKind::Float) {
            double current = p.initial;
            if (ImGui::InputDouble("Default", &current)) {
                if (std::isfinite(current)) {
                    PushUndo();
                    p.initial = current;
                }
            }
        }
        if (ImGui::SmallButton("Remove parameter")) {
            RemoveParameter(uint32_t(i));
            ImGui::PopID();
            break;
        }
        ImGui::Separator();
        ImGui::PopID();
    }
    ImGui::InputText("New parameter", m_newParam.data(), m_newParam.size());
    ImGui::Combo("Type", &m_newParamKind, kParamKinds, 4);
    if (ImGui::Button("Add parameter"))
        AddParameter(m_newParam.data(), kParamKinds[m_newParamKind]);
}

bool StateMachineGraphEditor::SelectTransition(size_t index) {
    if (!m_hasDoc || index >= m_doc.transitions.size())
        return false;
    m_canvas.selectedNode = m_canvas.pendingFrom = -1;
    m_canvas.selectedLink = int(index + 1);
    return true;
}

bool StateMachineGraphEditor::SetPriority(size_t index, size_t destination) {
    auto& order = m_doc.transitions;
    if (!m_hasDoc || index >= order.size() || destination >= order.size())
        return false;
    if (index != destination) {
        PushUndo();
        auto a = order.begin() + index;
        auto b = order.begin() + destination;
        if (index < destination)
            std::rotate(a, a + 1, b + 1);
        else
            std::rotate(b, a, a + 1);
    }
    return SelectTransition(destination);
}

std::string StateMachineGraphEditor::TransitionLabel(size_t index) const {
    if (index >= m_doc.transitions.size())
        return {};
    const auto& t = m_doc.transitions[index];
    const auto& p = m_doc.parameters[t.parameter];
    const auto from = t.from == UINT32_MAX ? "*" : m_doc.states[t.from].c_str();
    auto label =
        std::to_string(index + 1) + "  " + from + " -> " + m_doc.states[t.to] + "  /  " + p.name;
    if (t.compare == StateCompare::Fired)
        return label + " fired";
    char threshold[48];
    auto end = std::to_chars(threshold, threshold + sizeof(threshold), t.threshold).ptr;
    return label + " " + kCompares[int(t.compare)] + " " + std::string(threshold, end);
}

void StateMachineGraphEditor::DrawSelection() {
    if (!m_doc.transitions.empty()) {
        const auto label =
            m_canvas.selectedLink > 0
                ? TransitionLabel(size_t(m_canvas.selectedLink - 1))
                : "Transitions by priority (" + std::to_string(m_doc.transitions.size()) + ")";
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##transitions", label.c_str())) {
            for (size_t i = 0; i < m_doc.transitions.size(); ++i) {
                const bool active = m_canvas.selectedLink == int(i + 1);
                if (ImGui::Selectable(TransitionLabel(i).c_str(), active))
                    SelectTransition(i);
                if (active)
                    ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
    }

    const int selected = m_canvas.selectedNode;
    if (selected > 0 && selected <= int(m_doc.states.size())) {
        const uint32_t index = uint32_t(selected - 1);
        if (m_renameTarget != selected) {
            ToBuffer(m_renameField, m_doc.states[index]);
            m_renameTarget = selected;
        }
        ImGui::SeparatorText("Selected state");
        ImGui::InputText("Name", m_renameField.data(), m_renameField.size());
        if (ImGui::Button("Rename")) {
            const std::string name(m_renameField.data());
            if (!state_detail::Name(name) ||
                (m_doc.State(name) != UINT32_MAX && m_doc.State(name) != index)) {
                m_error = "State names must be unique identifiers.";
            } else if (name != m_doc.states[index]) {
                PushUndo();
                auto motion = m_doc.motions.extract(m_doc.states[index]);
                if (!motion.empty()) {
                    motion.key() = name;
                    m_doc.motions.insert(std::move(motion));
                }
                auto take = m_takeNames.extract(m_doc.states[index]);
                if (!take.empty()) {
                    take.key() = name;
                    m_takeNames.insert(std::move(take));
                }
                m_doc.states[index] = name;
                m_error.clear();
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Make entry") && m_doc.entry != index) {
            PushUndo();
            m_doc.entry = index;
        }
        if (index == m_doc.entry)
            ImGui::TextDisabled("Entry state");
        if (ImGui::Button("Delete state")) {
            if (m_doc.states.size() > 1)
                RemoveState(index);
            else
                m_error = "Cannot delete the last state.";
        }
    } else if (selected > 0) {
        ImGui::SeparatorText("Any state");
        ImGui::TextWrapped("The * node is the wildcard transition source.");
    }
    const int selectedLink = m_canvas.selectedLink;
    if (selectedLink > 0 && size_t(selectedLink) <= m_doc.transitions.size()) {
        const size_t idx = size_t(selectedLink - 1);
        ImGui::SeparatorText("Selected transition");
        auto& t = m_doc.transitions[idx];
        const char* from = t.from == UINT32_MAX ? "*" : m_doc.states[t.from].c_str();
        ImGui::Text("%s -> %s", from, m_doc.states[t.to].c_str());
        if (!m_doc.parameters.empty()) {
            if (ImGui::BeginCombo("Parameter", m_doc.parameters[t.parameter].name.c_str())) {
                for (uint32_t i = 0; i < m_doc.parameters.size(); ++i) {
                    const bool selectedParam = i == t.parameter;
                    if (ImGui::Selectable(m_doc.parameters[i].name.c_str(), selectedParam)) {
                        PushUndo();
                        t.parameter = i;
                        t.compare = DefaultCompare(m_doc.parameters[i].kind);
                        t.threshold = m_doc.parameters[i].kind == StateParamKind::Bool ? 1 : 0;
                    }
                }
                ImGui::EndCombo();
            }
            const StateParamKind kind = m_doc.parameters[t.parameter].kind;
            if (kind == StateParamKind::Trigger)
                ImGui::TextDisabled("Fires when trigger is set.");
            else {
                const bool isBool = kind == StateParamKind::Bool;
                int comp = int(t.compare);
                if (isBool) {
                    const char* choices[] = {"==", "!="};
                    if (ImGui::Combo("Compare", &comp, choices, 2)) {
                        PushUndo();
                        t.compare = StateCompare(comp);
                    }
                } else if (ImGui::Combo("Compare", &comp, kCompares, 6)) {
                    PushUndo();
                    t.compare = StateCompare(comp);
                }
                if (isBool) {
                    bool value = t.threshold != 0;
                    if (ImGui::Checkbox("Value", &value)) {
                        PushUndo();
                        t.threshold = value ? 1 : 0;
                    }
                } else if (kind == StateParamKind::Integer) {
                    int value = int(t.threshold);
                    if (ImGui::InputInt("Value", &value)) {
                        PushUndo();
                        t.threshold = value;
                    }
                } else {
                    double value = t.threshold;
                    if (ImGui::InputDouble("Value", &value) && std::isfinite(value)) {
                        PushUndo();
                        t.threshold = value;
                    }
                }
            }
        }
        ImGui::BeginDisabled(idx == 0);
        if (ImGui::Button("Priority up"))
            SetPriority(idx, idx - 1);
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(idx + 1 == m_doc.transitions.size());
        if (ImGui::Button("Priority down"))
            SetPriority(idx, idx + 1);
        ImGui::EndDisabled();
        if (ImGui::Button("Delete transition")) {
            PushUndo();
            m_doc.transitions.erase(m_doc.transitions.begin() + idx);
            m_canvas.selectedLink = -1;
        }
        ImGui::TextDisabled("Transition order is evaluation priority.");
    }
}

void StateMachineGraphEditor::DrawBody(smvk::cache::AssetDatabase* registry,
                                       const std::string& asset,
                                       int clip) {
    m_focused = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);
    if (m_focused && !ImGui::GetIO().WantTextInput && ImGui::GetIO().KeyCtrl) {
        if (ImGui::IsKeyPressed(ImGuiKey_S, false))
            Save();
        if (ImGui::IsKeyPressed(ImGuiKey_Z, false)) {
            if (ImGui::GetIO().KeyShift)
                Redo();
            else
                Undo();
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Y, false))
            Redo();
    }
    if (ImGui::Button("New"))
        New();
    ImGui::SameLine();
    if (ImGui::Button("Reload") && !m_path.empty())
        Open(m_path);
    ImGui::SameLine();
    if (ui::SaveChanges(m_dirty, "Save", true))
        Save();
    ImGui::SameLine();
    if (ImGui::Button("Undo"))
        Undo();
    ImGui::SameLine();
    if (ImGui::Button("Redo"))
        Redo();
    if (m_dirty) {
        ImGui::SameLine();
        ImGui::TextColored(ui::changeColors.pending, "Pending");
        ImGui::SameLine();
        if (ImGui::SmallButton("Discard & new"))
            New(true);
        ImGui::SameLine();
        if (ImGui::SmallButton("Discard & reload") && !m_path.empty())
            Open(m_path, true);
    }
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputText("##graph_path", m_pathField.data(), m_pathField.size());
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Source path for Save / Save As (.statemachine)");
    if (!m_error.empty()) {
        ImGui::TextColored(ImVec4(1.0f, .45f, .4f, 1.0f), "%s", m_error.c_str());
    }
    if (!m_hasDoc) {
        ImGui::TextWrapped("Select a .statemachine file in Assets and "
                           "click Edit graph, or press New to create one.");
        return;
    }
    ImGui::Separator();
    tour::Document topology = StateMachineTopology(m_doc);
    // Keep a wildcard source on screen even before the first wildcard
    // transition. The runtime's structural projection includes it only
    // when authored; the editor also needs to OFFER creating one.
    const uint32_t anyId = uint32_t(m_doc.states.size() + 1);
    if (!topology.nodes.contains(anyId)) {
        tour::Node n;
        n.id = anyId;
        n.type = "any";
        n.ports.push_back({"out", "flow", tour::PortDirection::Output});
        topology.nodes.emplace(anyId, std::move(n));
    }
    const float side = std::min(390.0f, std::max(240.0f, ImGui::GetContentRegionAvail().x * .38f));
    const auto event = graphui::DrawCanvas(topology,
                                           m_canvas,
                                           "##state_canvas",
                                           ImVec2(-side - 8.0f, -1.0f),
                                           m_player ? m_player->Current() + 1u : UINT32_MAX);
    const auto nodeName = [&](uint32_t id) -> std::string_view {
        if (id == anyId)
            return "*";
        return id && id <= m_doc.states.size() ? std::string_view(m_doc.states[id - 1]) : "";
    };
    if (event.hoveredLink > 0)
        ImGui::SetTooltip("%s", TransitionLabel(size_t(event.hoveredLink - 1)).c_str());
    if (event.moveNode != UINT32_MAX)
        Move(nodeName(event.moveNode), event.destination, event.beginMove);
    if (event.connect)
        Connect(nodeName(event.from),
                nodeName(event.to),
                m_doc.parameters.empty() ? "" : m_doc.parameters.front().name);
    ImGui::SameLine();
    ImGui::BeginChild("##state_sidebar", ImVec2(-1, -1), true);
    ImGui::TextDisabled("Drag nodes, MMB pan, wheel zoom.");
    ImGui::TextDisabled("Click out pin, then an in pin to connect.");
    ImGui::InputText("State name", m_newState.data(), m_newState.size());
    if (ImGui::Button("Add state"))
        AddState(m_newState.data());
    DrawSelection();
    if (registry)
        DrawPreview(*registry, asset, clip);
    ImGui::Separator();
    DrawParams();
    ImGui::EndChild();
    if (m_focused && !ImGui::IsAnyItemActive() &&
        (ImGui::IsKeyPressed(ImGuiKey_Delete) || ImGui::IsKeyPressed(ImGuiKey_Backspace))) {
        if (m_canvas.selectedLink > 0 &&
            size_t(m_canvas.selectedLink) <= m_doc.transitions.size()) {
            PushUndo();
            m_doc.transitions.erase(m_doc.transitions.begin() + (m_canvas.selectedLink - 1));
            m_canvas.selectedLink = -1;
        } else if (m_canvas.selectedNode > 0 && m_canvas.selectedNode <= int(m_doc.states.size())) {
            RemoveState(uint32_t(m_canvas.selectedNode - 1));
        }
    }
}

} // namespace editor
