// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Legacy surface-stroke serialization is retained for existing PointCloud
// placement graphs. New brush input only targets heightfields and the
// screen-depth scatter mask.
#include "editor_app.h"

#include <map>
#include <sstream>

namespace editor {

void EditorApp::UpdateParticleSourcePreview() {
    if (!m_wysiwyg || !m_wysiwygValid || !m_world)
        return;
    using namespace tour::particles;
    auto provider = [this](const std::string& type,
                           int selector,
                           std::vector<Point>& points,
                           std::string& error) -> bool {
        if (type == kPainted) {
            if (m_surfaceStrokes.empty())
                return true;
            smvk::placement::PlacementPointCloudData cloud;
            if (!BuildPlacementPointCloud(selector, cloud, error))
                return false;
            for (const auto& p : cloud.positions)
                points.push_back({p});
            return true;
        }
        if (type == kHeightfield) {
            const smvk::placement::HeightfieldData* field = nullptr;
            uint32_t selectedGroup = UINT32_MAX;
            for (const auto& [id, group] : m_terrainGroups) {
                if (group.deleted || !group.data.heights.valid() ||
                    (selector >= 0 && uint32_t(selector) != id))
                    continue;
                if (id < selectedGroup) {
                    selectedGroup = id;
                    field = &group.data.heights;
                }
            }
            if (!field) {
                error = "Heightfield source requires a live terrain group";
                return false;
            }
            for (int z = 0; z < 4; ++z)
                for (int x = 0; x < 4; ++x) {
                    const float wx = field->origin.x + field->spacing.x * float(field->width - 1) *
                                                           (float(x) + 0.5f) / 4.0f;
                    const float wz = field->origin.z + field->spacing.y * float(field->height - 1) *
                                                           (float(z) + 0.5f) / 4.0f;
                    points.push_back({glm::vec3(wx, field->sampleHeight(wx, wz) + 0.35f, wz)});
                }
            return true;
        }
        if (type == kPlacement) {
            const auto& preview = m_placement.preview;
            if (!preview.ok || preview.dirty) {
                error = "Placement source needs an up-to-date PlacementGraph preview";
                return false;
            }
            for (const auto& candidate : preview.accepted)
                points.push_back({candidate.p});
            return true;
        }
        error = "Unregistered particle source: " + type;
        return false;
    };
    const auto evaluated = Evaluate(m_particleSourceGraph, provider, 11);
    m_particleSourceError = evaluated.ok ? evaluated.warning : evaluated.error;
    m_wysiwyg->SetExternalParticleEmitters(evaluated.ok ? evaluated.emitters
                                                        : std::vector<smvk::ParticleEmitterGpu>{});
    m_wysiwyg->SetExternalMeshParticleEmitters(
        evaluated.ok ? evaluated.meshEmitters : std::vector<smvk::MeshParticleEmitterGpu>{});
}

void EditorApp::DrawParticleSourcePanel() {
    ImGui::SetNextWindowSize(ImVec2(390.0f, 520.0f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Particle Sources", &m_showParticleSourcePanel)) {
        ImGui::End();
        return;
    }

    ImGui::TextDisabled("Typed points → filters → emitter. Saved with the current scene.");
    if (ImGui::Button("Painted points")) {
        const uint32_t id = m_particleSourceGraph.AddSource(tour::particles::kPainted);
        m_particleSourceGraph.Connect(id, 2);
        m_particleSourceSelected = id;
        AutosaveTour();
    }
    ImGui::SameLine();
    if (ImGui::Button("Terrain points")) {
        const uint32_t id = m_particleSourceGraph.AddSource(tour::particles::kHeightfield);
        m_particleSourceGraph.Connect(id, 2);
        m_particleSourceSelected = id;
        AutosaveTour();
    }
    ImGui::SameLine();
    if (ImGui::Button("Placement points")) {
        const uint32_t id = m_particleSourceGraph.AddSource(tour::particles::kPlacement);
        m_particleSourceGraph.Connect(id, 2);
        m_particleSourceSelected = id;
        AutosaveTour();
    }

    ImGui::SeparatorText("Graph");
    for (const auto& [id, node] : m_particleSourceGraph.topology.nodes) {
        const std::string label = std::to_string(id) + ": " + node.type;
        if (ImGui::Selectable(label.c_str(), m_particleSourceSelected == id))
            m_particleSourceSelected = id;
    }

    const auto selected = m_particleSourceGraph.attrs.find(m_particleSourceSelected);
    if (selected != m_particleSourceGraph.attrs.end()) {
        auto& attrs = selected->second;
        const std::string& type = m_particleSourceGraph.topology.nodes.at(selected->first).type;
        bool edited = false;
        ImGui::SeparatorText("Inspector");
        if (type == tour::particles::kPainted || type == tour::particles::kHeightfield ||
            type == tour::particles::kPlacement) {
            edited |= ImGui::InputInt("Source selector (-1 = all)", &attrs.selector);
            if (ImGui::Button("Insert height filter")) {
                const uint32_t source = m_particleSourceSelected;
                const uint32_t filter = m_particleSourceGraph.AddFilter();
                for (auto link = m_particleSourceGraph.topology.links.begin();
                     link != m_particleSourceGraph.topology.links.end();) {
                    if (link->second.from == source && link->second.to == 2)
                        link = m_particleSourceGraph.topology.links.erase(link);
                    else
                        ++link;
                }
                m_particleSourceGraph.Connect(source, filter, "points");
                m_particleSourceGraph.Connect(filter, 2);
                m_particleSourceSelected = filter;
                edited = true;
            }
        } else if (type == tour::particles::kHeightFilter) {
            edited |= ImGui::DragFloat("Minimum world Y", &attrs.minY, 0.1f);
            edited |= ImGui::DragFloat("Maximum world Y", &attrs.maxY, 0.1f);
        } else if (type == tour::particles::kEmitter) {
            int renderMode = int(attrs.renderMode);
            if (ImGui::Combo("Particle render type", &renderMode, "Billboard\0Mesh instances\0")) {
                attrs.renderMode = uint32_t(renderMode);
                edited = true;
            }
            if (attrs.renderMode == tour::particles::kMeshRender) {
                int meshBin = int(attrs.meshId);
                if (ImGui::SliderInt(
                        "Mesh prototype bin", &meshBin, 0, int(smvk::kMeshParticlesMaxBins) - 1)) {
                    attrs.meshId = uint32_t(meshBin);
                    edited = true;
                }
                ImGui::TextDisabled("Uses prototypes registered by GPU Placement.");
            }
            edited |= ImGui::DragFloat("Total spawn rate (/s)", &attrs.rate, 0.1f, 0.0f, 500.0f);
            edited |= ImGui::DragFloat("Start size (m)", &attrs.sizeStart, 0.01f, 0.001f, 5.0f);
            edited |= ImGui::DragFloat("End size (m)", &attrs.sizeEnd, 0.01f, 0.001f, 8.0f);
            edited |= ImGui::DragFloat("Lifetime (s)", &attrs.lifetime, 0.1f, 0.1f, 20.0f);
            edited |= ImGui::DragFloat("Wind speed", &attrs.speed, 0.01f, 0.0f, 10.0f);
            edited |= ImGui::ColorEdit3("Dust tint", &attrs.color.x);
        }
        if (edited)
            AutosaveTour();
        if (m_particleSourceSelected > 2 && ImGui::Button("Remove selected node")) {
            m_particleSourceGraph.Remove(m_particleSourceSelected);
            m_particleSourceSelected = 1;
            AutosaveTour();
        }
    }

    ImGui::SeparatorText("Connections");
    for (const auto& [id, link] : m_particleSourceGraph.topology.links) {
        (void)id;
        ImGui::TextDisabled(
            "#%u.%s → #%u.%s", link.from, link.output.c_str(), link.to, link.input.c_str());
    }
    if (!m_particleSourceError.empty())
        ImGui::TextWrapped("Preview: %s", m_particleSourceError.c_str());
    ImGui::TextDisabled("Scatter placement supplies candidates to this graph.");
    ImGui::End();
}

void EditorApp::SaveSurfaceBrushToDoc(smvk::tour::Doc& doc) const {
    for (const auto& [id, node] : m_particleSourceGraph.topology.nodes) {
        const auto& a = m_particleSourceGraph.attrs.at(id);
        doc.editorSettings.emplace_back("particle.source.node." + std::to_string(id),
                                        tour::particles::SerializeAttributes(node.type, a));
    }
    for (const auto& [id, link] : m_particleSourceGraph.topology.links) {
        doc.editorSettings.emplace_back("particle.source.link." + std::to_string(id),
                                        std::to_string(link.from) + " " + link.output + " " +
                                            std::to_string(link.to) + " " + link.input);
    }
    for (size_t i = 0; i < m_surfaceStrokes.size(); ++i) {
        const auto& stroke = m_surfaceStrokes[i];
        if (stroke.points.empty() || stroke.parentUuid.empty())
            continue;
        const std::string base = "surface.stroke." + std::to_string(i);
        doc.editorSettings.emplace_back(base + ".meta", surface::SerializeMeta(stroke));
        for (size_t j = 0; j < stroke.points.size(); ++j)
            doc.editorSettings.emplace_back(base + ".point." + std::to_string(j),
                                            surface::SerializePoint(stroke.points[j]));
    }
}

void EditorApp::LoadSurfaceBrushFromDoc(const smvk::tour::Doc& doc) {
    m_surfaceStrokes.clear();
    m_particleSourceGraph = tour::particles::Graph::Default();
    m_particleSourceSelected = 1;
    tour::particles::Graph loaded;
    bool foundGraph = false;
    for (const auto& [key, value] : doc.editorSettings) {
        const std::string nodePrefix = "particle.source.node.";
        const std::string linkPrefix = "particle.source.link.";
        try {
            if (key.rfind(nodePrefix, 0) == 0) {
                const uint32_t id = uint32_t(std::stoul(key.substr(nodePrefix.size())));
                std::string type;
                tour::particles::Attributes attributes;
                if (!id || !tour::particles::ParseAttributes(value, type, attributes))
                    continue;
                loaded.topology.nodes[id] = tour::particles::Graph::MakeNode(id, type);
                loaded.attrs[id] = attributes;
                foundGraph = true;
            } else if (key.rfind(linkPrefix, 0) == 0) {
                const uint32_t id = uint32_t(std::stoul(key.substr(linkPrefix.size())));
                std::istringstream input(value);
                tour::graph::Link link{};
                std::string extra;
                if (!id || !(input >> link.from >> link.output >> link.to >> link.input) ||
                    (input >> extra))
                    continue;
                link.id = id;
                loaded.topology.links[id] = link;
            }
        } catch (...) {
            continue;
        }
    }
    if (foundGraph && tour::graph::Validate(loaded.topology).ok) {
        bool complete = true;
        for (const auto& [id, node] : loaded.topology.nodes) {
            (void)node;
            complete &= loaded.attrs.contains(id);
        }
        if (complete)
            m_particleSourceGraph = std::move(loaded);
    }

    std::map<size_t, surface::Stroke> strokes;
    std::map<size_t, std::map<size_t, glm::vec3>> samples;
    constexpr char prefix[] = "surface.stroke.";
    for (const auto& [key, value] : doc.editorSettings) {
        if (key.rfind(prefix, 0) != 0)
            continue;
        const std::string suffix = key.substr(sizeof(prefix) - 1);
        const size_t dot = suffix.find('.');
        if (dot == std::string::npos)
            continue;
        size_t index = 0;
        try {
            const std::string number = suffix.substr(0, dot);
            if (number.empty() || number.find_first_not_of("0123456789") != std::string::npos)
                continue;
            index = std::stoull(number);
        } catch (...) {
            continue;
        }
        if (index >= surface::kMaxStrokes)
            continue;
        const std::string field = suffix.substr(dot + 1);
        if (field == "meta") {
            surface::Stroke stroke;
            if (surface::ParseMeta(value, stroke))
                strokes[index] = std::move(stroke);
        } else if (field.rfind("point.", 0) == 0) {
            size_t pointIndex = 0;
            try {
                const std::string number = field.substr(6);
                if (number.empty() || number.find_first_not_of("0123456789") != std::string::npos)
                    continue;
                pointIndex = std::stoull(number);
            } catch (...) {
                continue;
            }
            if (pointIndex >= surface::kMaxPointsPerStroke)
                continue;
            glm::vec3 point;
            if (surface::ParsePoint(value, point))
                samples[index][pointIndex] = point;
        }
    }
    for (auto& [id, stroke] : strokes) {
        for (const auto& [index, point] : samples[id]) {
            (void)index;
            stroke.points.push_back(point);
        }
        if (!stroke.points.empty())
            m_surfaceStrokes.push_back(std::move(stroke));
    }
}

} // namespace editor
