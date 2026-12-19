// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Legacy surface-stroke serialization is retained for existing PointCloud
// placement graphs. New brush input only targets heightfields and the
// screen-depth scatter mask.
#include "editor_app.h"
#include "editor_ecotope.h"
#include "editor_scene_graph_layout.h"
#include <Engine/Graph/procedural_frame.h>
#include <Engine/Graph/procedural_map.h>
#include <Engine/Rendergraph/terrain_hfield.h>
#include <Engine/WorldPartition/WindChannel.h>

#include <map>
#include <sstream>

namespace editor {

// Temporary source overlay for the Lit viewport. Keep it out of the
// scene command stream, and never replace the editor's authored geometry.
void EditorApp::AttachPreviewTerrain() {
    namespace fs = std::filesystem;
    namespace wc = tour::worldchannels;
    try {
        const fs::path directory = fs::absolute(m_previewTerrain);
        tour::TerrainSource source;
        ecotope::LoadTerrainPreview(directory, source.hfield, source.masks);
        const auto& meta = source.hfield.meta;
        const auto zones = m_runConfig.bistroTerrainZones.empty()
                               ? directory.parent_path() / "zones.json"
                               : fs::path(m_runConfig.bistroTerrainZones);
        float snow = 0;
        if (fs::exists(zones)) {
            std::ifstream in(zones);
            const auto map = nlohmann::json::parse(in);
            // Preview the open graph only. Referenced assets might still be
            // under construction and must not prevent authoring a new one.
            const auto ecotopes = tour::MapEcotopes::Read(map, {}, false);
            ecotopes.ApplyMaterials(source.hfield.meta.palette);
            snow = ecotopes.snowLine;
            source.basalt = map.value("basalt", false);
            if (auto wind = tour::ReadMapWind(map)) {
                if (!m_world->channels)
                    m_world->channels = std::make_unique<wc::WorldChannels>(1, meta.resolution);
                if (!m_world->channels->Get<wc::WindChannel>(wc::WindChannel::Id) &&
                    !wc::WindChannel::Install(*m_world->channels,
                                              meta.originX,
                                              meta.originZ,
                                              meta.worldSize,
                                              std::move(*wind)))
                    throw std::runtime_error("Cannot install preview wind");
            }
        }
        auto view = m_previewView.value_or(std::array<float, 5>{
            meta.originX + .5f * meta.worldSize, meta.originZ + .5f * meta.worldSize, 32, 0, -28});
        auto& cam = m_editorCams.at(m_viewports[LiveViewViewport()].camIdx);
        cam.target = {
            view[0], smvk::terrain::SampleHeight(source.hfield, view[0], view[1]), view[1]};
        cam.dist = view[2];
        cam.yaw = glm::radians(view[3]);
        cam.pitch = glm::radians(view[4]);
        cam.farClip = std::max(cam.farClip, meta.worldSize * 1.5f);
        source.hasTerrain = true;
        m_previewSnowLine = snow;
        m_world->terrainSource = std::move(source);
        std::fprintf(stderr,
                     "[Procedurals] terrain preview target %.2f %.2f %.2f, snow %.1f\n",
                     cam.target.x,
                     cam.target.y,
                     cam.target.z,
                     snow);
    } catch (const std::exception& e) {
        Log(std::string("Terrain preview failed: ") + e.what());
        std::fprintf(stderr, "[Procedurals] terrain preview failed: %s\n", e.what());
        m_previewTerrain.clear();
    }
}

void EditorApp::UpdateParticleSourcePreview(glm::vec3 eye,
                                            glm::vec3 forward,
                                            glm::vec3 right,
                                            bool lit) {
    if (!m_wysiwyg || !m_wysiwygValid || !m_world)
        return;
    using namespace tour;
    auto provider = [this](const std::string& type,
                           int selector,
                           std::vector<Point>& points,
                           std::string& error) -> bool {
        if (type == kPainted) {
            if (m_surfaceStrokes.empty())
                return true;
            tour::PlacementPointCloudData cloud;
            if (!BuildPlacementPointCloud(selector, cloud, error))
                return false;
            for (const auto& p : cloud.positions)
                points.push_back({p});
            return true;
        }
        if (type == kHeightfield) {
            const tour::HeightfieldData* field = nullptr;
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
    auto evaluated = Evaluate(m_particleSourceGraph, provider, 11);
    m_particleSourceError = evaluated.ok ? evaluated.warning : evaluated.error;
    if (!evaluated.ok) {
        evaluated.emitters.clear();
        evaluated.meshEmitters.clear();
    }
    // Preserve surface-brush emitter indices. Preview rows use the remaining
    // slots and the same fixed-step simulation, before viewport recording.
    const ProceduralFrame* preview = nullptr;
    if (lit && (m_proceduralGraph.show || m_proceduralGraph.previewInLab)) {
        std::optional<glm::vec2> wind;
        std::optional<float> height;
        using Wind = tour::worldchannels::WindChannel;
        if (auto* channel = m_world->channels ? m_world->channels->Get<Wind>(Wind::Id) : nullptr)
            wind = channel->Velocity(eye.x, eye.z, m_wysiwygShaderTime);
        const auto& field = m_world->terrainSource.hfield;
        if (!field.tiles.empty() && field.valid())
            height = smvk::terrain::SampleHeight(field, eye.x, eye.z);
        const size_t cap = m_wysiwyg->ExternalParticleCapacity();
        preview = m_proceduralGraph.BuildPreview(
            eye, forward, right, cap - std::min(cap, evaluated.emitters.size()), wind, height);
    }
    if (preview) {
        const auto rows = preview->Emitters();
        evaluated.emitters.insert(evaluated.emitters.end(), rows.begin(), rows.end());
        m_wysiwyg->SetWindLayers(preview->wind);
    } else {
        m_wysiwyg->SetWindVolumes({});
    }
    if (m_world->terrainSource.hasTerrain)
        m_wysiwyg->SetProceduralSurfaces(preview ? preview->surfaces : tour::ProceduralSurfaces{});
    m_wysiwyg->SetExternalParticleEmitters(std::move(evaluated.emitters));
    m_wysiwyg->SetExternalMeshParticleEmitters(std::move(evaluated.meshEmitters));
}

void EditorApp::DrawParticleSourcePanel() {
    ImGui::SetNextWindowSize(ImVec2(980.0f, 720.0f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Particle Sources", &m_showParticleSourcePanel)) {
        ImGui::End();
        return;
    }

    m_imguiFocusInPlacementGraph |= ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    auto& canvas = m_particleCanvas;
    auto& graph = m_particleSourceGraph;
    if (ImGui::BeginCombo("##source-add", "Add", ImGuiComboFlags_WidthFitPreview)) {
        auto add = [&](const char* label, const char* type) {
            if (!ImGui::Selectable(label))
                return;
            const auto id = type ? graph.AddSource(type) : graph.AddFilter();
            if (type)
                graph.Connect(id, 2);
            canvas.Select(id);
            canvas.fit = true;
            AutosaveTour();
        };
        add("Painted points", tour::kPainted);
        add("Terrain points", tour::kHeightfield);
        add("Placement points", tour::kPlacement);
        add("Height filter", nullptr);
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::TextDisabled("Points to filters to emitter. Saved with the current scene.");
    auto event = graphui::DrawCanvas(
        graph.topology, canvas, "##particle-canvas", {-1, ImGui::GetContentRegionAvail().y * .5f});
    if (graphui::FinishLayoutEdit(event, canvas))
        AutosaveTour();
    if (event.connect) {
        auto next = graph;
        const auto* port =
            next.topology.FindPort(event.to, event.input, tour::PortDirection::Input);
        if (port && !port->multiple)
            std::erase_if(next.topology.links, [&](const auto& pair) {
                return pair.second.to == event.to && pair.second.input == event.input;
            });
        const bool duplicate = std::any_of(
            next.topology.links.begin(), next.topology.links.end(), [&](const auto& row) {
                return row.second.from == event.from && row.second.to == event.to;
            });
        if (!duplicate && next.Connect(event.from, event.to, event.input)) {
            graph = std::move(next);
            canvas.selectedLink = -1;
            AutosaveTour();
        } else
            Log("Particle connection rejected. Check for cycles and duplicate links.");
    }
    if (canvas.selectedLink >= 0 && ImGui::Button("Disconnect")) {
        graph.topology.links.erase(canvas.selectedLink);
        canvas.Select();
        AutosaveTour();
    }
    const auto selected = graph.attrs.find(canvas.selectedNode);
    if (selected != m_particleSourceGraph.attrs.end()) {
        auto& attrs = selected->second;
        const std::string& type = m_particleSourceGraph.topology.nodes.at(selected->first).type;
        bool edited = false;
        ImGui::SeparatorText("Inspector");
        if (type == tour::kPainted || type == tour::kHeightfield || type == tour::kPlacement) {
            edited |= ImGui::InputInt("Source selector (-1 = all)", &attrs.selector);
            if (ImGui::Button("Insert height filter")) {
                const uint32_t source = selected->first;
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
                canvas.Select(filter);
                canvas.fit = true;
                edited = true;
            }
        } else if (type == tour::kHeightFilter) {
            edited |= ImGui::DragFloat("Minimum world Y", &attrs.minY, 0.1f);
            edited |= ImGui::DragFloat("Maximum world Y", &attrs.maxY, 0.1f);
        } else if (type == tour::kEmitter) {
            int renderMode = int(attrs.renderMode);
            if (ImGui::Combo("Particle render type", &renderMode, "Billboard\0Mesh instances\0")) {
                attrs.renderMode = uint32_t(renderMode);
                edited = true;
            }
            if (attrs.renderMode == tour::kMeshRender) {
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
        if (selected->first > 2 && ImGui::Button("Remove selected node")) {
            canvas.positions.erase(selected->first);
            graph.Remove(selected->first);
            canvas.Select(1);
            AutosaveTour();
        }
    }

    if (!m_particleSourceError.empty())
        ImGui::TextWrapped("Preview: %s", m_particleSourceError.c_str());
    ImGui::TextDisabled("Scatter placement supplies candidates to this graph.");
    ImGui::End();
}

void EditorApp::SaveSurfaceBrushToDoc(tour::Doc& doc) const {
    graphui::SaveLayout(doc, "particle.source.layout", m_particleCanvas);
    for (const auto& [id, node] : m_particleSourceGraph.topology.nodes) {
        const auto& a = m_particleSourceGraph.attrs.at(id);
        doc.editorSettings.emplace_back("particle.source.node." + std::to_string(id),
                                        tour::SerializeAttributes(node.type, a));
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

void EditorApp::LoadSurfaceBrushFromDoc(const tour::Doc& doc) {
    m_surfaceStrokes.clear();
    m_particleSourceGraph = tour::Graph::Default();
    graphui::LoadLayout(doc, "particle.source.layout", m_particleCanvas);
    m_particleCanvas.Select(1);
    tour::Graph loaded;
    bool foundGraph = false;
    for (const auto& [key, value] : doc.editorSettings) {
        const std::string nodePrefix = "particle.source.node.";
        const std::string linkPrefix = "particle.source.link.";
        try {
            if (key.rfind(nodePrefix, 0) == 0) {
                const uint32_t id = uint32_t(std::stoul(key.substr(nodePrefix.size())));
                std::string type;
                tour::Attributes attributes;
                if (!id || !tour::ParseAttributes(value, type, attributes))
                    continue;
                loaded.topology.nodes[id] = tour::Graph::MakeNode(id, type);
                loaded.attrs[id] = attributes;
                foundGraph = true;
            } else if (key.rfind(linkPrefix, 0) == 0) {
                const uint32_t id = uint32_t(std::stoul(key.substr(linkPrefix.size())));
                std::istringstream input(value);
                tour::Link link{};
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
    if (foundGraph && tour::Validate(loaded.topology).ok) {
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
