// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// PlacementGraph editor: EditorApp integration (persistence, mesh
// extraction, live preview). Model/compiler live in editor_placement.cpp.

#include "editor_app.h"
#include "editor_placement.h"
#include <Engine/Placement/brush_tip_io.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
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

// ::tour::World-space stamps are stored sparsely (one line each in the .tour).
// Both GPU and CPU placement use the EcotopeMask instruction; this is its
// deterministic editor-side backing texture.
bool EditorApp::PaintScatterAt(const glm::vec3& hit,
                               float strengthScale,
                               float radiusScale,
                               bool penEraser) {
    GraphDoc* graph = m_placement.current();
    if (!graph || !m_placement.preview.compiled.ok)
        return false;
    auto& strokes = m_placement.paintStamps[m_placement.active];
    if (strokes.size() >= 8192) {
        Log("Scatter paint: stroke cap reached.");
        return false;
    }
    if (m_scatterPaintLast.x < -1e8f)
        m_placement.pushUndo(); // one history item per continuous brush stroke
    strokes.push_back(PaintStamp{
        hit.x,
        hit.z,
        std::clamp(m_scatterBrushRadius * radiusScale, 0.5f, 256.0f),
        std::clamp(m_scatterBrushStrength * strengthScale, 0.0f, 1.0f),
        m_eraseScatter || penEraser,
        m_scatterPaintLast.x < -1e8f
            ? m_scatterTip
            : m_scatterTip.oriented(hit.x - m_scatterPaintLast.x, hit.z - m_scatterPaintLast.y)});
    m_scatterStrokeDirty = true;
    MarkPlacementDirty();
    return true;
}

void EditorApp::StampScatterHit(const glm::vec3& hit,
                                float strengthScale,
                                float radiusScale,
                                bool eraser) {
    const glm::vec2 xz(hit.x, hit.z);
    const float spacing =
        std::max(m_scatterBrushRadius * radiusScale * m_scatterBrushSpacing, 0.1f);
    if (m_scatterPaintLast.x < -1e8f) {
        if (PaintScatterAt(hit, strengthScale, radiusScale, eraser))
            m_scatterPaintLast = xz;
        return;
    }
    const glm::vec3 previous(m_scatterPaintLast.x, hit.y, m_scatterPaintLast.y);
    const float distance = glm::length(glm::vec2(hit.x, hit.z) - m_scatterPaintLast);
    const uint32_t steps = std::min(uint32_t(std::floor(distance / spacing)), 512u);
    for (uint32_t step = 1; step <= steps; ++step) {
        const float t = std::min(float(step) * spacing / distance, 1.0f);
        const glm::vec3 stamp = glm::mix(previous, hit, t);
        if (!PaintScatterAt(stamp, strengthScale, radiusScale, eraser))
            break;
        m_scatterPaintLast = glm::vec2(stamp.x, stamp.z);
    }
}

// Rebuild a bounded per-graph mask using compact world-space stamps.
static void BuildScatterPaintMask(tour::EcotopeMaskData& mask,
                                  const std::vector<PaintStamp>& stamps,
                                  glm::vec2 origin,
                                  glm::vec2 extent) {
    mask.width = mask.height = 256;
    mask.channels = 1;
    mask.origin = origin;
    mask.spacing = glm::max(extent, glm::vec2(1.0f)) / 255.0f;
    mask.weights.assign(size_t(mask.width) * mask.height, 0.0f);
    for (const auto& stamp : stamps) {
        const tour::brush::TipSampler sampler(stamp.tip);
        const float cx = (stamp.x - origin.x) / mask.spacing.x;
        const float cz = (stamp.z - origin.y) / mask.spacing.y;
        const float rx = stamp.radius / mask.spacing.x;
        const float rz = stamp.radius / mask.spacing.y;
        const int x0 = std::max(0, int(std::floor(cx - rx)));
        const int x1 = std::min(255, int(std::ceil(cx + rx)));
        const int z0 = std::max(0, int(std::floor(cz - rz)));
        const int z1 = std::min(255, int(std::ceil(cz + rz)));
        for (int z = z0; z <= z1; ++z)
            for (int x = x0; x <= x1; ++x) {
                const float dx = (float(x) - cx) * mask.spacing.x;
                const float dz = (float(z) - cz) * mask.spacing.y;
                const float t =
                    std::clamp(1.0f - std::sqrt(dx * dx + dz * dz) / std::max(stamp.radius, 0.001f),
                               0.0f,
                               1.0f);
                const float w = stamp.opacity * t * t * (3.0f - 2.0f * t) *
                                sampler.weight(dx / stamp.radius, dz / stamp.radius);
                float& value = mask.weights[size_t(z) * mask.width + size_t(x)];
                value = std::clamp(value + (stamp.erase ? -w : w), 0.0f, 1.0f);
            }
    }
}

void EditorApp::RefreshPlacementPreview() {
    using namespace tour;
    PreviewCache& pv = m_placement.preview;
    pv.error.clear();
    pv.stats.clear();
    pv.accepted.clear();
    pv.rejected.clear();
    pv.picked = -1;
    pv.meshTris = 0;
    GraphDoc* g = m_placement.current();
    if (!g) {
        pv.ok = false;
        pv.dirty = false;
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    CompileResult cr = CompileGraph(*g, m_placement.active);
    pv.compiled = cr;
    if (!cr.ok) {
        pv.ok = false;
        pv.error = cr.error;
        pv.dirty = false;
        return;
    }
    ::tour::PlacementSystem::LayerBinding lb;
    lb.programId = 1;
    lb.program = cr.program;
    lb.prototypes = cr.prototypes;
    lb.config = cr.config;
    lb.domainKind = cr.domainKind;
    ::tour::GridDomain gridStorage;
    ::tour::PlacementMeshData meshStorage;
    ::tour::PlacementPointCloudData pointCloudStorage;
    ::tour::HeightfieldData terrainStorage;
    ::tour::HeightfieldDomain terrainDom;
    if (cr.domainKind == ::tour::DomainKind::Grid) {
        gridStorage = cr.grid;
        lb.grid = &gridStorage;
    } else if (cr.domainKind == ::tour::DomainKind::Heightfield) {
        // Bound to a live terrain group? Scatter over the PAINTED heights
        // (a copy — paints mark the preview dirty for a rebuild).
        bool live = false;
        if (cr.terrainBind == kSceneTerrain) {
            // Harvest only the painted window. A dense mask of the full
            // world would shrink an individual brush stamp below one texel.
            const auto& focus = ActiveCam().target;
            glm::vec2 lo(focus.x, focus.z), hi = lo;
            const auto& stamps = m_placement.paintStamps[m_placement.active];
            if (!stamps.empty()) {
                lo = hi = glm::vec2(stamps.back().x, stamps.back().z);
                for (const auto& stamp : stamps) {
                    const glm::vec2 p(stamp.x, stamp.z);
                    lo = glm::min(lo, p - stamp.radius);
                    hi = glm::max(hi, p + stamp.radius);
                }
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
        pv.terrainField = terrainStorage;
        pv.terrainDom = terrainDom;
        pv.terrainDom.field = &pv.terrainField; // re-point at the cache copy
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
    bool usesPaintMask = false;
    for (const auto& instr : cr.program.instrs)
        if (instr.op == tour::FieldOp::EcotopeMask)
            usesPaintMask = true;
    if (usesPaintMask) {
        glm::vec2 origin(0.0f), extent(64.0f);
        if (cr.domainKind == ::tour::DomainKind::Grid) {
            origin = glm::vec2(cr.grid.origin.x, cr.grid.origin.z);
            extent = cr.grid.extent;
        } else if (cr.domainKind == ::tour::DomainKind::Heightfield) {
            origin = pv.terrainDom.extentMin;
            extent = pv.terrainDom.extentMax - origin;
        } else if (!meshStorage.positions.empty()) {
            glm::vec2 lo(meshStorage.positions[0].x, meshStorage.positions[0].z);
            glm::vec2 hi = lo;
            for (const auto& pos : meshStorage.positions) {
                lo = glm::min(lo, glm::vec2(pos.x, pos.z));
                hi = glm::max(hi, glm::vec2(pos.x, pos.z));
            }
            origin = lo;
            extent = hi - lo;
        }
        const auto it = m_placement.paintStamps.find(m_placement.active);
        static const std::vector<PaintStamp> empty;
        BuildScatterPaintMask(
            pv.paintMask, it != m_placement.paintStamps.end() ? it->second : empty, origin, extent);
        lb.ecotope = &pv.paintMask;
    }
    const uint32_t want = cr.config.candidatesPerTile;
    const uint32_t n = std::min(want, m_placement.previewCap);
    lb.config.candidatesPerTile = n;
    pv.system.registerLayer(lb);
    pv.system.generateTile(1, ::tour::TileID{0, 0, 0}, ::tour::DependencyVersions{});
    const ::tour::PlacementTile* tile = pv.system.findTile(1, ::tour::TileID{0, 0, 0});
    if (tile) {
        for (const ::tour::RenderInstance& in : tile->instances) {
            ::tour::StableID id = ::tour::MakeStableID(
                cr.program.graphSeed, cr.program.nodeId, ::tour::TileID{0, 0, 0}, 0, in.customB);
            pv.accepted.push_back(PreviewPoint{in.position, in.prototypeId, in.customB, id});
        }
    }
    // Rejected overlay sample (accept stage only, no constraint; capped).
    uint32_t shown = 0;
    for (uint32_t i = 0; i < n && shown < 1500; ++i) {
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
            pv.rejected.push_back(PreviewPoint{s.p, 0, i, id});
            ++shown;
        }
    }
    pv.grid = gridStorage;
    pv.mesh = meshStorage;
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
}

void EditorApp::SavePlacementToDoc(tour::Doc& doc) const {
    auto put = [&](const std::string& key, const std::string& val) {
        doc.editorSettings.emplace_back(key, val);
    };
    for (const auto& [gid, g] : m_placement.graphs) {
        const std::string base = "place.graph." + std::to_string(gid);
        put(base + ".name", g.name);
        for (const auto& [nid, n] : g.nodes) {
            put(base + ".node." + std::to_string(nid), SerializeNode(n));
            char pb[64];
            std::snprintf(pb, sizeof(pb), "%.6g %.6g", (double)n.pos[0], (double)n.pos[1]);
            put(base + ".pos." + std::to_string(nid), pb);
        }
        for (const auto& [lid, l] : g.links)
            put(base + ".link." + std::to_string(lid), SerializeLink(l));
    }
    tour::brush::TipStream tips;
    for (const auto& [gid, stamps] : m_placement.paintStamps) {
        const std::string base = "place.paint." + std::to_string(gid) + ".";
        for (size_t i = 0; i < stamps.size(); ++i) {
            const PaintStamp& stamp = stamps[i];
            char value[128];
            std::snprintf(value,
                          sizeof(value),
                          "%.9g %.9g %.9g %.9g %d",
                          (double)stamp.x,
                          (double)stamp.z,
                          (double)stamp.radius,
                          (double)stamp.opacity,
                          stamp.erase ? 1 : 0);
            put(base + std::to_string(i),
                stamp.tip.alpha ? value + (" " + tips.encode(stamp.tip)) : std::string(value));
        }
    }
    SaveSurfaceBrushToDoc(doc);
    put("place.ui.active", std::to_string(m_placement.active));
    put("place.ui.open", m_placement.showGraph ? "1" : "0");
}

void EditorApp::LoadPlacementFromDoc(const tour::Doc& doc) {
    m_placement.graphs.clear();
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
            PaintStamp stamp;
            int erase = 0;
            std::istringstream in(val);
            if (in >> stamp.x >> stamp.z >> stamp.radius >> stamp.opacity >> erase &&
                std::isfinite(stamp.x) && std::isfinite(stamp.z) && std::isfinite(stamp.radius) &&
                stamp.radius >= 0.5f && stamp.radius <= 256.0f && std::isfinite(stamp.opacity) &&
                stamp.opacity >= 0.0f && stamp.opacity <= 1.0f &&
                m_placement.paintStamps[gid].size() < 8192) {
                std::string pattern;
                if (std::getline(in >> std::ws, pattern) && !tips.decode(pattern, stamp.tip)) {
                    Log("Invalid scatter brush alpha in " + key);
                    continue;
                }
                stamp.erase = erase != 0;
                m_placement.paintStamps[gid].push_back(stamp);
            }
        } else if (key == "place.ui.active") {
            m_placement.active = detail::StrU64(val, 0);
        } else if (key == "place.ui.open") {
            m_placement.showGraph = (val == "1");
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
