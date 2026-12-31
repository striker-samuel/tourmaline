// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// PlacementGraph editor: EditorApp integration (persistence, mesh
// extraction, live preview). Model/compiler live in editor_placement.cpp.

#include "editor_app.h"
#include "editor_brush_trace.h"
#include "editor_placement.h"
#include <Engine/Placement/brush_tip_io.h>
#include <Engine/Placement/placement_audio_runtime.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <sstream>
#include <unordered_map>

namespace editor {
using namespace placement;

bool EditorApp::ExtractPlacementMesh(uint32_t worldNode, tour::PlacementMeshData& out) const {
    using namespace tour;
    // Mesh extraction reads the node's RETAINED upload (the same CPU
    // geometry the picker uses — uniform across glTF imports and pak
    // loads), transformed to world space by the node's global.
    out = ::tour::PlacementMeshData{};
    const tour::MeshData* up = NodeMeshUpload(worldNode);
    if (!up || !m_world)
        return false;
    const size_t vcount = up->vertices.size();
    if (vcount == 0 || vcount > 600000)
        return false;
    const glm::mat4 model = m_world->m_hierarchy.globalTransform.size() > worldNode
                                ? m_world->m_hierarchy.globalTransform[worldNode]
                                : glm::mat4(1.0f);
    out.positions.reserve(vcount);
    for (size_t v = 0; v < vcount; ++v)
        out.positions.push_back(glm::vec3(model * glm::vec4(up->vertices[v].pos, 1.0f)));
    // Normals: authored or synthesized at import (ComputeSmoothNormals)
    // — every retained upload carries them. The coordFix basis is a
    // proper rotation, so the upper-3x3 maps normals directly.
    out.normals.reserve(vcount);
    const glm::mat3 nrm(model);
    bool haveNormals = true;
    for (size_t v = 0; v < vcount; ++v) {
        const glm::vec3 n = up->vertices[v].normal;
        if (n == glm::vec3(0.0f)) {
            haveNormals = false;
            break;
        }
        out.normals.push_back(glm::normalize(nrm * n));
    }
    if (!haveNormals || out.normals.size() != vcount)
        out.normals.clear();
    if (!up->indices.empty()) {
        const size_t tcount = up->indices.size() / 3;
        if (tcount == 0 || tcount > 200000)
            return false;
        out.indices.reserve(tcount * 3);
        for (size_t t = 0; t < tcount; ++t)
            for (int k = 0; k < 3; ++k) {
                const uint32_t ix = up->indices[t * 3 + k];
                if (ix >= vcount)
                    return false;
                out.indices.push_back(ix);
            }
    } else {
        if (vcount % 3 != 0)
            return false;
        out.indices.reserve(vcount);
        for (uint32_t v = 0; v < (uint32_t)vcount; ++v)
            out.indices.push_back(v);
    }
    ::tour::BuildMeshAliasTable(out);
    return out.triangleCount() > 0;
}

// Resolve parented brush strokes into the same placement domain consumed
// by the GPU float4 upload path. This is a live source: every matrix is
// read at preview time, not captured when the brush was used.
bool EditorApp::BuildPlacementPointCloud(int strokeIndex,
                                         tour::PlacementPointCloudData& out,
                                         std::string& error) const {
    out = {};
    error.clear();
    if (!m_world) {
        error = "No scene to resolve painted points";
        return false;
    }
    if (strokeIndex < -1 || (strokeIndex >= 0 && size_t(strokeIndex) >= m_surfaceStrokes.size())) {
        error = "PointCloud: source stroke index is out of range";
        return false;
    }
    const ::tour::TransformHierarchy& scene = m_world->m_hierarchy;
    std::unordered_map<std::string, uint32_t> byUuid;
    for (uint32_t node = 0; node < scene.hierarchy.size(); ++node) {
        if (!::tour::IsNodeAlive(scene, node) || m_deletedNodes.contains(node))
            continue;
        const std::string& uuid = GetNodeUuid(scene, node);
        if (!uuid.empty())
            byUuid[uuid] = node;
    }
    for (size_t i = 0; i < m_surfaceStrokes.size(); ++i) {
        if (strokeIndex >= 0 && size_t(strokeIndex) != i)
            continue;
        const surface::Stroke& stroke = m_surfaceStrokes[i];
        const auto it = byUuid.find(stroke.parentUuid);
        if (it == byUuid.end() || it->second >= scene.globalTransform.size()) {
            error = "PointCloud: stroke " + std::to_string(i) +
                    " has a missing or deleted parent; rebind its object";
            return false; // no silent world-space drift on reimport
        }
        const glm::mat4& parent = scene.globalTransform[it->second];
        if (out.positions.size() + stroke.points.size() > tour::kPlacementMaxTileInstances) {
            error = "PointCloud exceeds 65,536 GPU candidates; split the graph/source";
            return false;
        }
        for (const glm::vec3& local : stroke.points) {
            const glm::vec3 world = glm::vec3(parent * glm::vec4(local, 1.0f));
            if (!std::isfinite(world.x) || !std::isfinite(world.y) || !std::isfinite(world.z)) {
                error = "PointCloud has invalid transformed coordinates";
                return false;
            }
            out.positions.push_back(world);
        }
    }
    if (out.positions.empty()) {
        error = "PointCloud has no legacy painted samples.";
        return false;
    }
    return true;
}

// A cheap O(strokes * matrix-size) invalidation check. It regenerates
// instance previews when an object is moved/rotated/scaled or a stroke
// changes, without rescanning every painted point on each editor frame.
void EditorApp::CheckSurfaceBrushPlacementChanges() {
    const placement::GraphDoc* graph = m_placement.current();
    if (!graph)
        return;
    bool usesCloud = false;
    for (const auto& [id, node] : graph->nodes)
        usesCloud |= node.kind == placement::NodeKind::PointCloud;
    if (!usesCloud || !m_world)
        return;
    uint64_t hash = 14695981039346656037ull;
    const auto mix = [&](uint8_t b) {
        hash ^= b;
        hash *= 1099511628211ull;
    };
    const ::tour::TransformHierarchy& scene = m_world->m_hierarchy;
    std::unordered_map<std::string, uint32_t> byUuid;
    byUuid.reserve(scene.hierarchy.size());
    for (uint32_t i = 0; i < scene.hierarchy.size(); ++i) {
        if (!::tour::IsNodeAlive(scene, i) || m_deletedNodes.contains(i))
            continue;
        const std::string& uuid = GetNodeUuid(scene, i);
        if (!uuid.empty())
            byUuid.emplace(uuid, i);
    }
    for (const auto& s : m_surfaceStrokes) {
        for (char ch : s.parentUuid)
            mix(uint8_t(ch));
        for (size_t value = s.points.size(); value != 0; value >>= 8)
            mix(uint8_t(value));
        const auto it = byUuid.find(s.parentUuid);
        const uint32_t parent = it == byUuid.end() ? UINT32_MAX : it->second;
        mix(uint8_t(parent == UINT32_MAX ? 0 : 1));
        if (parent == UINT32_MAX || parent >= scene.globalTransform.size())
            continue;
        const glm::mat4& pose = scene.globalTransform[parent];
        const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&pose);
        for (size_t i = 0; i < sizeof(pose); ++i)
            mix(bytes[i]);
    }
    if (hash != m_surfacePoseSignature) {
        m_surfacePoseSignature = hash;
        MarkPlacementDirty();
    }
}

bool EditorApp::PlacementSourceAvailable(int source) const {
    if (source < 0)
        return source == -1;
    if (source == kSceneTerrain)
        return m_landscape.loaded();
    const auto it = m_terrainGroups.find(uint32_t(source));
    return it != m_terrainGroups.end() && !it->second.deleted;
}

void EditorApp::MarkPlacementDirty() {
    m_placement.preview.dirty = true;
}

// Wire the painted ecotope mask into the existing density graph. Using
// the regular EcotopeMask field (rather than a preview-only rejection
// filter) means CPU and GPU placement compilers see the same expression.
void EditorApp::EnsureScatterMaskGraph() {
    GraphDoc* graph = m_placement.current();
    if (!graph)
        return;
    for (const auto& [id, node] : graph->nodes)
        if (node.kind == NodeKind::EcotopeMask)
            return; // already wired, preserve authored graph
    PNode* layer = nullptr;
    for (auto& [id, node] : graph->nodes)
        if (node.kind == NodeKind::Layer) {
            layer = &node;
            break;
        }
    if (!layer) {
        Log("Scatter paint: graph has no output layer.");
        return;
    }
    const PLink* link = graph->inputLink(layer->id, "density");
    if (!link) {
        Log("Scatter paint: connect a density field first.");
        return;
    }
    uint32_t target = layer->id;
    std::string pin = "density";
    const auto* src = graph->find(link->from);
    if (src && src->kind == NodeKind::Accept) {
        target = src->id;
        link = graph->inputLink(target, "density");
        if (!link) {
            Log("Scatter paint: Accept has no density input.");
            return;
        }
    }
    const uint32_t source = link->from;
    const std::string sourcePin = link->fromPin;
    const uint32_t oldLink = link->id;
    m_placement.pushUndo();
    graph->removeLink(oldLink);
    const uint32_t mask = graph->addNode(NodeKind::EcotopeMask, 260, 640);
    const uint32_t mul = graph->addNode(NodeKind::Mul, 470, 640);
    graph->addLink(source, sourcePin, mul, "a");
    graph->addLink(mask, "out", mul, "b");
    graph->addLink(mul, "out", target, pin);
    MarkPlacementDirty();
    Log("Scatter paint: connected editable density mask to Placement Graph.");
}

// World-space stamps are stored sparsely in ordered runs in the .tour.
// Both GPU and CPU placement use the EcotopeMask instruction; this is its
// deterministic editor-side backing texture.
bool EditorApp::PaintScatterAt(const glm::vec3& hit,
                               float strengthScale,
                               float radiusScale,
                               bool penEraser) {
    GraphDoc* graph = m_placement.current();
    if (!graph || !m_placement.preview.compiled.ok || !m_placement.preview.compiled.usesPaintMask)
        return false;
    if (!m_placement.appendPaint(PaintStamp{
            hit.x,
            hit.z,
            BrushRadius(radiusScale),
            std::clamp(m_scatterBrushStrength * strengthScale, 0.0f, 1.0f),
            penEraser,
            m_scatterPaintLast.x < -1e8f ? m_scatterTip
                                         : m_scatterTip.oriented(hit.x - m_scatterPaintLast.x,
                                                                 hit.z - m_scatterPaintLast.y)})) {
        if (m_scatterPaintLast.x < -1e8f)
            Log("Scatter paint: active graph changed.");
        return false;
    }
    return true;
}

void EditorApp::StampScatterHit(const glm::vec3& hit,
                                float strengthScale,
                                float radiusScale,
                                bool eraser) {
    const glm::vec2 xz(hit.x, hit.z);
    const float spacing = std::max(BrushRadius(radiusScale) * m_scatterBrushSpacing, 0.1f);
    if (m_scatterPaintLast.x < -1e8f) {
        m_brushDirection = {};
        if (PaintScatterAt(hit, strengthScale, radiusScale, eraser))
            m_scatterPaintLast = xz;
        return;
    }
    const glm::vec3 previous(m_scatterPaintLast.x, hit.y, m_scatterPaintLast.y);
    const float distance = glm::length(glm::vec2(hit.x, hit.z) - m_scatterPaintLast);
    const auto segment = StampSegment::spacing(distance, spacing, 512);
    for (int step = 1; step <= segment.count; ++step) {
        const float t = std::min(float(step) * segment.step / distance, 1.0f);
        const glm::vec3 stamp = glm::mix(previous, hit, t);
        if (!PaintScatterAt(stamp, strengthScale, radiusScale, eraser))
            break;
        m_brushDirection = glm::vec2(stamp.x, stamp.z) - m_scatterPaintLast;
        m_scatterPaintLast = glm::vec2(stamp.x, stamp.z);
    }
}

void EditorApp::RefreshPlacementPreview() {
    brush_trace::Span trace(&brush_trace::Sample::preview);
    const auto& focus = ActiveCam().pivot();
    EvaluatePlacement(m_placement.active,
                      m_placement.preview,
                      nullptr,
                      nullptr,
                      m_placement.scatterCenter({focus.x, focus.z}));
}

void EditorApp::EvaluatePlacement(uint64_t graph,
                                  placement::PreviewCache& pv,
                                  std::vector<tour::RenderInstance>* offline,
                                  std::vector<tour::PlacedSound>* outputs,
                                  glm::vec2 previewCenter) const {
    using namespace tour;
    if (offline)
        offline->clear();
    pv.useScatterCells = false;
    pv.error.clear();
    pv.stats.clear();
    pv.accepted.clear();
    pv.rejected.clear();
    pv.beginRefresh(graph);
    pv.meshTris = 0;
    const auto itGraph = m_placement.graphs.find(graph);
    const auto* g = itGraph == m_placement.graphs.end() ? nullptr : &itGraph->second;
    if (!g) {
        pv.ok = false;
        pv.dirty = false;
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    CompileResult cr = CompileGraph(*g, graph);
    pv.compiled = cr;
    if (!cr.ok) {
        pv.ok = false;
        pv.error = cr.error;
        pv.dirty = false;
        return;
    }
    if (!cr.hasLayer) {
        pv.ok = true;
        pv.dirty = false;
        pv.stats = "Active RT outputs: " + std::to_string(cr.rayOutputs.size());
        pv.candidateTotal = 0;
        pv.clearTrace();
        return;
    }
    const bool showRejected = !offline && !outputs && m_placement.showRejected;
    const auto cap = offline || outputs ? tour::kPlacementMaxTileInstances : m_placement.previewCap;
    ::tour::PlacementSystem::LayerBinding lb;
    lb.programId = 1;
    lb.program = cr.program;
    lb.prototypes = cr.prototypes;
    lb.config = cr.config;
    lb.domainKind = cr.domainKind;
    const bool usesPaintMask = cr.usesPaintMask;
    // Undoing a first stroke hides its cells but keeps the bounded cache
    // for redo. The next update rechecks graph, stamps and height samples.
    if (!usesPaintMask || cr.terrainBind != kSceneTerrain)
        pv.scatter = {};
    // Registered layer bindings borrow their domains. Build directly in
    // the preview cache so the bindings remain live after this call.
    auto& gridStorage = pv.grid;
    auto& meshStorage = pv.mesh;
    auto& terrainStorage = pv.terrainField;
    auto& terrainDom = pv.terrainDom;
    ::tour::PlacementPointCloudData pointCloudStorage;
    if (cr.domainKind == ::tour::DomainKind::Grid) {
        gridStorage = cr.grid;
        lb.grid = &gridStorage;
    } else if (cr.domainKind == ::tour::DomainKind::Heightfield) {
        // Bound to a live terrain group? Scatter over the PAINTED heights
        // (a copy — paints mark the preview dirty for a rebuild).
        bool live = false;
        if (cr.terrainBind == kSceneTerrain) {
            glm::vec2 lo = previewCenter, hi = lo;
            const auto iter = m_placement.paintStamps.find(graph);
            static const std::vector<PaintStamp> empty;
            const auto& stamps = iter == m_placement.paintStamps.end() ? empty : iter->second;
            if (m_landscape.loaded() && usesPaintMask && !stamps.empty()) {
                const auto n = std::min(cr.config.candidatesPerTile, cap);
                lb.config.candidatesPerTile = n;
                const auto center = lo;
                auto& preview = pv.scatter;
                pv.ok = preview.update(m_world->terrainSource.hfield,
                                       stamps,
                                       center,
                                       *g,
                                       lb,
                                       showRejected,
                                       pv.accepted,
                                       pv.rejected,
                                       offline,
                                       outputs != nullptr);
                pv.dirty = false;
                if (!pv.ok) {
                    pv.error =
                        offline || outputs
                            ? "Check terrain data or split the layer into smaller scatter graphs."
                            : "Scatter preview needs valid terrain tiles.";
                    return;
                }
                if (outputs) {
                    std::vector<tour::AudioTileInput> tiles;
                    for (const auto& [key, cell] : preview.cells)
                        if (cell.field.valid())
                            tiles.push_back(
                                {{key.first, 0, key.second}, cell.domain(), &cell.paint.mask});
                    pv.ok =
                        tour::CompilePlacementAudio(graph, lb, tiles, cr.audioOutputs, *outputs);
                    if (!pv.ok)
                        pv.error = "Unable to compile painted audio inputs";
                    return;
                }
                if (offline)
                    return;
                pv.domainKind = cr.domainKind;
                pv.useScatterCells = true;
                pv.restoreTrace();
                pv.candidateTotal = n * uint32_t(preview.cells.size());
                pv.genMs =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
                        .count();
                char text[192];
                std::snprintf(text,
                              sizeof(text),
                              "%u candidates, %zu accepted, %zu tiles (%zu updated), %.2f ms",
                              pv.candidateTotal,
                              pv.accepted.size(),
                              preview.cells.size(),
                              preview.rebuilt,
                              pv.genMs);
                pv.stats = text;
                if (preview.limited)
                    pv.stats += "  [nearest 16 painted tiles]";
                if (n < cr.config.candidatesPerTile)
                    pv.stats += "  [per-tile preview cap]";
                return;
            }
            if (offline) {
                // The unpainted preview is a camera-local patch, never a world definition.
                pv.ok = false;
                pv.error = "Scene terrain outputs require a painted ecotope mask.";
                return;
            }
            if (!m_landscape.loaded() ||
                !HarvestWorldHeightfield(
                    m_world->terrainSource.hfield, lo - 32.f, hi + 32.f, 1, terrainStorage)) {
                pv.ok = false;
                pv.error = "Scatter needs a scene terrain under the brush.";
                pv.dirty = false;
                return;
            }
            live = true;
        } else if (cr.terrainBind != UINT32_MAX) {
            auto it = m_terrainGroups.find(cr.terrainBind);
            if (it != m_terrainGroups.end() && !it->second.deleted) {
                terrainStorage = it->second.data.heights;
                live = true;
            } else {
                pv.ok = false;
                pv.error = "Terrain node binds group #" + std::to_string(cr.terrainBind) +
                           " which no longer exists (deleted, or re-bind/unbind).";
                pv.dirty = false;
                return;
            }
        }
        if (!live)
            terrainStorage = ::tour::BuildTerrainHeights(cr.terrain);
        terrainDom.field = &terrainStorage;
        terrainDom.extentMin = glm::vec2(terrainStorage.origin.x, terrainStorage.origin.z);
        terrainDom.extentMax =
            terrainDom.extentMin +
            glm::vec2(float(terrainStorage.width - 1) * terrainStorage.spacing.x,
                      float(terrainStorage.height - 1) * terrainStorage.spacing.y);
        lb.heightfield = &terrainDom;
    } else if (cr.domainKind == ::tour::DomainKind::PointCloud) {
        std::string error;
        if (!BuildPlacementPointCloud(cr.pointStroke, pointCloudStorage, error)) {
            pv.ok = false;
            pv.error = error;
            pv.dirty = false;
            return;
        }
        pv.pointCloud = std::move(pointCloudStorage);
        lb.pointCloud = &pv.pointCloud;
        // Point clouds are an exact candidate source, not an area domain.
        // One painted sample = one candidate; never repeat or truncate silently.
        cr.config.candidatesPerTile = pv.pointCloud.pointCount();
        lb.config.candidatesPerTile = cr.config.candidatesPerTile;
        pv.compiled.config.candidatesPerTile = cr.config.candidatesPerTile;
    } else {
        if (!ExtractPlacementMesh(cr.meshNode, meshStorage)) {
            pv.ok = false;
            pv.error = "Mesh node " + std::to_string(cr.meshNode) +
                       ": no kept glTF primitive (pak scenes have no CPU geometry)";
            pv.dirty = false;
            return;
        }
        pv.meshTris = (uint32_t)meshStorage.triangleCount();
        lb.mesh = &meshStorage;
    }
    // The same mask that compiles as EcotopeMask for GPU placement also
    // feeds the CPU oracle and the rejected-candidate preview.
    if (usesPaintMask) {
        glm::vec2 origin(0.0f), extent(64.0f);
        if (cr.domainKind == ::tour::DomainKind::Grid) {
            origin = glm::vec2(cr.grid.origin.x, cr.grid.origin.z);
            extent = cr.grid.extent;
        } else if (cr.domainKind == ::tour::DomainKind::Heightfield) {
            origin = pv.terrainDom.extentMin;
            extent = pv.terrainDom.extentMax - origin;
        } else if (cr.domainKind == ::tour::DomainKind::MeshSurface &&
                   !meshStorage.positions.empty()) {
            glm::vec2 lo(meshStorage.positions[0].x, meshStorage.positions[0].z);
            glm::vec2 hi = lo;
            for (const auto& pos : meshStorage.positions) {
                lo = glm::min(lo, glm::vec2(pos.x, pos.z));
                hi = glm::max(hi, glm::vec2(pos.x, pos.z));
            }
            origin = lo;
            extent = hi - lo;
        }
        const auto it = m_placement.paintStamps.find(graph);
        static const std::vector<PaintStamp> empty;
        pv.paint.update(it != m_placement.paintStamps.end() ? it->second : empty, origin, extent);
        lb.ecotope = &pv.paint.mask;
    }
    const uint32_t want = cr.config.candidatesPerTile;
    const uint32_t n = std::min(want, cap);
    lb.config.candidatesPerTile = n;
    if (outputs) {
        const tour::AudioTileInput input{};
        pv.ok = tour::CompilePlacementAudio(graph, lb, {&input, 1}, cr.audioOutputs, *outputs);
        if (!pv.ok)
            pv.error = "Unable to compile placement audio inputs";
        return;
    }
    pv.system.registerLayer(lb);
    pv.system.generateTile(1, ::tour::TileID{0, 0, 0}, ::tour::DependencyVersions{});
    const ::tour::PlacementTile* tile = pv.system.findTile(1, ::tour::TileID{0, 0, 0});
    if (offline) {
        pv.ok = tile != nullptr;
        if (tile)
            offline->assign(tile->instances.begin(), tile->instances.end());
        else
            pv.error = "Layer evaluation failed";
        return;
    }
    if (tile) {
        for (const ::tour::RenderInstance& in : tile->instances) {
            ::tour::StableID id = ::tour::MakeStableID(
                cr.program.graphSeed, cr.program.nodeId, ::tour::TileID{0, 0, 0}, 0, in.customB);
            pv.accepted.push_back(PreviewPoint{in.position, in.prototypeId, in.customB, id});
        }
    }
    // Rejected overlay sample (accept stage only, no constraint; capped).
    uint32_t shown = 0;
    for (uint32_t i = 0; showRejected && i < n && shown < 1500; ++i) {
        ::tour::StableID id = ::tour::MakeStableID(
            cr.program.graphSeed, cr.program.nodeId, ::tour::TileID{0, 0, 0}, 0, i);
        ::tour::DomainSample s = (cr.domainKind == ::tour::DomainKind::Grid)
                                     ? gridStorage.sample(id, i)
                                     : (cr.domainKind == ::tour::DomainKind::Heightfield
                                            ? terrainDom.sample(id)
                                            : (cr.domainKind == ::tour::DomainKind::PointCloud
                                                   ? pv.pointCloud.sample(i)
                                                   : ::tour::SampleMeshSurface(meshStorage, id)));
        std::vector<float> values = ::tour::EvaluateProgram(cr.program, s, lb.ecotope);
        if (!::tour::AcceptCandidate(values[cr.program.acceptIndex], id, cr.config.densityScale)) {
            pv.rejected.push_back(
                {s.p,
                 0,
                 i,
                 id,
                 {},
                 ::tour::QuantizeDensity(values[cr.program.acceptIndex] * cr.config.densityScale)});
            ++shown;
        }
    }
    pv.domainKind = cr.domainKind;
    const auto t1 = std::chrono::steady_clock::now();
    pv.genMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    pv.candidateTotal = n;
    char buf[512];
    std::map<uint32_t, size_t> perProto;
    for (const PreviewPoint& p : pv.accepted)
        perProto[p.proto]++;
    std::snprintf(buf,
                  sizeof(buf),
                  "%u candidates -> %u accepted (%.1f%%), %u rejected-shown, %.1f ms",
                  n,
                  (unsigned)pv.accepted.size(),
                  n ? 100.0 * (double)pv.accepted.size() / (double)n : 0.0,
                  (unsigned)pv.rejected.size(),
                  pv.genMs);
    pv.stats = buf;
    if (n < want) {
        pv.stats += "  [preview capped at " + std::to_string(n) + "]";
        if (pv.compiled.warning.empty())
            pv.compiled.warning = "preview candidate cap active";
    }
    if (pv.meshTris > 0)
        pv.stats += "  [mesh: " + std::to_string(pv.meshTris) + " tris]";
    if (cr.domainKind == ::tour::DomainKind::Heightfield)
        pv.stats += "  [terrain: " + std::to_string(cr.terrain.res) + "^2]";
    if (cr.domainKind == ::tour::DomainKind::PointCloud)
        pv.stats +=
            "  [painted cloud: " + std::to_string(pv.pointCloud.pointCount()) + " source pts]";
    for (const auto& [proto, cnt] : perProto)
        pv.stats += "  p" + std::to_string(proto) + ":" + std::to_string(cnt);
    pv.ok = true;
    pv.dirty = false;
    pv.restoreTrace();
}

bool EditorApp::ChangePlacementAudio(std::string_view op,
                                     const std::string& path,
                                     std::string& error) {
    namespace fs = std::filesystem;
    if (!m_placement.current() || m_placement.painting() || m_projectRoot.empty()) {
        error = "Open a placement graph in a project and finish painting first";
        return false;
    }
    auto available = [&](const std::string& sound) {
        std::error_code ec;
        return tour::ValidPlacementSoundPath(sound) &&
               fs::is_regular_file(fs::path(m_projectRoot) / sound, ec);
    };
    if (op == "point" || op == "bed") {
        if (!available(path)) {
            error = "Choose a WAV under project content";
            return false;
        }
        if (!m_placement.attachAudio(op == "bed", path)) {
            error = "Select a graph with one Layer";
            return false;
        }
    } else {
        return false;
    }
    MarkPlacementDirty();
    SetTourDirty(true);
    AutosaveTour();
    return true;
}

void EditorApp::SavePlacementToDoc(tour::Doc& doc) const {
    doc.placedSounds.clear();
    doc.editorSettings.insert(doc.editorSettings.end(),
                              m_placement.extraSettings.begin(),
                              m_placement.extraSettings.end());
    auto put = [&](const std::string& key, const std::string& val) {
        doc.editorSettings.emplace_back(key, val);
    };
    for (const auto& [gid, g] : m_placement.graphs) {
        const std::string base = "place.graph." + std::to_string(gid);
        put(base + ".name", g.name);
        if (std::any_of(g.nodes.begin(), g.nodes.end(), [](const auto& entry) {
                return entry.second.kind == NodeKind::AudioEmitter ||
                       entry.second.kind == NodeKind::Soundscape;
            })) {
            // Save source graphs even mid-edit. Never publish stale positions or
            // silently ship an invalid graph. The cook reports the graph error.
            auto inputs = std::make_unique<PreviewCache>();
            EvaluatePlacement(gid, *inputs, nullptr, &doc.placedSounds);
            if (!inputs->ok)
                put("place.audioError." + std::to_string(gid), inputs->error);
        }
        for (const auto& [nid, n] : g.nodes) {
            put(base + ".node." + std::to_string(nid), SerializeNode(n));
            char pb[64];
            std::snprintf(pb, sizeof(pb), "%.9g %.9g", (double)n.pos[0], (double)n.pos[1]);
            put(base + ".pos." + std::to_string(nid), pb);
        }
        for (const auto& [lid, l] : g.links)
            put(base + ".link." + std::to_string(lid), SerializeLink(l));
    }
    tour::brush::TipStream tips;
    for (const auto& [gid, stamps] : m_placement.paintStamps)
        SavePaintRuns(doc.editorSettings, gid, stamps, tips);
    SaveSurfaceBrushToDoc(doc);
    put("place.ui.active", std::to_string(m_placement.active));
    put("place.ui.open", m_placement.showGraph ? "1" : "0");
}

void EditorApp::LoadPlacementFromDoc(const tour::Doc& doc) {
    m_placement.forgetRayInputs();
    m_placement.finishPaint(true);
    m_placement.preview.scatter.anchor.reset();
    m_placement.preview.clearTrace();
    m_placement.preview.viewNode = -1;
    m_placement.graphs.clear();
    m_placement.extraSettings.clear();
    m_placement.paintStamps.clear();
    m_placement.undoStack.clear();
    m_placement.undoPos = -1;
    struct Acc {
        GraphDoc g;
        std::unordered_map<uint32_t, std::pair<float, float>> pos;
    };
    tour::brush::TipStream tips;
    std::map<uint64_t, Acc> acc;
    auto gidOf = [](const std::string& key, size_t prefix, uint64_t& gid, std::string& rest) {
        const size_t dot = key.find('.', prefix);
        if (dot == std::string::npos)
            return false;
        try {
            gid = std::stoull(key.substr(prefix, dot - prefix));
        } catch (...) {
            return false;
        }
        rest = key.substr(dot + 1);
        return true;
    };
    for (const auto& [key, val] : doc.editorSettings) {
        if (key.rfind("place.graph.", 0) == 0) {
            uint64_t gid = 0;
            std::string rest;
            if (!gidOf(key, 12, gid, rest))
                continue;
            Acc& a = acc[gid];
            if (rest == "name") {
                a.g.name = val;
            } else if (rest.rfind("node.", 0) == 0) {
                uint32_t nid = (uint32_t)detail::StrU64(rest.substr(5), UINT32_MAX);
                PNode n;
                std::string repaired;
                if (nid != UINT32_MAX && ParseNode(val, n, &repaired)) {
                    if (!repaired.empty())
                        Log("tour: " + key + " restored defaults for " + repaired);
                    n.id = nid;
                    a.g.nodes[nid] = n;
                }
            } else if (rest.rfind("pos.", 0) == 0) {
                uint32_t nid = (uint32_t)detail::StrU64(rest.substr(4), UINT32_MAX);
                if (nid != UINT32_MAX) {
                    std::istringstream in(val);
                    float x = 0, y = 0;
                    if (in >> x >> y)
                        a.pos[nid] = {x, y};
                }
            } else if (rest.rfind("link.", 0) == 0) {
                uint32_t lid = (uint32_t)detail::StrU64(rest.substr(5), UINT32_MAX);
                PLink l;
                if (lid != UINT32_MAX && ParseLink(val, l)) {
                    l.id = lid;
                    a.g.links[lid] = l;
                }
            }
        } else if (key.rfind("place.paint.", 0) == 0) {
            uint64_t gid = 0;
            std::string rest;
            if (!gidOf(key, 12, gid, rest))
                continue;
            if (!LoadPaintRun(val, m_placement.paintStamps[gid], tips))
                Log("Invalid scatter paint in " + key);
        } else if (key == "place.ui.active") {
            m_placement.active = detail::StrU64(val, 0);
        } else if (key == "place.ui.open") {
            m_placement.showGraph = (val == "1");
        } else if (key.starts_with("place.") && !key.starts_with("place.audioError.")) {
            m_placement.extraSettings.emplace_back(key, val);
        }
    }
    for (auto& [gid, a] : acc) {
        for (const auto& [nid, p] : a.pos) {
            auto it = a.g.nodes.find(nid);
            if (it != a.g.nodes.end()) {
                it->second.pos[0] = p.first;
                it->second.pos[1] = p.second;
            }
        }
        uint32_t mx = 0;
        for (const auto& [nid, n] : a.g.nodes)
            mx = std::max(mx, nid);
        for (const auto& [lid, l] : a.g.links)
            mx = std::max(mx, lid);
        a.g.nextId = mx + 1;
        m_placement.graphs[gid] = a.g;
    }
    uint64_t mx = 0;
    for (const auto& [gid, g] : m_placement.graphs)
        mx = std::max(mx, gid);
    m_placement.nextGraph = mx + 1;
    if (!m_placement.graphs.contains(m_placement.active))
        m_placement.active = m_placement.graphs.empty() ? 0 : m_placement.graphs.begin()->first;
    m_placement.selected = -1;
    m_placement.selectedLink = -1;
    m_placement.linkFrom = -1;
    MarkPlacementDirty();
    LoadSurfaceBrushFromDoc(doc);
    m_placement.pushUndo(); // baseline for the session undo stack
    if (!m_placement.graphs.empty())
        Log("tour: restored " + std::to_string(m_placement.graphs.size()) + " placement graph(s).");
}

} // namespace editor
