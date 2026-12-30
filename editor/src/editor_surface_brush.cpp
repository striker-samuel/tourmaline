// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Legacy surface-stroke serialization is retained for existing PointCloud
// placement graphs. New brush input only targets heightfields and the
// screen-depth scatter mask.
#include "editor_app.h"

#include <charconv>
#include <iomanip>
#include <map>
#include <sstream>

namespace editor {

void EditorApp::UpdateParticleSourcePreview() {
    if (!m_wysiwyg || !m_wysiwygValid || !m_world)
        return;
    using namespace tour;
    auto provider = [this](const std::string& type,
                           int selector,
                           std::vector<Point>& points,
                           std::string& error) -> bool {
        if (type == particles::anchor) {
            points.push_back({ActiveCam().pivot()});
            return true;
        }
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
            // Registry terrain lives on the world. Sample a local patch
            // around the orbit target rather than 16 points 10 km apart.
            if (selector < 0 && m_landscape.loaded() && m_world->terrainSource.hasTerrain) {
                const auto& terrain = m_world->terrainSource.hfield;
                const auto& m = terrain.meta;
                const auto& focus = ActiveCam().pivot();
                for (int z = -1; z <= 1; z++)
                    for (int x = -1; x <= 1; x++) {
                        const float wx = focus.x + float(x) * 3.f, wz = focus.z + float(z) * 3.f;
                        if (wx < m.originX || wz < m.originZ || wx > m.originX + m.worldSize ||
                            wz > m.originZ + m.worldSize)
                            continue;
                        points.push_back({glm::vec3(
                            wx, smvk::terrain::SampleHeight(terrain, wx, wz) + .35f, wz)});
                    }
                return true;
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
    auto evaluated = Evaluate(m_particleLab.graph, provider, 11);
    m_particleLab.update(evaluated);
    m_wysiwyg->SetExternalParticleEmitters(evaluated.ok ? std::move(evaluated.emitters)
                                                        : std::vector<smvk::ParticleEmitterGpu>{});
    m_wysiwyg->SetExternalMeshParticleEmitters(evaluated.ok
                                                   ? std::move(evaluated.meshEmitters)
                                                   : std::vector<smvk::MeshParticleEmitterGpu>{});
}

const char* EditorApp::ParticleAction(const particles::Command& request,
                                      particles::Info& reply,
                                      bool continuation,
                                      bool dragging) {
    auto& lab = ActiveParticleLab();
    if (request.op == particles::Op::MotionProgram && m_workspace != Workspace::Particles)
        return "effect_required";
    auto error = lab.apply(request, reply, continuation);
    if (request.writes()) {
        lab.notice = error ? error : "";
        if (m_workspace == Workspace::Particles) {
            if (!error && reply.changed)
                m_effect.edited();
            return error;
        }
        if (!error && reply.changed) {
            SetTourDirty(true);
            if (dragging)
                m_particleLab.pendingSave = true;
            else
                SaveParticleRecovery();
        }
    }
    return error;
}

void EditorApp::SaveParticleRecovery() {
    m_particleLab.pendingSave = false;
    // These are editor settings. Particle layout and preview parameters
    // have no effect on baked world lighting.
    m_ddgiBakeEditHandled = true;
    AutosaveTour();
}

void EditorApp::ParticleShortcut(particles::Op op) {
    auto& lab = ActiveParticleLab();
    particles::Command cmd{op};
    if (op == particles::Op::Remove) {
        if (lab.canvas.selectedLink > 0) {
            cmd.op = particles::Op::Disconnect;
            cmd.id = uint32_t(lab.canvas.selectedLink);
        } else if (!(cmd.id = lab.selected()))
            return;
    }
    particles::Info reply;
    ParticleAction(cmd, reply);
}

void EditorApp::SaveSurfaceBrushToDoc(tour::Doc& doc) const {
    for (const auto& [id, node] : m_particleLab.graph.topology.nodes) {
        const auto& a = m_particleLab.graph.attrs.at(id);
        doc.editorSettings.emplace_back("particle.source.node." + std::to_string(id),
                                        tour::SerializeAttributes(node.type, a));
        if (auto it = m_particleLab.canvas.positions.find(id);
            it != m_particleLab.canvas.positions.end()) {
            std::ostringstream xy;
            xy << std::setprecision(9) << it->second.x << " " << it->second.y;
            doc.editorSettings.emplace_back("particle.source.layout." + std::to_string(id),
                                            xy.str());
        }
    }
    for (const auto& [id, link] : m_particleLab.graph.topology.links) {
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
    particles::Lab::Positions positions;
    m_particleLab.load(tour::Graph::Default());
    tour::Graph loaded;
    bool invalid = false;
    bool emitter = false;
    for (const auto& [key, value] : doc.editorSettings) {
        constexpr std::string_view nodePrefix = "particle.source.node.";
        constexpr std::string_view layoutPrefix = "particle.source.layout.";
        constexpr std::string_view linkPrefix = "particle.source.link.";
        auto keyId = [&](std::string_view prefix) -> uint32_t {
            uint32_t id{};
            auto last = key.data() + key.size();
            auto parsed = std::from_chars(key.data() + prefix.size(), last, id);
            return parsed.ec == std::errc{} && parsed.ptr == last && id <= INT32_MAX ? id : 0;
        };
        if (key.starts_with(layoutPrefix)) {
            const auto id = keyId(layoutPrefix);
            std::istringstream input(value);
            particles::Lab::Position p;
            std::string extra;
            if (id && positions.size() < 128 && (input >> p.x >> p.y) && !(input >> extra) &&
                std::abs(p.x) <= 1e6f && std::abs(p.y) <= 1e6f)
                positions[id] = p;
        } else if (key.starts_with(nodePrefix)) {
            const auto id = keyId(nodePrefix);
            std::string type;
            tour::Attributes attributes;
            if (!id || loaded.attrs.size() >= 128 || loaded.attrs.contains(id) ||
                !tour::ParseAttributes(value, type, attributes)) {
                invalid = true;
                break;
            }
            loaded.topology.nodes[id] = tour::Graph::MakeNode(id, type);
            loaded.attrs[id] = attributes;
            emitter |= type == tour::kEmitter;
        } else if (key.starts_with(linkPrefix)) {
            const auto id = keyId(linkPrefix);
            std::istringstream input(value);
            tour::Link link{};
            std::string extra;
            if (!id || loaded.topology.links.size() >= 512 || loaded.topology.links.contains(id) ||
                !(input >> link.from >> link.output >> link.to >> link.input) || (input >> extra)) {
                invalid = true;
                break;
            }
            link.id = id;
            loaded.topology.links[id] = link;
        }
    }
    if (!invalid && emitter && tour::Validate(loaded.topology).ok)
        m_particleLab.load(std::move(loaded), std::move(positions));
    else if (invalid || !loaded.attrs.empty() || !loaded.topology.links.empty())
        m_particleLab.notice = "Invalid saved particle graph. Using the default preview.";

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
