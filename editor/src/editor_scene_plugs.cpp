// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"
#include "editor_scene_graph_layout.h"

namespace editor {
bool EditorApp::ConnectScenePlugs(const tour::plugs::Connection& link) {
    using namespace tour::plugs;
    Value value;
    if (!m_world || !Read(m_world->m_hierarchy, link.source.node, link.source.plug, value) ||
        !Read(m_world->m_hierarchy, link.destination.node, link.destination.plug, value)) {
        Log("connectAttr: source/destination component is not present");
        return false;
    }
    auto next = m_plugGraph;
    if (!next.Connect(link)) {
        Log("connectAttr: type mismatch or cycle");
        return false;
    }
    m_plugGraph = std::move(next);
    m_plugGraph.Evaluate(m_world->m_hierarchy);
    m_plugCanvas.selectedLink = -1;
    AutosaveTour();
    return true;
}

void EditorApp::DrawPlugGraph() {
    using namespace tour::plugs;
    ImGui::SetNextWindowSize({1100, 680}, ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Scene plug graph", &m_showPlugGraph)) {
        ImGui::End();
        return;
    }
    m_imguiFocusInPlacementGraph |= ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    if (!m_world) {
        ImGui::TextDisabled("Open a scene to connect its attributes.");
        ImGui::End();
        return;
    }
    auto& canvas = m_plugCanvas;
    const auto& scene = m_world->m_hierarchy;
    const auto& edges = m_plugGraph.Connections();
    std::set<uint32_t> ids;
    for (auto& edge : edges) {
        ids.insert(edge.source.node);
        ids.insert(edge.destination.node);
    }
    const auto add = [&](uint32_t node) {
        if (node >= scene.hierarchy.size())
            return;
        const size_t index = canvas.positions.size();
        canvas.positions.try_emplace(
            node + 1, graphui::CanvasPosition{float(index % 3) * 490, float(index / 3) * 460});
        canvas.hidden.erase(node + 1);
    };
    if (ImGui::Button("Add selection")) {
        for (auto node : m_selection)
            add(node);
        add(m_selected);
        canvas.fit = true;
        AutosaveTour();
    }
    ImGui::SameLine();
    if (canvas.selectedNode > 0 && !ids.contains(uint32_t(canvas.selectedNode - 1))) {
        if (ImGui::Button("Remove from graph")) {
            canvas.positions.erase(canvas.selectedNode);
            canvas.Select();
            AutosaveTour();
        }
    } else if (canvas.selectedLink > 0 && size_t(canvas.selectedLink) <= edges.size()) {
        if (ImGui::Button("Disconnect")) {
            const auto destination = edges[canvas.selectedLink - 1].destination;
            m_plugGraph.Disconnect(destination);
            canvas.Select();
            AutosaveTour();
        }
    } else
        ImGui::TextDisabled("Add Outliner nodes to wire their available attributes.");
    for (auto node : ids)
        if (!canvas.positions.contains(node + 1))
            add(node);
    tour::Document doc;
    for (auto& [key, p] : canvas.positions) {
        const auto node = key - 1;
        if (node >= scene.hierarchy.size())
            continue;
        auto& n = doc.nodes[key];
        n.id = key;
        n.type = tour::getNodeName(scene, int(node));
        if (n.type.empty())
            n.type = "Node " + std::to_string(node);
        for (auto& d : kDescriptors) {
            Value value;
            if (!Read(scene, node, std::string(d.path), value))
                continue;
            const auto type = d.kind == Kind::Number    ? "float"
                              : d.kind == Kind::Boolean ? "bool"
                                                        : "string";
            n.ports.push_back({std::string(d.path), type, tour::PortDirection::Input});
            n.ports.push_back({std::string(d.path), type, tour::PortDirection::Output});
        }
    }
    uint32_t index = 0;
    for (auto& e : edges) {
        ++index;
        doc.links[index] = {
            index, e.source.node + 1, e.destination.node + 1, e.source.plug, e.destination.plug};
    }
    const auto event = graphui::DrawCanvas(doc, canvas, "##scene-plugs", {-1, -1});
    if (graphui::FinishLayoutEdit(event, canvas))
        AutosaveTour();
    // Scene IDs start at zero. Canvas IDs start at one. Validation must run
    // on actual plug endpoints, as a scene node may feed another of its plugs.
    if (event.connect)
        ConnectScenePlugs({{event.from - 1, event.output}, {event.to - 1, event.input}});
    ImGui::End();
}
} // namespace editor
