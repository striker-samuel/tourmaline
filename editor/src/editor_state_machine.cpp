// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_state_machine.h"
#include "editor_controls.h"
#include <Engine/Asset/state_machine_writer.h>
#include <algorithm>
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
    if (m_undo.size() == 80)
        m_undo.erase(m_undo.begin());
    m_undo.push_back({m_doc, m_canvas});
    m_redo.clear();
    m_dirty = true;
}
void StateMachineGraphEditor::Undo() {
    if (m_undo.empty())
        return;
    m_redo.push_back({m_doc, m_canvas});
    auto state = std::move(m_undo.back());
    m_undo.pop_back();
    m_doc = std::move(state.doc);
    m_canvas = std::move(state.canvas);
    m_canvas.ClearGestures();
    m_renameTarget = -1;
    m_dirty = true;
}
void StateMachineGraphEditor::Redo() {
    if (m_redo.empty())
        return;
    m_undo.push_back({m_doc, m_canvas});
    auto state = std::move(m_redo.back());
    m_redo.pop_back();
    m_doc = std::move(state.doc);
    m_canvas = std::move(state.canvas);
    m_canvas.ClearGestures();
    m_renameTarget = -1;
    m_dirty = true;
}
void StateMachineGraphEditor::ResetHistory() {
    m_undo.clear();
    m_redo.clear();
    m_canvas.selectedNode = -1;
    m_canvas.selectedLink = -1;
    m_canvas.pendingFrom = -1;
    m_renameTarget = -1;
}

bool StateMachineGraphEditor::Open(const std::string& file, bool discard) {
    show = true;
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
    std::istringstream source(text);
    source.imbue(std::locale::classic());
    std::string line;
    while (std::getline(source, line)) {
        if (line.starts_with("# editor-boxes ")) {
            try {
                canvas.annotations = ReadAnnotations(nlohmann::json::parse(line.substr(15)));
            } catch (const std::exception&) {
                m_error = "Invalid state machine annotations.";
                return false;
            }
            continue;
        }
        std::istringstream fields(line);
        fields.imbue(std::locale::classic());
        std::string marker, key, name;
        float x = 0, y = 0;
        if (!(fields >> marker >> key >> name >> x >> y) || marker != "#" || key != "editor-pos" ||
            !std::isfinite(x) || !std::isfinite(y) || std::abs(x) > 100000 || std::abs(y) > 100000)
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
    canvas.fit = true;
    m_canvas = std::move(canvas);
    m_path = file;
    ToBuffer(m_pathField, file);
    m_hasDoc = true;
    m_dirty = false;
    m_error.clear();
    ResetHistory();
    return true;
}

void StateMachineGraphEditor::New(bool discard) {
    show = true;
    if (m_dirty && !discard && m_hasDoc) {
        m_error = "Unsaved changes: save or discard before creating a new graph.";
        return;
    }
    m_doc = StateMachineAsset{};
    m_doc.states.push_back("idle");
    m_doc.entry = 0;
    m_canvas = graphui::CanvasState{};
    m_path.clear();
    m_pathField.fill('\0');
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
    if (!m_canvas.annotations.empty())
        positions << "# editor-boxes " << nlohmann::json(m_canvas.annotations).dump() << "\n";
    text += positions.str();
    if (text.size() > 1024 * 1024) {
        m_error = "State machine including layout exceeds 1 MiB.";
        return false;
    }
    StateMachineAsset check;
    std::string reason;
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
    m_path = target.string();
    m_dirty = false;
    m_error.clear();
    ResetHistory();
    return true;
}

void StateMachineGraphEditor::RemoveState(uint32_t index) {
    if (index >= m_doc.states.size() || m_doc.states.size() <= 1)
        return;
    PushUndo();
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
    m_canvas.ResetIds();
    m_renameTarget = -1;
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
    if (!controls::Fold("Parameters", true))
        return;
    for (size_t i = 0; i < m_doc.parameters.size(); ++i) {
        auto& p = m_doc.parameters[i];
        controls::Push(int(i));
        controls::Note("%s (%s)", p.name.c_str(), kParamKinds[int(p.kind)]);
        if (p.kind == StateParamKind::Bool) {
            bool current = p.initial != 0;
            if (controls::Check("Default", &current)) {
                PushUndo();
                p.initial = current ? 1 : 0;
            }
        } else if (p.kind == StateParamKind::Integer) {
            int current = int(p.initial);
            if (controls::Integer("Default", &current)) {
                PushUndo();
                p.initial = current;
            }
        } else if (p.kind == StateParamKind::Float) {
            double current = p.initial;
            if (controls::Real("Default", &current)) {
                if (std::isfinite(current)) {
                    PushUndo();
                    p.initial = current;
                }
            }
        }
        if (controls::Button("Remove parameter")) {
            RemoveParameter(uint32_t(i));
            controls::Pop();
            break;
        }
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::Separator();
#endif
        controls::Pop();
    }
    controls::Edit("New parameter", m_newParam.data(), m_newParam.size());
    controls::Choice("Type", &m_newParamKind, kParamKinds, 4);
    if (controls::Button("Add parameter")) {
        const std::string name(m_newParam.data());
        if (!state_detail::Name(name) || m_doc.Parameter(name) != UINT32_MAX) {
            m_error = "Parameter names must be unique identifiers.";
        } else {
            PushUndo();
            m_doc.parameters.push_back({name, StateParamKind(m_newParamKind), 0});
            m_error.clear();
        }
    }
}

void StateMachineGraphEditor::DrawSelection() {
    const int selected = m_canvas.selectedNode;
    if (selected > 0 && selected <= int(m_doc.states.size())) {
        const uint32_t index = uint32_t(selected - 1);
        if (m_renameTarget != selected) {
            ToBuffer(m_renameField, m_doc.states[index]);
            m_renameTarget = selected;
        }
        controls::Heading("Selected state");
        controls::Edit("Name", m_renameField.data(), m_renameField.size());
        if (controls::Button("Rename")) {
            const std::string name(m_renameField.data());
            if (!state_detail::Name(name) ||
                (m_doc.State(name) != UINT32_MAX && m_doc.State(name) != index)) {
                m_error = "State names must be unique identifiers.";
            } else {
                PushUndo();
                m_doc.states[index] = name;
                m_error.clear();
            }
        }
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SameLine();
#endif
        if (controls::Button("Make entry")) {
            PushUndo();
            m_doc.entry = index;
        }
        if (index == m_doc.entry)
            controls::Note("Entry state");
        if (controls::Button("Delete state")) {
            if (m_doc.states.size() > 1)
                RemoveState(index);
            else
                m_error = "Cannot delete the last state.";
        }
    } else if (selected > 0) {
        controls::Heading("Any state");
        controls::Note("The * node is the wildcard transition source.");
    }
    const int selectedLink = m_canvas.selectedLink;
    if (selectedLink > 0 && size_t(selectedLink) <= m_doc.transitions.size()) {
        const size_t idx = size_t(selectedLink - 1);
        controls::Heading("Selected transition");
        auto& t = m_doc.transitions[idx];
        const char* from = t.from == UINT32_MAX ? "*" : m_doc.states[t.from].c_str();
        controls::Note("%s -> %s", from, m_doc.states[t.to].c_str());
        if (!m_doc.parameters.empty()) {
            if (controls::Menu("Parameter", m_doc.parameters[t.parameter].name.c_str())) {
                for (uint32_t i = 0; i < m_doc.parameters.size(); ++i) {
                    const bool selectedParam = i == t.parameter;
                    if (controls::MenuItem(m_doc.parameters[i].name.c_str(), selectedParam)) {
                        PushUndo();
                        t.parameter = i;
                        t.compare = DefaultCompare(m_doc.parameters[i].kind);
                        t.threshold = m_doc.parameters[i].kind == StateParamKind::Bool ? 1 : 0;
                    }
                }
                controls::EndMenu();
            }
            const StateParamKind kind = m_doc.parameters[t.parameter].kind;
            if (kind == StateParamKind::Trigger)
                controls::Note("Fires when trigger is set.");
            else {
                const bool isBool = kind == StateParamKind::Bool;
                int comp = int(t.compare);
                if (isBool) {
                    const char* choices[] = {"==", "!="};
                    if (controls::Choice("Compare", &comp, choices, 2)) {
                        PushUndo();
                        t.compare = StateCompare(comp);
                    }
                } else if (controls::Choice("Compare", &comp, kCompares, 6)) {
                    PushUndo();
                    t.compare = StateCompare(comp);
                }
                if (isBool) {
                    bool value = t.threshold != 0;
                    if (controls::Check("Value", &value)) {
                        PushUndo();
                        t.threshold = value ? 1 : 0;
                    }
                } else if (kind == StateParamKind::Integer) {
                    int value = int(t.threshold);
                    if (controls::Integer("Value", &value)) {
                        PushUndo();
                        t.threshold = value;
                    }
                } else {
                    double value = t.threshold;
                    if (controls::Real("Value", &value) && std::isfinite(value)) {
                        PushUndo();
                        t.threshold = value;
                    }
                }
            }
        }
        if (controls::Button("Priority up") && idx > 0) {
            PushUndo();
            std::swap(m_doc.transitions[idx], m_doc.transitions[idx - 1]);
            m_canvas.selectedLink = int(idx);
        }
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SameLine();
#endif
        if (controls::Button("Priority down") && idx + 1 < m_doc.transitions.size()) {
            PushUndo();
            std::swap(m_doc.transitions[idx], m_doc.transitions[idx + 1]);
            m_canvas.selectedLink = int(idx + 2);
        }
        if (controls::Button("Delete transition")) {
            PushUndo();
            m_doc.transitions.erase(m_doc.transitions.begin() + idx);
            m_canvas.selectedLink = -1;
        }
        controls::Note("Transition order is evaluation priority.");
    }
}

void StateMachineGraphEditor::Draw() {
    if (!show) {
        m_focused = false;
        return;
    }
    if (!controls::Start("State Machine Graph", &show, 1180, 760, 354)) {
        return;
    }
    m_focused = controls::Focused();
    if (controls::Button("New"))
        New();
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SameLine();
#endif
    if (controls::Button("Reload") && !m_path.empty())
        Open(m_path);
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SameLine();
#endif
    if (controls::Button("Save", 'S'))
        Save();
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SameLine();
#endif
    if (controls::Button("Undo", 'Z'))
        Undo();
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SameLine();
#endif
    if (controls::Button("Redo", 'Y'))
        Redo();
    if (m_dirty) {
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SameLine();
#endif
        controls::Note("Unsaved");
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SameLine();
#endif
        if (controls::Button("Discard & new"))
            New(true);
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SameLine();
#endif
        if (controls::Button("Discard & reload") && !m_path.empty())
            Open(m_path, true);
    }
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SetNextItemWidth(-1.0f);
#endif
    controls::Edit("Source##graph_path", m_pathField.data(), m_pathField.size());
    controls::Hint("Source path for Save / Save As (.statemachine)");
    if (!m_error.empty()) {
        controls::Note("%s", m_error.c_str());
    }
    if (!m_hasDoc) {
        controls::Note("Select a .statemachine file in Assets and "
                       "click Edit graph, or press New to create one.");
        controls::End();
        return;
    }
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::Separator();
#endif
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
    for (const auto& [id, node] : topology.nodes) {
        m_canvas.roles[id] = id == anyId             ? graphui::Role::Wildcard
                             : id == m_doc.entry + 1 ? graphui::Role::Entry
                                                     : graphui::Role::State;
        m_canvas.captions[id] = id == anyId             ? "Any state"
                                : id == m_doc.entry + 1 ? node.type + "  (entry)"
                                                        : node.type;
    }
#ifdef EDITOR_NATIVE_TOOLS
    const float side = 354.f;
#else
    const float side = std::min(390.0f, std::max(240.0f, ImGui::GetContentRegionAvail().x * .38f));
#endif
    const auto event = graphui::DrawCanvas(
        topology, m_canvas, "##state_canvas", {-side - 8, -1}, [&] { PushUndo(); });
    if (event.moved)
        m_dirty = true;
    if (event.connect) {
        if (m_doc.parameters.empty()) {
            m_error = "Create a parameter before connecting two states.";
        } else if (event.to >= 1 && event.to <= m_doc.states.size() && event.from >= 1 &&
                   event.from <= m_doc.states.size() + 1) {
            PushUndo();
            StateTransition t;
            t.from = event.from == m_doc.states.size() + 1 ? UINT32_MAX : event.from - 1;
            t.to = event.to - 1;
            t.parameter = 0;
            t.compare = DefaultCompare(m_doc.parameters[0].kind);
            t.threshold = m_doc.parameters[0].kind == StateParamKind::Bool ? 1 : 0;
            m_doc.transitions.push_back(t);
            m_canvas.Select();
            m_canvas.selectedLink = int(m_doc.transitions.size());
            m_error.clear();
        }
    }
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SameLine();
#endif
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::BeginChild("##state_sidebar", ImVec2(-1, -1), true);
#endif
    controls::Note("Drag nodes, MMB pan, wheel zoom.");
    controls::Note("Click out pin, then an in pin to connect.");
    controls::Edit("State name", m_newState.data(), m_newState.size());
    if (controls::Button("Add state")) {
        const std::string name(m_newState.data());
        if (!state_detail::Name(name) || m_doc.State(name) != UINT32_MAX ||
            m_doc.states.size() >= 65534) {
            m_error = "State names must be unique identifiers.";
        } else {
            PushUndo();
            m_doc.states.push_back(name);
            // The wildcard always occupies the slot after the last state.
            if (auto wildcard = m_canvas.positions.extract(anyId); !wildcard.empty()) {
                wildcard.key() = anyId + 1;
                m_canvas.positions.insert(std::move(wildcard));
            }
            m_canvas.ResetIds();
            m_renameTarget = -1;
            m_canvas.Select(int(anyId));
            float y = 0;
            for (const auto& [id, p] : m_canvas.positions)
                y = std::max(y, p.y + 112);
            m_canvas.positions[anyId] = {0, y};
            m_canvas.fit = true;
            m_error.clear();
        }
    }
    DrawSelection();
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::Separator();
#endif
    DrawParams();
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::EndChild();
#endif
    m_focused = controls::Focused();
    if (m_focused && controls::RemovePressed()) {
        if (m_canvas.selectedLink > 0 &&
            size_t(m_canvas.selectedLink) <= m_doc.transitions.size()) {
            PushUndo();
            m_doc.transitions.erase(m_doc.transitions.begin() + (m_canvas.selectedLink - 1));
            m_canvas.selectedLink = -1;
        } else if (m_canvas.selectedNode > 0 && m_canvas.selectedNode <= int(m_doc.states.size())) {
            RemoveState(uint32_t(m_canvas.selectedNode - 1));
        }
    }
    controls::End();
}

} // namespace editor
