// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// PlacementGraph editor: document model, compiler, persistence, undo.
// EditorApp integration (preview/mesh-extract/save-load) lives in
// editor_placement_app.cpp; canvas/panels/overlay in
// editor_placement_ui.cpp. This TU is engine-only (unit-testable).

#include "editor_placement.h"
#include <Engine/Utils/parallel.h>

#include "editor_dg.h"
#include <Engine/Graph/graph.h>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <limits>
#include <sstream>
#include <tuple>
#include <utility>

namespace editor::placement {
namespace {
constexpr size_t kMaxPaintRun = 256;
constexpr int kMaskSide = 256;
constexpr float kMaskIntervals = kMaskSide - 1;
// Rasterize either a full cell or the four texels of a single bilinear
// query. Keep coordinates in the original tile to preserve exact weights.
void applyStamp(const PaintStamp& stamp,
                glm::vec2 origin,
                glm::vec2 spacing,
                float* data,
                glm::ivec2 first,
                int side) {
    const float cx = (stamp.x - origin.x) / spacing.x;
    const float cz = (stamp.z - origin.y) / spacing.y;
    const float rx = stamp.radius / spacing.x;
    const float rz = stamp.radius / spacing.y;
    // A zoomed map may include stamps far outside its visible grid.
    // Reject those before converting to integer coordinates.
    if (!(stamp.radius > 0 && std::isfinite(stamp.radius) && cx + rx >= first.x - 1 &&
          cz + rz >= first.y - 1 && cx - rx <= first.x + side && cz - rz <= first.y + side))
        return;
    const tour::brush::TipSampler sampler(stamp.tip);
    const int x0 = std::max(first.x, int(std::floor(cx - rx)));
    const int x1 = std::min(first.x + side - 1, int(std::ceil(cx + rx)));
    const int z0 = std::max(first.y, int(std::floor(cz - rz)));
    const int z1 = std::min(first.y + side - 1, int(std::ceil(cz + rz)));
    // A smooth round tip only needs radial falloff. Keep the same
    // float operations and clamp after every dab, including erasers.
    const bool round = !stamp.tip.patterned();
    const float signedOpacity = stamp.erase ? -stamp.opacity : stamp.opacity;
    for (int z = z0; z <= z1; ++z) {
        float* row = data + (z - first.y) * side;
        const float dz = (float(z) - cz) * spacing.y;
        for (int x = x0; x <= x1; ++x) {
            if (row[x - first.x] == (stamp.erase ? 0.f : 1.f))
                continue;
            const float dx = (float(x) - cx) * spacing.x;
            const float dist = std::sqrt(dx * dx + dz * dz) / stamp.radius;
            const float force = round ? tour::brush::TipSampler::smooth(1.f - dist)
                                      : sampler.influence(dist,
                                                          dx / stamp.radius,
                                                          dz / stamp.radius,
                                                          origin.x + x * spacing.x,
                                                          origin.y + z * spacing.y);
            row[x - first.x] = std::clamp(row[x - first.x] + signedOpacity * force, 0.f, 1.f);
        }
    }
}
} // namespace

void SavePaintRuns(std::vector<std::pair<std::string, std::string>>& rows,
                   uint64_t graph,
                   const std::vector<PaintStamp>& stamps,
                   tour::brush::TipStream& tips) {
    const auto base = "place.paint." + std::to_string(graph) + ".";
    for (size_t first = 0; first < stamps.size();) {
        const auto& head = stamps[first];
        const bool patterned = head.tip.patterned();
        auto shape = head.tip;
        size_t end = first + 1;
        while (end < stamps.size() && end - first < kMaxPaintRun) {
            const auto& s = stamps[end];
            // A pressure path can change scale, force and orientation
            // every contact while retaining the same brush definition.
            shape.angle = s.tip.angle;
            if (s.erase != head.erase || (patterned ? shape != s.tip : s.tip.patterned()))
                break;
            ++end;
        }
        auto& value = rows.emplace_back(base + std::to_string(first), std::string{}).second;
        value.reserve(24 + (end - first) * 20);
        auto number = [&](float x) {
            char buffer[32];
            value.append(buffer, std::to_chars(buffer, std::end(buffer), x).ptr);
        };
        for (const float v : {head.x, head.z, head.radius, head.opacity}) {
            number(v);
            value += ' ';
        }
        value += head.erase ? '1' : '0';
        if (patterned) {
            value += ' ';
            value += tips.encode(head.tip);
        }
        for (size_t i = first + 1; i < end; ++i) {
            const auto& prev = stamps[i - 1];
            const auto& point = stamps[i];
            const bool changed = point.radius != prev.radius || point.opacity != prev.opacity ||
                                 (patterned && point.tip.angle != prev.tip.angle);
            // '|' inherits the preceding point. '~' explicitly replaces
            // the three pen values so a truncated row is detectable.
            value += changed ? '~' : '|';
            number(point.x);
            value += ' ';
            number(point.z);
            if (changed) {
                for (float v : {point.radius, point.opacity, patterned ? point.tip.angle : 0.f}) {
                    value += ' ';
                    number(v);
                }
            }
        }
        first = end;
    }
}

bool LoadPaintRun(std::string_view value,
                  std::vector<PaintStamp>& stamps,
                  tour::brush::TipStream& tips) {
    // Validate the entire run before advancing image references or appending
    // any points. A truncated row must not leave a partial brush stroke.
    struct Point {
        float x, z, radius, opacity, angle;
        bool changed;
    };
    std::array<Point, kMaxPaintRun - 1> points; // The header holds the first point.
    size_t count = 0;
    const auto head = value.substr(0, value.find_first_of("|~"));
    value.remove_prefix(head.size());
    const auto number = [&](float& field) {
        const auto read = std::from_chars(value.data(), value.data() + value.size(), field);
        if (read.ec != std::errc{} || !std::isfinite(field))
            return false;
        value.remove_prefix(size_t(read.ptr - value.data()));
        return true;
    };
    const auto next = [&](float& field) {
        if (value.empty() || value.front() != ' ')
            return false;
        value.remove_prefix(1);
        return number(field);
    };
    while (!value.empty()) {
        if (count == points.size() || (value.front() != '|' && value.front() != '~'))
            return false;
        auto& p = points[count++];
        p.changed = value.front() == '~';
        value.remove_prefix(1);
        if (!number(p.x) || !next(p.z))
            return false;
        if (p.changed &&
            (!next(p.radius) || !next(p.opacity) || !next(p.angle) || p.radius < .5f ||
             p.radius > 256.f || p.opacity < 0.f || p.opacity > 1.f || std::abs(p.angle) > 360.f))
            return false;
    }
    PaintStamp stamp;
    int erase;
    std::istringstream in{std::string(head)};
    if (!(in >> stamp.x >> stamp.z >> stamp.radius >> stamp.opacity >> erase) ||
        !std::isfinite(stamp.x) || !std::isfinite(stamp.z) ||
        !(stamp.radius >= .5f && stamp.radius <= 256.f) ||
        !(stamp.opacity >= 0.f && stamp.opacity <= 1.f) || (erase != 0 && erase != 1))
        return false;
    std::string pattern;
    if (std::getline(in >> std::ws, pattern) && !tips.decode(pattern, stamp.tip))
        return false;
    stamp.erase = erase != 0;
    stamps.push_back(stamp);
    for (size_t i = 0; i < count; ++i) {
        const auto& p = points[i];
        stamp.x = p.x;
        stamp.z = p.z;
        if (p.changed) {
            stamp.radius = p.radius;
            stamp.opacity = p.opacity;
            stamp.tip.angle = p.angle;
        }
        stamps.push_back(stamp);
    }
    return true;
}

// Only reuse identical prefixes. Undo cannot simply subtract dabs, as
// saturation and erasing both lose information about the previous value.
size_t ScatterMask::update(const std::vector<PaintStamp>& stamps,
                           glm::vec2 origin,
                           glm::vec2 extent,
                           std::span<const size_t> bin) {
    constexpr size_t stride = 256;
    const size_t count = bin.empty() ? stamps.size() : bin.size();
    const auto at = [&](size_t i) -> const PaintStamp& { return stamps[bin.empty() ? i : bin[i]]; };
    const auto spacing =
        glm::vec2(extent.x > 0 ? extent.x : 1.f, extent.y > 0 ? extent.y : 1.f) / kMaskIntervals;
    if (mask.origin != origin || mask.spacing != spacing || !mask.valid()) {
        mask.width = mask.height = kMaskSide;
        mask.channels = 1;
        mask.origin = origin;
        mask.spacing = spacing;
        mask.weights.assign(size_t(mask.width) * mask.height, 0.f);
        applied.clear();
        for (auto& saved : checkpoints)
            saved.count = 0;
    }
    size_t common = 0;
    while (common < applied.size() && common < count && applied[common] == at(common))
        ++common;
    if (common < applied.size()) {
        const Checkpoint* base = nullptr;
        for (auto& saved : checkpoints) {
            if (saved.count > common)
                saved.count = 0;
            // Keep at least one dab to replay for a changed nonempty
            // mask. A zero return lets the caller reuse placement results.
            if (saved.count && saved.count < count && (!base || saved.count > base->count))
                base = &saved;
        }
        if (base)
            mask.weights = base->weights;
        else
            std::fill(mask.weights.begin(), mask.weights.end(), 0.f);
        applied.resize(base ? base->count : 0);
    }
    const size_t start = applied.size();
    for (size_t i = start; i < count; ++i) {
        if (i && i % stride == 0) {
            auto& saved = checkpoints[(i / stride) % 2];
            saved.count = i;
            saved.weights = mask.weights;
        }
        const auto& stamp = at(i);
        applyStamp(stamp, origin, spacing, mask.weights.data(), {}, kMaskSide);
        applied.push_back(stamp);
    }
    return count - start;
}

namespace {

using namespace tour;
using namespace detail;
namespace dg = editor::dg;

} // namespace

void PreviewCache::clearTrace() {
    traceId.reset();
    picked = -1;
}

void PreviewCache::beginRefresh(uint64_t graph) {
    cachedViewNode = -1;
    if (traceGraph != graph) {
        viewNode = -1;
        clearTrace();
    }
    traceGraph = graph;
    picked = -1;
}

int PreviewCache::indexOf(const tour::StableID& id) const {
    for (size_t i = 0; i < accepted.size(); ++i)
        if (accepted[i].id == id)
            return int(i);
    return -1;
}

bool PreviewCache::pinRejected(int index) {
    if (!ok || dirty || index < 0 || size_t(index) >= rejected.size())
        return false;
    traceId = rejected[index].id;
    picked = -1;
    return true;
}

int PreviewCache::rejectedIndex() const {
    // Rejected points are a capped sample. Absence says nothing about spacing
    // or density, and a previous index may now name an unrelated candidate.
    if (!ok || dirty || !traceId || picked >= 0)
        return -1;
    for (size_t i = 0; i < rejected.size(); ++i)
        if (rejected[i].id == *traceId)
            return int(i);
    return -1;
}

void PreviewCache::restoreTrace() {
    picked = traceId ? indexOf(*traceId) : -1;
}

bool PreviewCache::pin(int index) {
    if (!ok || dirty || index < 0 || size_t(index) >= accepted.size())
        return false;
    picked = index;
    traceId = accepted[index].id;
    return true;
}

const PreviewPoint* PreviewCache::traced() const {
    if (!ok || dirty || !traceId || picked < 0 || size_t(picked) >= accepted.size())
        return nullptr;
    return accepted[picked].id == *traceId ? &accepted[picked] : nullptr;
}

std::vector<float> PreviewCache::traceValues() {
    const auto* point = traced();
    if (const auto i = rejectedIndex(); i >= 0)
        point = &rejected[size_t(i)];
    if (!point)
        return {};
    return valuesAt(*point);
}

bool PreviewCache::prepareFieldView() {
    if (!ok || dirty || viewNode < 0 || !compiled.hasLayer)
        return false;
    if (cachedViewNode == viewNode)
        return true;
    const auto& ids = compiled.instrToNode;
    // Accept can emit both a constant and a product. Inspect the final result.
    const auto it = std::find(ids.rbegin(), ids.rend(), viewNode);
    if (it == ids.rend()) {
        viewNode = -1;
        return false;
    }
    const size_t index = size_t(it.base() - ids.begin()) - 1;
    auto sample =
        [&](const std::vector<PreviewPoint>& points, uint32_t budget, std::vector<float>& values) {
            values.resize(points.size());
            const MarkerSample visible{points.size(), budget};
            for (size_t i = 0; i < points.size(); ++i) {
                if (!visible.includes(points[i].id))
                    continue;
                const auto v = valuesAt(points[i]);
                if (index >= v.size())
                    return false;
                values[i] = v[index];
            }
            return true;
        };
    if (!sample(accepted, MarkerSample::Accepted, acceptedField) ||
        !sample(rejected, MarkerSample::Rejected, rejectedField))
        return false;
    cachedViewNode = viewNode;
    return true;
}

std::vector<float> PreviewCache::valuesAt(const PreviewPoint& pp) {
    ::tour::DomainSample s;
    const auto* mask = paint.mask.valid() ? &paint.mask : nullptr;
    if (const auto cell = scatter.cells.find({pp.tile.x, pp.tile.z});
        useScatterCells && cell != scatter.cells.end()) {
        s = cell->second.domain().sample(pp.id);
        mask = &cell->second.paint.mask;
    } else if (domainKind == ::tour::DomainKind::Grid)
        s = grid.sample(pp.id, pp.candidate);
    else if (domainKind == ::tour::DomainKind::Heightfield)
        s = terrainDom.sample(pp.id);
    else if (domainKind == ::tour::DomainKind::PointCloud)
        s = pointCloud.sample(pp.candidate);
    else
        s = ::tour::SampleMeshSurface(mesh, pp.id);
    return ::tour::EvaluateProgram(compiled.program, s, mask);
}

MapMarkerSample PreviewCache::mapSample(float pixelsPerMetre) const {
    // At full density allow roughly four pixels between dots. Sample the
    // same stable subset for the map overlay and its hit test at every zoom.
    if (!useScatterCells || !scatter.candidatesPerCell())
        return {1.f};
    const float side = SceneScatterPreview::CellSize * pixelsPerMetre;
    return {std::min(1.f, side * side / (16.f * scatter.candidatesPerCell()))};
}

namespace {
struct MarkerHit {
    int index = -1;
    float distance2 = 7.f * 7.f;
    void consider(size_t i, glm::vec2 delta) {
        const float d2 = glm::dot(delta, delta);
        // Keep the first placement in Trace order on an exact tie, like nearby.
        if (d2 < distance2 || (index == -1 && d2 == distance2)) {
            distance2 = d2;
            index = int(i);
        }
    }
};
} // namespace

int PreviewCache::mapMarker(glm::vec2 xz, float pixelsPerMetre, glm::vec2 lo, glm::vec2 hi) const {
    if (!ok || dirty || !(pixelsPerMetre > 0.f))
        return -1;
    const auto sample = mapSample(pixelsPerMetre);
    MarkerHit hit;
    for (size_t i = 0; i < accepted.size(); ++i) {
        const auto& point = accepted[i];
        const glm::vec2 p(point.p.x, point.p.z);
        if (p.x >= lo.x && p.y >= lo.y && p.x <= hi.x && p.y <= hi.y && sample.includes(point.id))
            hit.consider(i, (p - xz) * pixelsPerMetre);
    }
    return hit.index;
}

int PreviewCache::viewportMarker(const glm::mat4& vp, glm::vec2 size, glm::vec2 pixel) const {
    if (!ok || dirty || size.x < 40 || size.y < 40 || pixel.x < 0 || pixel.y < 0 ||
        pixel.x >= size.x || pixel.y >= size.y)
        return -1;
    const MarkerSample sample{accepted.size()};
    MarkerHit hit;
    for (size_t i = 0; i < accepted.size(); ++i) {
        const auto& point = accepted[i];
        if (!sample.includes(point.id))
            continue;
        const auto uv = ProjectMarker(vp, point.p);
        if (uv && uv->x >= 0 && uv->y >= 0 && uv->x < 1 && uv->y < 1)
            hit.consider(i, *uv * size - pixel);
    }
    return hit.index;
}

const tour::EcotopeMaskData& SceneScatterPreview::overview(glm::vec2 lo, glm::vec2 hi) {
    // A display-only mask for the whole map viewport. Snap to a world
    // lattice with a gutter so small pans can reuse the same projection.
    // Cap replay work on zooming into thousands of overlapping strokes.
    const auto size = hi - lo;
    float area = 0;
    for (const auto& stamp : indexed)
        if (stamp.radius > 0 && stamp.radius <= 256)
            area += stamp.radius * stamp.radius;
    const auto pitch = std::max({.5f, size.x / 224, size.y / 224, std::sqrt(area) / 1024});
    const float step = std::exp2(std::ceil(std::log2(pitch)));
    const float quantum = 16 * step;
    const auto origin = glm::floor(lo / quantum) * quantum;
    mapPaint.update(indexed, origin, glm::vec2(kMaskIntervals * step));
    return mapPaint.mask;
}

SceneScatterPreview::Sample SceneScatterPreview::sample(glm::vec2 p) const {
    // At a closed upper world edge, take the last cell with nonzero area.
    const auto hi = indexedOrigin + indexedSize;
    const auto tile = key(glm::min(
        p,
        glm::vec2(std::nextafter(hi.x, indexedOrigin.x), std::nextafter(hi.y, indexedOrigin.y))));
    const auto it = cells.find(tile);
    if (it != cells.end()) {
        const auto& cell = it->second;
        return {tile, cell.paint.mask.Sample(0, p.x, p.y), cell.accepted, previousCount};
    }
    const auto bin = bins.find(tile);
    if (bin == bins.end())
        return {tile};

    // Query a nonresident painted tile without evicting any placements.
    // Match EcotopeMaskData::SampleTexel, including closed world edges.
    const auto base = glm::vec2(tile.first, tile.second) * CellSize;
    const auto lo = glm::max(base, indexedOrigin);
    const auto spacing = (glm::min(base + CellSize, hi) - lo) / kMaskIntervals;
    const auto grid = glm::clamp((p - lo) / spacing, 0.f, float(kMaskSide) - 1.001f);
    const glm::ivec2 first(grid);
    float taps[4]{};
    for (size_t i : bin->second)
        applyStamp(indexed[i], lo, spacing, taps, first, 2);
    const float x = grid.x - first.x, z = grid.y - first.y;
    const float mask = taps[0] * (1 - x) * (1 - z) + taps[1] * x * (1 - z) + taps[2] * (1 - x) * z +
                       taps[3] * x * z;
    return {tile, mask, 0, 0, true};
}

void SceneScatterPreview::Sample::label(char* out, size_t capacity) const {
    if (unmasked)
        std::snprintf(out, capacity, "Connect the ecotope mask to paint density.");
    else if (outsidePreview)
        std::snprintf(out,
                      capacity,
                      "Mask %.1f%%   Tile %d,%d   Outside placement preview",
                      100 * weight,
                      tile.first,
                      tile.second);
    else if (!candidates)
        std::snprintf(out, capacity, "Unpainted tile");
    else
        std::snprintf(out,
                      capacity,
                      "Mask %.1f%%   Tile %d,%d   %u/%u placed",
                      100 * weight,
                      tile.first,
                      tile.second,
                      accepted,
                      candidates);
}

std::optional<SceneScatterPreview::Sample> EditorDoc::scatterAt(glm::vec2 point) const {
    if (!preview.ok || preview.dirty || preview.compiled.terrainBind != kSceneTerrain ||
        preview.domainKind != tour::DomainKind::Heightfield)
        return {};
    if (!preview.compiled.usesPaintMask)
        return SceneScatterPreview::Sample{.unmasked = true};
    if (preview.useScatterCells)
        return preview.scatter.sample(point);
    // Undo of the first stroke keeps cells warm for redo. Never expose them.
    const auto it = paintStamps.find(active);
    if (it != paintStamps.end() && !it->second.empty())
        return {};
    return SceneScatterPreview::Sample{SceneScatterPreview::key(point)};
}

// History includes node positions. Cell generation only consumes the
// wiring, node identities and attribute values. A later stroke or undo
// after a layout change should reuse every untouched terrain tile.
static bool SamePlacementInputs(const GraphDoc& a, const GraphDoc& b) {
    if (a.links != b.links || a.nodes.size() != b.nodes.size())
        return false;
    return std::equal(
        a.nodes.begin(), a.nodes.end(), b.nodes.begin(), [](const auto& lhs, const auto& rhs) {
            const auto& x = lhs.second;
            const auto& y = rhs.second;
            return lhs.first == rhs.first && x.id == y.id && x.kind == y.kind && x.f == y.f &&
                   x.i == y.i && x.s == y.s;
        });
}

bool SceneScatterPreview::update(const smvk::terrain::TerrainHField& world,
                                 const std::vector<PaintStamp>& stamps,
                                 glm::vec2 center,
                                 const GraphDoc& graph,
                                 tour::PlacementSystem::LayerBinding layer,
                                 bool showRejected,
                                 std::vector<PreviewPoint>& accepted,
                                 std::vector<PreviewPoint>& rejected,
                                 std::vector<tour::RenderInstance>* offline,
                                 bool inputsOnly) {
    accepted.clear();
    rejected.clear();
    rebuilt = 0;
    focus = key(center);
    const auto n = layer.config.candidatesPerTile;
    if (!world.valid() || !n || n > 65536)
        return false;
    if (!previousGraph || !SamePlacementInputs(*previousGraph, graph) ||
        previousSeed != layer.program.graphSeed || previousCount != n ||
        previousRejected != showRejected) {
        cells.clear();
        previousGraph = graph;
        previousSeed = layer.program.graphSeed;
        previousCount = n;
        previousRejected = showRejected;
    }
    const auto& meta = world.meta;
    const glm::vec2 origin(meta.originX, meta.originZ);
    // A branch or undo keeps the bins for the unchanged prefix. Bin
    // indices are in paint order, so only their tails can be obsolete.
    if (origin != indexedOrigin || meta.worldSize != indexedSize) {
        bins.clear();
        indexed.clear();
    } else {
        const auto same =
            std::mismatch(indexed.begin(), indexed.end(), stamps.begin(), stamps.end()).first;
        if (same != indexed.end()) {
            indexed.erase(same, indexed.end());
            for (auto it = bins.begin(); it != bins.end();) {
                auto& bin = it->second;
                bin.erase(std::lower_bound(bin.begin(), bin.end(), indexed.size()), bin.end());
                if (bin.empty())
                    it = bins.erase(it);
                else
                    ++it;
            }
        }
    }
    indexedOrigin = origin;
    indexedSize = meta.worldSize;
    const size_t firstNew = indexed.size();
    for (size_t i = firstNew; i < stamps.size(); ++i) {
        const auto& s = stamps[i];
        if (!std::isfinite(s.x) || !std::isfinite(s.z) || !(s.radius > 0 && s.radius <= 256))
            continue;
        const glm::vec2 p(s.x, s.z);
        const auto lo = glm::max(origin, p - s.radius);
        const auto hi = glm::min(origin + meta.worldSize, p + s.radius);
        if (hi.x <= lo.x || hi.y <= lo.y)
            continue;
        const auto a = key(lo);
        // A footprint ending exactly at the boundary contributes zero
        // weight beyond it. Do not spend a preview slot on an empty cell.
        const Key b{int(std::ceil(hi.x / CellSize)) - 1, int(std::ceil(hi.y / CellSize)) - 1};
        for (int z = a.second; z <= b.second; ++z)
            for (int x = a.first; x <= b.first; ++x) {
                const auto base = glm::vec2(x, z) * CellSize;
                const auto delta =
                    p - glm::clamp(p,
                                   glm::max(origin, base),
                                   glm::min(origin + meta.worldSize, base + CellSize));
                if (glm::dot(delta, delta) < s.radius * s.radius)
                    bins[{x, z}].push_back(i);
            }
    }
    indexed.insert(indexed.end(), stamps.begin() + indexed.size(), stamps.end());
    // Offline results must be independent of preview focus and point budgets.
    // Refuse oversized jobs before reserving per-tile masks or candidates.
    if ((offline || inputsOnly) && (bins.size() > 256 || bins.size() * n > (1u << 20)))
        return false;
    limited = !offline && !inputsOnly && bins.size() > MaxCells;
    std::vector<Key> order;
    order.reserve(bins.size());
    for (const auto& [id, _] : bins)
        order.push_back(id);
    if (limited) {
        // Bound preview memory only. All stamps remain in the document.
        const auto distance = [&](Key k) {
            double x = double(k.first) - focus.first, z = double(k.second) - focus.second;
            return x * x + z * z;
        };
        std::partial_sort(order.begin(), order.begin() + MaxCells, order.end(), [&](Key a, Key b) {
            return std::pair{distance(a), a} < std::pair{distance(b), b};
        });
        order.resize(MaxCells);
        std::sort(order.begin(), order.end());
    }
    std::erase_if(cells, [&](const auto& entry) {
        return !std::binary_search(order.begin(), order.end(), entry.first);
    });
    const float spacing = layer.config.minSpacing;
    layer.config.minSpacing = 0; // one shared spacing filter across cell seams
    struct Owner {
        tour::TileID tile;
        Cell* cell;
        const std::vector<size_t>* indices;
        glm::vec2 origin, extent;
        tour::HeightfieldData heights;
        bool terrainChanged = false;
        bool updated = false;
    };
    std::vector<Owner> owners;
    owners.reserve(order.size());
    size_t dirty = 0;
    for (const auto& id : order) {
        const auto& indices = bins.at(id);
        auto& cell = cells[id];
        const glm::vec2 base = glm::vec2(id.first, id.second) * CellSize;
        const glm::vec2 lo = glm::max(origin, base);
        const glm::vec2 hi = glm::min(origin + meta.worldSize, base + CellSize);
        if (hi.x <= lo.x || hi.y <= lo.y)
            continue;
        auto& work =
            owners.emplace_back(Owner{{id.first, 0, id.second}, &cell, &indices, lo, hi - lo, {}});
        auto& heights = work.heights;
        if (!tour::HarvestWorldHeightfield(world, lo, hi, 1, heights))
            return false;
        work.terrainChanged = cell.field.heights != heights.heights ||
                              cell.field.origin != heights.origin ||
                              cell.field.spacing != heights.spacing;
        // Only a scheduling estimate. The exact prefix check in ScatterMask
        // still handles undo, redo, new baselines and replaced brush tips.
        if (work.terrainChanged || indices.back() >= firstNew)
            ++dirty;
    }

    // One writer per independent cell. Keep brush order within the cell
    // and join before the cross-cell spacing filter reads any candidates.
    const auto parts = tour::parallel::partCount(std::max<size_t>(1, dirty));
    tour::parallel::runParts(parts, [&](size_t part) {
        for (size_t j = part; j < owners.size(); j += parts) {
            auto& work = owners[j];
            auto& cell = *work.cell;
            if (!cell.paint.update(stamps, work.origin, work.extent, *work.indices) &&
                !work.terrainChanged)
                continue;
            work.updated = true;
            cell.field = std::move(work.heights);
            if (inputsOnly)
                continue;
            const auto domain = cell.domain();
            auto binding = layer;
            binding.heightfield = &domain;
            binding.ecotope = &cell.paint.mask;
            cell.points = tour::EvaluateTile(binding, work.tile, &cell.ids);
            cell.rejected.clear();
            const auto& program = binding.program;
            for (uint32_t i = 0; showRejected && i < n && cell.rejected.size() < 1500; ++i) {
                auto stable =
                    tour::MakeStableID(program.graphSeed, program.nodeId, work.tile, 0, i);
                const auto s = domain.sample(stable);
                const auto values = tour::EvaluateProgram(program, s, binding.ecotope);
                if (!tour::AcceptCandidate(
                        values[program.acceptIndex], stable, binding.config.densityScale))
                    cell.rejected.push_back({s.p,
                                             0,
                                             i,
                                             stable,
                                             work.tile,
                                             tour::QuantizeDensity(values[program.acceptIndex] *
                                                                   binding.config.densityScale)});
            }
        }
    });
    if (inputsOnly)
        return true;
    size_t total = 0;
    for (const auto& owner : owners) {
        total += owner.cell->points.size();
        rebuilt += owner.updated;
    }
    std::vector<tour::RenderInstance> all;
    std::vector<tour::StableID> ids;
    all.reserve(total);
    ids.reserve(total);
    for (size_t j = 0; j < owners.size(); ++j) {
        auto& cell = *owners[j].cell;
        cell.accepted = 0;
        const auto offset = uint32_t(j) * n;
        // Keep the originating cell through the common spacing and sort.
        for (auto point : cell.points) {
            point.customB += offset;
            all.push_back(point);
        }
        ids.insert(ids.end(), cell.ids.begin(), cell.ids.end());
        const size_t count = std::min(cell.rejected.size(), size_t(1500) - rejected.size());
        rejected.insert(rejected.end(), cell.rejected.begin(), cell.rejected.begin() + count);
    }
    if (spacing > 0 && all.size() > 1)
        tour::ApplyMinDistance(all, ids, spacing, {});
    tour::SortInstancesForDraw(all, ids);
    if (offline) {
        *offline = std::move(all);
        return true;
    }
    for (size_t i = 0; i < all.size(); ++i) {
        const auto& p = all[i];
        const auto& owner = owners[p.customB / n];
        ++owner.cell->accepted;
        accepted.push_back({p.position, p.prototypeId, p.customB % n, ids[i], owner.tile});
    }
    return true;
}

// ---- names / pins -----------------------------------------------------------
// The DG registry (editor_placement_dg.cpp) is the single source of
// truth: names, categories, pins and defaults all read from the
// registered TYPE schemas (the initialize()/addAttribute() layer).
const char* NodeKindName(NodeKind k) {
    const dg::NodeType* t = PlacementType(k);
    return t ? t->name.c_str() : "?";
}
bool MatchesNodeSearch(NodeKind kind, std::string_view label, std::string_view query) {
    if (query.empty())
        return true;
    auto fold = [](std::string_view input) {
        std::string result(input);
        for (auto& ch : result)
            if (ch >= 'A' && ch <= 'Z')
                ch = char(ch - 'A' + 'a');
        return result;
    };
    std::string terms =
        std::string(label) + " " + NodeKindName(kind) + " " + NodeKindCategory(kind);
    if (kind == NodeKind::Mul)
        terms += " multiply";
    if (kind == NodeKind::Prototypes)
        terms += " prototype collection";
    if (kind == NodeKind::EcotopeMask)
        terms += " paint mask";
    terms = fold(terms);
    while (!query.empty()) {
        const auto end = query.find_first_of(" \t");
        if (terms.find(fold(query.substr(0, end))) == std::string::npos)
            return false;
        if (end == query.npos)
            break;
        query.remove_prefix(end + 1);
    }
    return true;
}

const char* NodeKindCategory(NodeKind k) {
    const dg::NodeType* t = PlacementType(k);
    return t ? t->category.c_str() : "?";
}
uint32_t NodeKindCapabilities(NodeKind kind) {
    if (kind == NodeKind::AudioEmitter || kind == NodeKind::Soundscape ||
        kind == NodeKind::RayWorld || kind == NodeKind::Canopy || kind == NodeKind::Clouds)
        return ::tour::PlacementCapability_CPU;
    return ::tour::PlacementCapability_CPU | ::tour::PlacementCapability_GPU;
}
const char* PinTypeName(PinType t) {
    switch (t) {
    case PinType::Domain:
        return "domain";
    case PinType::Field:
        return "field";
    case PinType::Protos:
        return "protos";
    case PinType::Xform:
        return "xform";
    case PinType::Spacing:
        return "spacing";
    case PinType::Instances:
        return "instances";
    default:
        return "?";
    }
}
namespace {
dg::Channel PinChannel(PinType t) {
    switch (t) {
    case PinType::Domain:
        return dg::Channel::Domain;
    case PinType::Field:
        return dg::Channel::Field;
    case PinType::Protos:
        return dg::Channel::Protos;
    case PinType::Xform:
        return dg::Channel::Xform;
    case PinType::Spacing:
        return dg::Channel::Spacing;
    case PinType::Instances:
        return dg::Channel::Instances;
    }
    return dg::Channel::None;
}
PinType ChannelPin(dg::Channel c) {
    switch (c) {
    case dg::Channel::Domain:
        return PinType::Domain;
    case dg::Channel::Field:
        return PinType::Field;
    case dg::Channel::Protos:
        return PinType::Protos;
    case dg::Channel::Xform:
        return PinType::Xform;
    case dg::Channel::Spacing:
        return PinType::Spacing;
    case dg::Channel::Instances:
        return PinType::Instances;
    }
    return PinType::Field;
}
} // namespace
std::vector<PinDef> NodeInputs(NodeKind k) {
    std::vector<PinDef> pins;
    if (const dg::NodeType* t = PlacementType(k))
        for (const dg::AttributeDef& a : t->attrs)
            if (a.is(dg::kAttrConnectable) && !a.is(dg::kAttrOutput))
                pins.push_back({a.longName, ChannelPin(a.channel)});
    return pins;
}
std::vector<PinDef> NodeOutputs(NodeKind k) {
    std::vector<PinDef> pins;
    if (const dg::NodeType* t = PlacementType(k))
        for (const dg::AttributeDef& a : t->attrs)
            if (a.is(dg::kAttrConnectable) && a.is(dg::kAttrOutput))
                pins.push_back({a.longName, ChannelPin(a.channel)});
    return pins;
}

// ---- GraphDoc ------------------------------------------------------------------
PNode* GraphDoc::find(uint32_t id) {
    auto it = nodes.find(id);
    return it != nodes.end() ? &it->second : nullptr;
}
const PNode* GraphDoc::find(uint32_t id) const {
    auto it = nodes.find(id);
    return it != nodes.end() ? &it->second : nullptr;
}
const PLink* GraphDoc::inputLink(uint32_t node, const std::string& pin) const {
    for (const auto& [id, l] : links)
        if (l.to == node && l.toPin == pin)
            return &l;
    return nullptr;
}
uint32_t GraphDoc::allocId() {
    // Reuse the lowest free id across nodes AND links (keeps files
    // compact and ids small after deletions).
    uint32_t id = 1;
    while (nodes.contains(id) || links.contains(id))
        ++id;
    if (id >= nextId)
        nextId = id + 1;
    return id;
}
namespace {
// Defaults come from the TYPE schema (the DataBlock's declared default
// values) — the historical positional f/i/s layout, by slot.
void DefaultParams(PNode& n, size_t rows = 2) {
    const dg::NodeType* t = PlacementType(n.kind);
    if (!t)
        return;
    uint32_t nd = 0, ni = 0, ns = 0;
    for (const dg::AttributeDef& a : t->attrs) {
        if (!a.is(dg::kAttrStorable))
            continue; // pins hold no values
        switch (a.type) {
        case dg::AttrType::Double:
            if (n.f.size() <= a.slot)
                n.f.resize(a.slot + 1, 0.0f);
            n.f[a.slot] = float(a.defDouble);
            nd = std::max(nd, a.slot + 1);
            break;
        case dg::AttrType::Int:
            if (n.i.size() <= a.slot)
                n.i.resize(a.slot + 1, 0);
            n.i[a.slot] = int(a.defInt);
            ni = std::max(ni, a.slot + 1);
            break;
        case dg::AttrType::String:
            if (n.s.size() <= a.slot)
                n.s.resize(a.slot + 1);
            n.s[a.slot] = a.defString;
            ns = std::max(ns, a.slot + 1);
            break;
        }
    }
    if (n.kind == NodeKind::Prototypes) {
        // The schema describes capacity. Only active rows participate in
        // compilation, history and persistence.
        nd = uint32_t(2 + 2 * rows);
        ns = uint32_t(rows);
    }
    n.f.resize(nd);
    n.i.resize(ni);
    n.s.resize(ns);
}
} // namespace
uint32_t GraphDoc::addNode(NodeKind kind, float x, float y) {
    PNode n;
    n.id = allocId();
    n.kind = kind;
    n.pos[0] = x;
    n.pos[1] = y;
    DefaultParams(n);
    nodes[n.id] = n;
    return n.id;
}
bool GraphDoc::removeNode(uint32_t id) {
    if (!nodes.contains(id))
        return false;
    std::vector<uint32_t> dead;
    for (const auto& [lid, l] : links)
        if (l.from == id || l.to == id)
            dead.push_back(lid);
    for (uint32_t lid : dead)
        links.erase(lid);
    nodes.erase(id);
    return true;
}
uint32_t GraphDoc::addLink(uint32_t from,
                           const std::string& fromPin,
                           uint32_t to,
                           const std::string& toPin) {
    const PNode* a = find(from);
    const PNode* b = find(to);
    if (!a || !b || from == to)
        return 0;
    // Connection semantics live on PLUGS (the Maya contract): resolve
    // both endpoints through the type schemas, then validate readable/
    // writable/connectable + channel match in one place.
    const dg::NodeType* ta = PlacementType(a->kind);
    const dg::NodeType* tb = PlacementType(b->kind);
    const dg::AttributeDef* outAttr = ta ? ta->findOutput(fromPin.c_str()) : nullptr;
    const dg::AttributeDef* inAttr = tb ? tb->findInput(toPin.c_str()) : nullptr;
    if (!outAttr || !inAttr)
        return 0;
    if (!dg::CanConnect(dg::Plug{from, outAttr}, dg::Plug{to, inAttr}))
        return 0;
    if (inputLink(to, toPin))
        return 0; // inputs take one wire
    PLink l;
    l.id = allocId();
    l.from = from;
    l.fromPin = fromPin;
    l.to = to;
    l.toPin = toPin;
    links[l.id] = l;
    return l.id;
}
WireTargets::WireTargets(const GraphDoc& doc, uint32_t from, const std::string& pin)
    : graph(doc), source(from), output(pin) {
    const auto* node = graph.find(source);
    if (!node)
        return;
    for (const auto& p : NodeOutputs(node->kind))
        if (p.name == output)
            type = p.type;
    std::unordered_map<uint32_t, std::vector<uint32_t>> inputs;
    for (const auto& [id, link] : graph.links)
        inputs[link.to].push_back(link.from);
    std::vector<uint32_t> todo{source};
    while (!todo.empty()) {
        const auto id = todo.back();
        todo.pop_back();
        if (!upstream.insert(id).second)
            continue;
        if (const auto it = inputs.find(id); it != inputs.end())
            todo.insert(todo.end(), it->second.begin(), it->second.end());
    }
}

WireTargets::Hint WireTargets::hint(uint32_t target, const PinDef& input) const {
    const auto* node = graph.find(target);
    if (!node || !type || *type != input.type)
        return Hint::WrongType;
    if (upstream.contains(target))
        return Hint::Cycle;
    const auto kind = graph.find(source)->kind;
    if (kind == NodeKind::Accept && node->kind != NodeKind::Layer)
        return Hint::Terminal;
    if ((node->kind == NodeKind::Soundscape || node->kind == NodeKind::AudioEmitter) &&
        kind != NodeKind::Layer)
        return Hint::Terminal;
    const auto* old = graph.inputLink(target, input.name);
    if (!old)
        return Hint::Connect;
    return old->from == source && old->fromPin == output ? Hint::Same : Hint::Replace;
}

bool GraphDoc::removeLink(uint32_t id) {
    return links.erase(id) > 0;
}
void BuildDefaultGraph(GraphDoc& doc) {
    doc.nodes.clear();
    doc.links.clear();
    doc.nextId = 1;
    const uint32_t grid = doc.addNode(NodeKind::Grid, 20, 120);
    const uint32_t dens = doc.addNode(NodeKind::Density, 250, 60);
    const uint32_t acc = doc.addNode(NodeKind::Accept, 480, 120);
    const uint32_t layer = doc.addNode(NodeKind::Layer, 710, 120);
    const uint32_t protos = doc.addNode(NodeKind::Prototypes, 480, 280);
    const uint32_t xform = doc.addNode(NodeKind::Transform, 480, 430);
    const uint32_t spacing = doc.addNode(NodeKind::Spacing, 480, 550);
    doc.addLink(grid, "domain", layer, "domain");
    doc.addLink(dens, "out", acc, "density");
    doc.addLink(acc, "out", layer, "density");
    doc.addLink(protos, "protos", layer, "protos");
    doc.addLink(xform, "xform", layer, "xform");
    doc.addLink(spacing, "spacing", layer, "spacing");
}
void BuildCanopyGraph(GraphDoc& doc) {
    doc.nodes.clear();
    doc.links.clear();
    doc.nextId = 1;
    const auto source = doc.addNode(NodeKind::Canopy, 20, 65);
    const auto output = doc.addNode(NodeKind::RayWorld, 285, 65);
    doc.addLink(source, "instances", output, "source");
    WriteKnob(*doc.find(output), "band", 1);
    WriteKnob(*doc.find(output), "trim", .55f);
}

// ---- serialization ---------------------------------------------------------------
// Node lines speak the DG: `n <type> <attr>=<value>... | <strAttr>=<v>...`
// (attributes BY NAME, from the type schema — Maya setAttr flavor).
// Legacy positional lines (`<kindInt> <nf> <f...> <ni> <i...> | <s...>`)
// parse unchanged (slot-compatible schema keeps old files loadable).
std::string SerializeNode(const PNode& n) {
    const dg::NodeType* t = PlacementType(n.kind);
    if (!t)
        return "0 0 0"; // unknown kind: minimal legacy line
    std::string o = "n " + t->name;
    for (const auto& name : n.controls)
        o += " control=" + name;
    const bool prototypes = n.kind == NodeKind::Prototypes;
    if (prototypes)
        o += " rows=" + std::to_string(n.s.size());
    for (const dg::AttributeDef& a : t->attrs) {
        if (!a.is(dg::kAttrStorable) || a.type == dg::AttrType::String)
            continue;
        if (a.type == dg::AttrType::Double) {
            if (prototypes && a.slot >= 2 + 2 * n.s.size())
                continue;
            const float v = (a.slot < n.f.size()) ? n.f[a.slot] : float(a.defDouble);
            o += " " + std::string(a.longName) + "=" + FStr(v);
        } else {
            const int v = (a.slot < n.i.size()) ? n.i[a.slot] : int(a.defInt);
            o += " " + std::string(a.longName) + "=" + std::to_string(v);
        }
    }
    for (const dg::AttributeDef& a : t->attrs) {
        if (!a.is(dg::kAttrStorable) || a.type != dg::AttrType::String)
            continue;
        if (prototypes && a.slot >= n.s.size())
            continue;
        const std::string& v = (a.slot < n.s.size()) ? n.s[a.slot] : std::string();
        o += " | " + std::string(a.longName) + "=" + v;
    }
    return o;
}
bool ParseNode(const std::string& val, PNode& out, std::string* repaired) {
    if (repaired)
        repaired->clear();
    out.f.clear();
    out.i.clear();
    out.s.clear();
    out.controls.clear();
    // Split off |-separated pieces first (strings section).
    std::vector<std::string> parts;
    {
        size_t start = 0;
        for (;;) {
            size_t bar = val.find('|', start);
            std::string piece =
                val.substr(start, bar == std::string::npos ? std::string::npos : bar - start);
            // trim one surrounding space
            while (!piece.empty() && piece.front() == ' ')
                piece.erase(piece.begin());
            while (!piece.empty() && piece.back() == ' ')
                piece.pop_back();
            parts.push_back(piece);
            if (bar == std::string::npos)
                break;
            start = bar + 1;
        }
    }
    // ---- named form: "n <type> <attr>=<v>..." ----
    if (!parts[0].empty() && parts[0].rfind("n ", 0) == 0) {
        std::istringstream head(parts[0]);
        std::string marker, typeName;
        if (!(head >> marker >> typeName))
            return false;
        const auto kind = KindOfTypeName(typeName);
        if (!kind)
            return false;
        out.kind = *kind;
        size_t rows = 2;
        if (out.kind == NodeKind::Prototypes) {
            // Records without a count described exactly two prototypes.
            bool seen = false;
            std::string token;
            while (head >> token) {
                if (!token.starts_with("rows="))
                    continue;
                const auto* end = token.data() + token.size();
                const auto [last, error] = std::from_chars(token.data() + 5, end, rows);
                if (seen || error != std::errc{} || last != end || !rows || rows > kPrototypeRows)
                    return false;
                seen = true;
            }
        }
        DefaultParams(out, rows);
        // Numeric/typed overrides: "<attr>=<value>" tokens.
        auto applyAttr = [&](const std::string& tok) {
            const size_t eq = tok.find('=');
            if (eq == std::string::npos)
                return;
            const std::string name = tok.substr(0, eq);
            const std::string value = tok.substr(eq + 1);
            const dg::NodeType* t = PlacementType(out.kind);
            if (name == "control") {
                if (t && out.kind != NodeKind::RayWorld && t->findKnob(value) &&
                    !out.exposes(value))
                    out.controls.push_back(value);
                return;
            }
            const dg::AttributeDef* a = t ? t->findAttr(name.c_str()) : nullptr;
            if (!a || !a->is(dg::kAttrStorable))
                return; // unknown attr: forward-compat skip
            switch (a->type) {
            case dg::AttrType::Double:
                if (t->knobs.empty()) {
                    SetAttr(out, name.c_str(), StrF(value, 0.0));
                } else {
                    // Reject trailing junk as well as overflows. Keep the
                    // invalid marker until both input formats are validated.
                    float parsed = std::numeric_limits<float>::quiet_NaN();
                    try {
                        size_t consumed = 0;
                        const float v = std::stof(value, &consumed);
                        if (consumed == value.size())
                            parsed = v;
                    } catch (const std::exception&) {
                        // Handled by the same component check below.
                    }
                    SetAttr(out, name.c_str(), parsed);
                }
                break;
            case dg::AttrType::Int:
                SetAttrI(out, name.c_str(), StrI(value, 0));
                break;
            case dg::AttrType::String:
                SetAttrS(out, name.c_str(), value);
                break;
            }
        };
        {
            std::istringstream nums(parts[0]);
            std::string tok;
            nums >> tok >> tok; // "n" + type name
            while (nums >> tok)
                applyAttr(tok);
        }
        // String overrides (| pieces after the first): "<attr>=<value>".
        for (size_t k = 1; k < parts.size(); ++k)
            if (!parts[k].empty())
                applyAttr(parts[k]);
        if (out.kind == NodeKind::Prototypes &&
            (out.s.size() != rows || out.f.size() != 2 + 2 * rows))
            return false;
        return ValidateLoadedKnobs(out, repaired);
    }
    // ---- legacy positional form ----
    std::istringstream head(parts[0]);
    int kind = -1, nf = -1, ni = -1;
    if (!(head >> kind >> nf))
        return false;
    if (kind < 0 || kind >= (int)NodeKind::Count || nf < 0 || nf > 64)
        return false;
    out.kind = (NodeKind)kind;
    for (int k = 0; k < nf; ++k) {
        float v = 0;
        if (!(head >> v))
            return false;
        out.f.push_back(v);
    }
    if (!(head >> ni))
        return false;
    if (ni < 0 || ni > 8)
        return false;
    for (int k = 0; k < ni; ++k) {
        int v = 0;
        if (!(head >> v))
            return false;
        out.i.push_back(v);
    }
    for (size_t k = 1; k < parts.size(); ++k)
        out.s.push_back(parts[k]);
    return ValidateLoadedKnobs(out, repaired);
}
std::string SerializeLink(const PLink& l) {
    return std::to_string(l.from) + " " + l.fromPin + " " + std::to_string(l.to) + " " + l.toPin;
}
bool ParseLink(const std::string& val, PLink& out) {
    std::istringstream in(val);
    return (in >> out.from >> out.fromPin >> out.to >> out.toPin) ? true : false;
}
std::string SerializeGraph(const GraphDoc& doc) {
    std::string o = "N " + doc.name + "\n";
    for (const auto& [id, n] : doc.nodes) {
        o += "N " + std::to_string(id) + " " + SerializeNode(n) + "\n";
        o += "P " + std::to_string(id) + " " + FStr(n.pos[0]) + " " + FStr(n.pos[1]) + "\n";
    }
    for (const auto& [id, l] : doc.links)
        o += "L " + std::to_string(id) + " " + SerializeLink(l) + "\n";
    return o;
}
bool ParseGraph(const std::string& text, GraphDoc& out) {
    GraphDoc doc;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (line.size() < 2 || line[1] != ' ')
            continue;
        const char tag = line[0];
        const std::string rest = line.substr(2);
        if (tag == 'N' && !rest.empty() && rest[0] != ' ' && isdigit((unsigned char)rest[0])) {
            // Node line: "N <id> <nodeval>"
            std::istringstream h(rest);
            uint32_t nid = 0;
            if (!(h >> nid))
                return false;
            std::string nval;
            std::getline(h, nval);
            while (!nval.empty() && nval.front() == ' ')
                nval.erase(nval.begin());
            PNode n;
            if (!ParseNode(nval, n))
                return false;
            n.id = nid;
            doc.nodes[nid] = n;
        } else if (tag == 'N') {
            doc.name = rest;
        } else if (tag == 'P') {
            std::istringstream h(rest);
            uint32_t nid = 0;
            float x = 0, y = 0;
            if (!(h >> nid >> x >> y))
                continue; // positions are cosmetic
            auto it = doc.nodes.find(nid);
            if (it != doc.nodes.end()) {
                it->second.pos[0] = x;
                it->second.pos[1] = y;
            }
        } else if (tag == 'L') {
            std::istringstream h(rest);
            uint32_t lid = 0;
            if (!(h >> lid))
                return false;
            std::string lval;
            std::getline(h, lval);
            while (!lval.empty() && lval.front() == ' ')
                lval.erase(lval.begin());
            PLink l;
            if (!ParseLink(lval, l))
                return false;
            l.id = lid;
            doc.links[lid] = l;
        }
    }
    // Rebuild nextId past all used ids.
    uint32_t mx = 0;
    for (const auto& [id, n] : doc.nodes)
        mx = std::max(mx, id);
    for (const auto& [id, l] : doc.links)
        mx = std::max(mx, id);
    doc.nextId = mx + 1;
    out = doc;
    return true;
}

// ---- compiler ----------------------------------------------------------------------
namespace {
struct Ctx {
    const GraphDoc* doc = nullptr;
    CompileResult* out = nullptr;
    std::unordered_map<uint32_t, int> memo;  // node id -> value index
    std::unordered_map<uint32_t, bool> busy; // cycle detection
    bool emitField(uint32_t nid, int& idx) {
        auto m = memo.find(nid);
        if (m != memo.end()) {
            idx = m->second;
            return true;
        }
        if (busy[nid]) {
            out->error = std::string("cycle at '") + NodeKindName(doc->find(nid)->kind) + "'";
            return false;
        }
        const PNode* n = doc->find(nid);
        if (!n) {
            out->error = "dangling link";
            return false;
        }
        busy[nid] = true;
        const auto& F = n->f;
        auto need = [&](const std::string& pin, int& sub) {
            const PLink* l = doc->inputLink(nid, pin);
            if (!l) {
                out->error = std::string(NodeKindName(n->kind)) + ": missing '" + pin + "'";
                return false;
            }
            return emitField(l->from, sub);
        };
        ::tour::FieldInstr ins{};
        auto push = [&]() {
            idx = (int)out->program.instrs.size();
            out->program.instrs.push_back(ins);
            out->instrToNode.push_back((int)nid);
            memo[nid] = idx;
            busy[nid] = false;
            return true;
        };
        int a = 0, b = 0;
        switch (n->kind) {
        case NodeKind::Density: {
            const auto value = ReadKnobAs<float>(*n, "value");
            if (!value) {
                out->error = "Invalid density on node " + std::to_string(nid);
                return false;
            }
            ins.op = ::tour::FieldOp::Const;
            ins.params[0] = *value;
            return push();
        }
        case NodeKind::Noise: {
            const auto frequency = ReadKnobAs<float>(*n, "frequency");
            const auto offset = ReadKnobAs<Float2>(*n, "offset");
            if (!frequency || !offset) {
                out->error = "Invalid noise parameters on node " + std::to_string(nid);
                return false;
            }
            ins.op = ::tour::FieldOp::Noise2;
            ins.params[0] = *frequency;
            ins.params[1] = (*offset)[0];
            ins.params[2] = (*offset)[1];
            return push();
        }
        case NodeKind::Slope:
            ins.op = ::tour::FieldOp::SlopeMask;
            ins.params[0] = F.size() > 0 ? F[0] : 0;
            ins.params[1] = F.size() > 1 ? F[1] : 40;
            return push();
        case NodeKind::Altitude:
            ins.op = ::tour::FieldOp::AltitudeMask;
            ins.params[0] = F.size() > 0 ? F[0] : 0;
            ins.params[1] = F.size() > 1 ? F[1] : 5;
            ins.params[2] = F.size() > 2 ? F[2] : 15;
            ins.params[3] = F.size() > 3 ? F[3] : 25;
            return push();
        case NodeKind::EcotopeMask:
            // The painted ecotope weight at the sample's world XZ; the
            // channel selects the layer's ::tour::EcotopeMaskData paint plane.
            ins.op = ::tour::FieldOp::EcotopeMask;
            ins.params[0] = F.size() > 0 ? F[0] : 0;
            return push();
        case NodeKind::Add:
            ins.op = ::tour::FieldOp::Add;
            break;
        case NodeKind::Mul:
            ins.op = ::tour::FieldOp::Mul;
            break;
        case NodeKind::Min:
            ins.op = ::tour::FieldOp::Min;
            break;
        case NodeKind::Max:
            ins.op = ::tour::FieldOp::Max;
            break;
        case NodeKind::Clamp:
            ins.op = ::tour::FieldOp::Clamp01;
            break;
        case NodeKind::Invert:
            ins.op = ::tour::FieldOp::Invert;
            break;
        case NodeKind::Power:
            ins.op = ::tour::FieldOp::Power;
            ins.params[0] = F.size() > 0 ? F[0] : 2;
            break;
        case NodeKind::Smoothstep:
            ins.op = ::tour::FieldOp::Smoothstep;
            ins.params[0] = F.size() > 0 ? F[0] : 0;
            ins.params[1] = F.size() > 1 ? F[1] : 1;
            break;
        case NodeKind::Remap:
            ins.op = ::tour::FieldOp::Remap;
            for (int k = 0; k < 4; ++k)
                ins.params[k] = F.size() > (size_t)k ? F[k] : (k < 2 ? (float)k : 0);
            break;
        default:
            out->error = std::string("'") + NodeKindName(n->kind) + "' is not a field node";
            return false;
        }
        // Binary vs unary wiring.
        if (n->kind == NodeKind::Add || n->kind == NodeKind::Mul || n->kind == NodeKind::Min ||
            n->kind == NodeKind::Max) {
            if (!need("a", a) || !need("b", b))
                return false;
            ins.a = (uint32_t)a;
            ins.b = (uint32_t)b;
            return push();
        }
        if (!need("x", a))
            return false;
        ins.a = (uint32_t)a;
        return push();
    }
};
} // namespace

static ::tour::ValidationResult ValidateTopology(const GraphDoc& doc) {
    // Reuse the engine's shared structural graph validation. Placement
    // supplies its pin schemas and its own instruction compiler below;
    // other graph consumers can choose different schemas/evaluators.
    ::tour::Document topology;
    for (const auto& [id, node] : doc.nodes) {
        ::tour::Node n;
        n.id = id;
        n.type = NodeKindName(node.kind);
        for (const PinDef& p : NodeInputs(node.kind))
            n.ports.push_back({p.name, PinTypeName(p.type), ::tour::PortDirection::Input});
        for (const PinDef& p : NodeOutputs(node.kind))
            n.ports.push_back({p.name, PinTypeName(p.type), ::tour::PortDirection::Output});
        topology.nodes.emplace(id, std::move(n));
    }
    for (const auto& [id, link] : doc.links)
        topology.links.emplace(id, ::tour::Link{id, link.from, link.to, link.fromPin, link.toPin});
    return ::tour::Validate(topology);
}

uint32_t EditorDoc::placeNode(NodeKind kind, glm::vec2 at) {
    auto* graph = current();
    if (!graph || painting() || int(kind) < 0 || kind >= NodeKind::Count || !std::isfinite(at.x) ||
        !std::isfinite(at.y))
        return 0;
    pushUndo();
    const auto id = graph->addNode(kind, at.x, at.y);
    selected = int(id);
    selectedLink = -1;
    preview.dirty = true;
    return id;
}

bool EditorDoc::setFieldView(int node) {
    if (node < 0) {
        preview.viewNode = -1;
        return true;
    }
    const auto& ids = preview.compiled.instrToNode;
    if (!current() || !current()->find(uint32_t(node)) || preview.dirty || !preview.ok ||
        !preview.compiled.hasLayer || std::find(ids.begin(), ids.end(), node) == ids.end())
        return false;
    preview.viewNode = node;
    showOverlay = true;
    return true;
}

bool EditorDoc::insertField(uint32_t wireId, NodeKind kind) {
    auto* graph = current();
    if (!graph || painting() || !graph->links.contains(wireId))
        return false;
    const auto old = graph->links.at(wireId);
    const auto* src = graph->find(old.from);
    const auto* dst = graph->find(old.to);
    // Accept is the terminal sampling step. Its scale must stay directly on Layer.
    if (!src || !dst || src->kind == NodeKind::Accept)
        return false;
    if (kind != NodeKind::Slope && kind != NodeKind::Clamp && kind != NodeKind::Remap &&
        kind != NodeKind::Invert && kind != NodeKind::Power && kind != NodeKind::Smoothstep)
        return false;

    GraphDoc trial = *graph;
    trial.removeLink(wireId);
    // Find a free row near this wire without moving other branches.
    auto add = [&](NodeKind type, float x, float y) {
        for (size_t step = 0; step <= trial.nodes.size() * 3; ++step) {
            const float row = y + float(step) * 112.f;
            if (std::none_of(trial.nodes.begin(), trial.nodes.end(), [&](const auto& pair) {
                    const auto& node = pair.second;
                    const float height = 50.f + 20.f * float(NodeInputs(node.kind).size());
                    return std::abs(node.pos[0] - x) < 205.f && row < node.pos[1] + height &&
                           node.pos[1] < row + 96.f;
                }))
                return trial.addNode(type, x, row);
        }
        return uint32_t(0);
    };
    const float x = .5f * (src->pos[0] + dst->pos[0]);
    const float y = .5f * (src->pos[1] + dst->pos[1]);
    const bool slope = kind == NodeKind::Slope;
    const auto op = add(slope ? NodeKind::Mul : kind, x, y);
    if (!op || !trial.addLink(old.from, old.fromPin, op, slope ? "a" : "x") ||
        !trial.addLink(op, "out", old.to, old.toPin))
        return false;
    auto focus = op;
    if (slope) {
        focus = add(NodeKind::Slope, x - 220.f, trial.nodes.at(op).pos[1]);
        if (!focus || !trial.addLink(focus, "out", op, "b"))
            return false;
    }
    if (!ValidateTopology(trial).ok)
        return false;
    pushUndo();
    *graph = std::move(trial);
    selectedLink = -1;
    selected = int(focus);
    preview.dirty = true;
    return true;
}

KnobEdit EditorDoc::editPrototype(uint32_t node,
                                  PrototypeAction action,
                                  size_t row,
                                  Float2 params,
                                  bool firstDelta) {
    auto* graph = current();
    auto* target = graph ? graph->find(node) : nullptr;
    if (!target || target->kind != NodeKind::Prototypes || painting())
        return KnobEdit::Invalid;
    const auto count = target->s.size();
    if (!count || count > kPrototypeRows || target->f.size() != 2 + 2 * count)
        return KnobEdit::Invalid;
    if (action == PrototypeAction::Add) {
        if (count == kPrototypeRows)
            return KnobEdit::Invalid;
        pushUndo();
        target->s.push_back("Proto" + std::to_string(count));
        target->f.insert(target->f.end(), {1.f, .5f});
    } else {
        if (row >= count)
            return KnobEdit::Invalid;
        const auto offset = 2 + 2 * row;
        if (action == PrototypeAction::Remove) {
            if (count == 1)
                return KnobEdit::Invalid;
            pushUndo();
            target->s.erase(target->s.begin() + row);
            target->f.erase(target->f.begin() + offset, target->f.begin() + offset + 2);
        } else {
            const auto [weight, radius] = params;
            if (!(weight >= 0 && weight <= 100 && radius >= .05f && radius <= 32))
                return KnobEdit::Invalid;
            if (target->f[offset] == weight && target->f[offset + 1] == radius)
                return KnobEdit::Unchanged;
            if (firstDelta)
                pushUndo();
            target->f[offset] = weight;
            target->f[offset + 1] = radius;
        }
    }
    preview.dirty = true;
    return KnobEdit::Changed;
}

KnobEdit EditorDoc::bindTerrain(uint32_t node, int source) {
    auto* graph = current();
    auto* target = graph ? graph->find(node) : nullptr;
    if (!target || target->kind != NodeKind::Terrain || source < -1 || painting())
        return KnobEdit::Invalid;
    if (target->terrainSource() == source)
        return KnobEdit::Unchanged;
    pushUndo();
    if (target->i.empty())
        target->i.push_back(1);
    SetAttrI(*target, "terrainBind", source);
    preview.dirty = true;
    return KnobEdit::Changed;
}

bool PNode::exposes(const std::string& name) const {
    return std::find(controls.begin(), controls.end(), name) != controls.end();
}

bool EditorDoc::exposeKnob(uint32_t node, const std::string& name, bool enabled) {
    auto* graph = current();
    auto* target = graph ? graph->find(node) : nullptr;
    if (!target || painting() || target->kind == NodeKind::RayWorld ||
        target->exposes(name) == enabled || (enabled && !ReadKnob(*target, name)))
        return false;
    pushUndo();
    if (enabled)
        target->controls.push_back(name);
    else
        std::erase(target->controls, name);
    return true;
}

KnobEdit EditorDoc::editKnob(uint32_t node,
                             const std::string& name,
                             const KnobValue& value,
                             bool firstDelta) {
    auto* graph = current();
    auto* target = graph ? graph->find(node) : nullptr;
    if (!target || painting())
        return KnobEdit::Invalid;
    if (ReadKnob(*target, name) == value)
        return KnobEdit::Unchanged;
    PNode draft = *target;
    if (!WriteKnob(draft, name, value))
        return KnobEdit::Invalid;
    if (firstDelta)
        pushUndo();
    target->f = std::move(draft.f);
    preview.dirty = true;
    return KnobEdit::Changed;
}

bool EditorDoc::moveNode(uint32_t node, glm::vec2 at, bool firstDelta) {
    auto* graph = current();
    auto* target = graph ? graph->find(node) : nullptr;
    if (!target || painting() || !std::isfinite(at.x) || !std::isfinite(at.y) ||
        (target->pos[0] == at.x && target->pos[1] == at.y))
        return false;
    if (firstDelta)
        pushUndo();
    target->pos[0] = at.x;
    target->pos[1] = at.y;
    return true;
}

WireEdit EditorDoc::wire(uint32_t to,
                         const std::string& input,
                         uint32_t from,
                         const std::string& output) {
    auto* graph = current();
    const auto* target = graph ? graph->find(to) : nullptr;
    if (!target || painting())
        return WireEdit::InvalidPin;
    const auto pins = NodeInputs(target->kind);
    const auto pin =
        std::find_if(pins.begin(), pins.end(), [&](const PinDef& p) { return input == p.name; });
    if (pin == pins.end())
        return WireEdit::InvalidPin;
    if (from && WireTargets(*graph, from, output).hint(to, *pin) == WireTargets::Hint::Terminal)
        return WireEdit::InvalidGraph;
    const auto* old = graph->inputLink(to, input);
    if (from == 0 && !output.empty())
        return WireEdit::InvalidPin;
    if ((!old && !from) || (old && old->from == from && old->fromPin == output))
        return WireEdit::Unchanged;

    // Validate the proposed wiring with the compiler's port and cycle rules.
    // Incomplete graphs are editable. A failed drop must not remove a good
    // wire, allocate an ID in the live graph or discard the redo stack.
    GraphDoc trial = *graph;
    if (old)
        trial.removeLink(old->id);
    if (from) {
        if (!trial.addLink(from, output, to, input))
            return WireEdit::InvalidPin;
        if (!ValidateTopology(trial).ok)
            return WireEdit::InvalidGraph;
    }
    pushUndo();
    graph->links.swap(trial.links);
    graph->nextId = trial.nextId;
    selectedLink = -1;
    preview.dirty = true;
    return WireEdit::Changed;
}

bool ValidRayBundle(std::string_view stem) {
    if (stem.empty() || stem.size() > 64 ||
        stem.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") !=
            stem.npos)
        return false;
    std::string name(stem);
    for (auto& ch : name)
        if (ch >= 'a' && ch <= 'z')
            ch = char(ch - 'a' + 'A');
    return name != "AUX" && name != "NUL" && name != "CON" && name != "PRN" &&
           !(name.size() == 4 && (name.starts_with("COM") || name.starts_with("LPT")) &&
             name[3] >= '0' && name[3] <= '9');
}

KnobEdit EditorDoc::editRayBundle(uint32_t node, std::string_view stem) {
    auto* graph = current();
    auto* n = graph ? graph->find(node) : nullptr;
    if (!n || n->kind != NodeKind::RayWorld || painting() || !ValidRayBundle(stem))
        return KnobEdit::Invalid;
    if (GetAttrS(*n, "bundle") == stem)
        return KnobEdit::Unchanged;
    pushUndo();
    SetAttrS(*n, "bundle", std::string(stem));
    preview.dirty = true;
    return KnobEdit::Changed;
}

CompileResult CompileGraph(const GraphDoc& doc, uint64_t graphId) {
    CompileResult r;
    const auto validated = ValidateTopology(doc);
    if (!validated.ok) {
        r.error = "placement graph: " + validated.error;
        return r;
    }
    // Compile non-render outputs separately. The normal placement program never
    // sees their density filters, even when both branches share a Layer.
    bool hasRayNode = false;
    for (const auto& [id, n] : doc.nodes) {
        if (n.kind == NodeKind::AudioEmitter || n.kind == NodeKind::Soundscape) {
            const auto* edge = doc.inputLink(id, "source");
            const auto* src = edge ? doc.find(edge->from) : nullptr;
            if (!src || src->kind != NodeKind::Layer || edge->fromPin != "instances") {
                r.error = "Connect Layer instances to audio output " + std::to_string(id);
                return r;
            }
            const auto gain = ReadKnobAs<float>(n, "gain"), inner = ReadKnobAs<float>(n, "inner"),
                       outer = ReadKnobAs<float>(n, "outer"),
                       offset = ReadKnobAs<float>(n, "offset"),
                       density = ReadKnobAs<float>(n, "density");
            const auto row = ReadKnobAs<int>(n, "prototype"), limit = ReadKnobAs<int>(n, "limit");
            if (!gain || !inner || !outer || !offset || !density || !row || !limit ||
                *outer <= *inner || !tour::ValidPlacementSoundPath(GetAttrS(n, "sound"))) {
                r.error = "Audio needs a project WAV and an outer radius larger than inner";
                return r;
            }
            r.audioOutputs.push_back({id,
                                      n.kind == NodeKind::Soundscape,
                                      GetAttrS(n, "sound"),
                                      *gain,
                                      *inner,
                                      *outer,
                                      *offset,
                                      *density,
                                      *row,
                                      *limit});
            continue;
        }
        if (n.kind != NodeKind::RayWorld)
            continue;
        hasRayNode = true;
        const auto shape = ReadKnobAs<int>(n, "representation");
        const auto band = ReadKnobAs<int>(n, "band");
        const auto row = ReadKnobAs<int>(n, "prototype");
        const auto density = ReadKnobAs<float>(n, "density");
        const auto limit = ReadKnobAs<int>(n, "tileLimit");
        const auto trim = ReadKnobAs<float>(n, "trim");
        if (!shape || !band || !row || !density || !limit || !trim) {
            r.error = "Invalid RT world settings on node " + std::to_string(id);
            return r;
        }
        if (RayShape(*shape) == RayShape::Off || *density == 0)
            continue;
        const auto* link = doc.inputLink(id, "source");
        if (!link) {
            r.error = "Connect instances to RT world node " + std::to_string(id);
            return r;
        }
        const auto source = doc.nodes.at(link->from).kind;
        RayOutput out{id,
                      source,
                      RayShape(*shape),
                      *band != 0,
                      *row,
                      *density,
                      *limit,
                      *trim,
                      GetAttrS(n, "bundle")};
        if (out.shape == RayShape::Isosurface && !ValidRayBundle(out.bundle)) {
            r.error = "Use a project sample bundle name without a path or extension";
            return r;
        }
        for (const auto& other : r.rayOutputs)
            if (other.overlaps(out)) {
                r.error = "RT world outputs select overlapping prototype rows";
                return r;
            }
        r.rayOutputs.push_back(out);
    }
    // A standalone world-source graph has no raster layer.
    std::vector<uint32_t> layers;
    for (const auto& [id, n] : doc.nodes)
        if (n.kind == NodeKind::Layer)
            layers.push_back(id);
    if (layers.empty()) {
        if (hasRayNode) {
            r.gpuOk = false;
            r.gpuBlocker = "Offline RT world";
            r.ok = true;
            return r;
        }
        r.error = "no Layer (output) node";
        return r;
    }
    if (layers.size() > 1) {
        r.error = "more than one Layer node (MVP: one per graph)";
        return r;
    }
    r.hasLayer = true;
    const PNode& layer = doc.nodes.at(layers[0]);
    // Domain (required).
    const PLink* dl = doc.inputLink(layer.id, "domain");
    if (!dl) {
        r.error = "Layer.domain is unlinked";
        return r;
    }
    const PNode* dn = doc.find(dl->from);
    if (!dn) {
        r.error = "Layer.domain link dangles";
        return r;
    }
    if (dn->kind == NodeKind::Grid) {
        r.domainKind = ::tour::DomainKind::Grid;
        const auto origin = ReadKnobAs<Float3>(*dn, "origin");
        const auto extent = ReadKnobAs<Float2>(*dn, "extent");
        const auto cells = ReadKnobAs<Int2>(*dn, "cells");
        if (!origin || !extent || !cells) {
            r.error = "Invalid grid parameters on node " + std::to_string(dn->id);
            return r;
        }
        r.grid.origin = glm::vec3((*origin)[0], (*origin)[1], (*origin)[2]);
        r.grid.extent = glm::vec2((*extent)[0], (*extent)[1]);
        r.grid.cellsX = uint32_t((*cells)[0]);
        r.grid.cellsZ = uint32_t((*cells)[1]);
    } else if (dn->kind == NodeKind::Mesh) {
        r.domainKind = ::tour::DomainKind::MeshSurface;
        int wn = dn->i.size() > 0 ? dn->i[0] : -1;
        if (wn < 0) {
            r.error = "Mesh node has no scene node bound (use 'Use selected')";
            return r;
        }
        r.meshNode = (uint32_t)wn;
    } else if (dn->kind == NodeKind::Terrain) {
        r.domainKind = ::tour::DomainKind::Heightfield;
        const auto& F = dn->f;
        r.terrain.origin = glm::vec2(F.size() > 0 ? F[0] : 0, F.size() > 1 ? F[1] : 0);
        r.terrain.size = F.size() > 2 ? std::max(1.0f, F[2]) : 64.0f;
        r.terrain.res = F.size() > 3 ? std::clamp((uint32_t)std::max(1.0f, F[3]), 8u, 256u) : 64;
        r.terrain.height = F.size() > 4 ? std::max(0.0f, F[4]) : 8.0f;
        r.terrain.freq = F.size() > 5 ? std::max(1e-4f, F[5]) : 0.02f;
        r.terrain.seed = dn->i.size() > 0 && dn->i[0] >= 0 ? (uint64_t)(uint32_t)dn->i[0] : 1;
        r.terrainBind = uint32_t(dn->terrainSource());
    } else if (dn->kind == NodeKind::PointCloud) {
        r.domainKind = ::tour::DomainKind::PointCloud;
        r.pointStroke = dn->i.empty() ? -1 : dn->i[0];
        if (r.pointStroke < -1) {
            r.error = "PointCloud stroke index must be -1 (all) or >= 0";
            return r;
        }
    } else {
        r.error = "Layer.domain must come from Grid, Mesh, Terrain or PointCloud";
        return r;
    }
    // Density expression (Accept preferred, field auto-wrapped at scale 1).
    const PLink* yl = doc.inputLink(layer.id, "density");
    if (!yl) {
        r.error = "Layer.density is unlinked";
        return r;
    }
    const PNode* yn = doc.find(yl->from);
    if (!yn) {
        r.error = "Layer.density link dangles";
        return r;
    }
    float acceptScale = 1.0f;
    uint32_t exprRoot = yl->from;
    if (yn->kind == NodeKind::Accept) {
        acceptScale = yn->f.size() > 0 ? yn->f[0] : 1.0f;
        const PLink* al = doc.inputLink(yn->id, "density");
        if (!al) {
            r.error = "Accept.density is unlinked";
            return r;
        }
        exprRoot = al->from;
    }
    Ctx cx{&doc, &r};
    int rootIdx = 0;
    if (!cx.emitField(exprRoot, rootIdx))
        return r;
    r.program.graphSeed = 0; // filled below from Layer seed
    r.program.nodeId = 1;
    r.program.capabilities = ::tour::PlacementCapability_CPU | ::tour::PlacementCapability_GPU;
    // Fold the Accept scale into a trailing Mul (keeps one accept index).
    if (acceptScale != 1.0f) {
        ::tour::FieldInstr c = ::tour::OpConst(acceptScale);
        r.program.instrs.push_back(c);
        r.instrToNode.push_back((int)yn->id);
        ::tour::FieldInstr m;
        m.op = ::tour::FieldOp::Mul;
        m.a = (uint32_t)rootIdx;
        m.b = (uint32_t)(r.program.instrs.size() - 1);
        r.program.instrs.push_back(m);
        r.instrToNode.push_back((int)yn->id);
        rootIdx = (int)r.program.instrs.size() - 1;
    }
    r.program.acceptIndex = (uint32_t)rootIdx;
    // Prototypes (optional; kernel limit 8).
    const PLink* pl = doc.inputLink(layer.id, "protos");
    if (pl) {
        const PNode* pn = doc.find(pl->from);
        if (!pn || pn->kind != NodeKind::Prototypes) {
            r.error = "Layer.protos must come from a Prototypes node";
            return r;
        }
        size_t n = pn->s.size();
        if (pn->f.size() < 2 + 2 * n) {
            r.error = "Prototypes node is malformed";
            return r;
        }
        if (n == 0) {
            r.error = "Prototypes node needs at least one row";
            return r;
        }
        if (n > kPrototypeRows) {
            r.error = "more than 8 prototypes (GPU kernel limit)";
            return r;
        }
        r.config.slopeToRock = pn->f[0] != 0.0f;
        r.config.slopeThresholdDeg = pn->f[1];
        for (size_t k = 0; k < n; ++k) {
            ::tour::Prototype p;
            p.assetUri = pn->s[k];
            p.weight = std::max(0.0f, pn->f[2 + 2 * k]);
            p.collisionRadius = std::max(0.05f, pn->f[2 + 2 * k + 1]);
            r.prototypes.add(p);
        }
    } else {
        ::tour::Prototype p;
        p.assetUri = "Default";
        r.prototypes.add(p);
        r.warning = "no Prototypes linked: single default prototype";
    }
    for (const auto& out : r.audioOutputs)
        if (out.prototype >= int(r.prototypes.size())) {
            r.error = "Audio prototype is outside Layer.protos";
            return r;
        }
    for (const auto& out : r.rayOutputs)
        if (out.source == NodeKind::Layer && out.prototype >= int(r.prototypes.size())) {
            r.error = "RT world prototype is outside Layer.protos";
            return r;
        }
    // Transform (optional).
    const PLink* xl = doc.inputLink(layer.id, "xform");
    if (xl) {
        const PNode* xn = doc.find(xl->from);
        if (!xn || xn->kind != NodeKind::Transform) {
            r.error = "Layer.xform must come from a Transform node";
            return r;
        }
        r.config.minScale = xn->f.size() > 0 ? xn->f[0] : 0.8f;
        r.config.maxScale = xn->f.size() > 1 ? xn->f[1] : 1.2f;
        if (r.config.maxScale < r.config.minScale)
            std::swap(r.config.minScale, r.config.maxScale);
    }
    // Spacing (optional).
    const PLink* sl = doc.inputLink(layer.id, "spacing");
    if (sl) {
        const PNode* sn = doc.find(sl->from);
        if (!sn || sn->kind != NodeKind::Spacing) {
            r.error = "Layer.spacing must come from a Min Distance node";
            return r;
        }
        r.config.minSpacing = sn->f.size() > 0 ? std::max(0.0f, sn->f[0]) : 0.0f;
    }
    // Layer params: candidates + seed.
    uint32_t cands = layer.f.size() > 0 ? (uint32_t)layer.f[0] : 4096;
    r.config.candidatesPerTile = std::clamp(cands, 1u, 65536u);
    r.config.densityScale = 1.0f;
    r.seed = layer.s.size() > 0 ? StrU64(layer.s[0], 0) : 0;
    if (layer.s.empty() || layer.s[0].empty()) {
        r.error = "Layer seed is empty";
        return r;
    }
    r.usesPaintMask =
        std::any_of(r.program.instrs.begin(), r.program.instrs.end(), [](const auto& op) {
            return op.op == tour::FieldOp::EcotopeMask;
        });
    r.program.graphSeed = r.seed ^ (graphId * 0x9e3779b97f4a7c15ull);
    r.ok = true;
    r.gpuOk = true;
    return r;
}

bool EditorDoc::attachAudio(bool bed, const std::string& sound) {
    auto* g = current();
    if (!g || painting() || !tour::ValidPlacementSoundPath(sound))
        return false;
    const PNode* layer = nullptr;
    int sinks = 0;
    for (const auto& [id, n] : g->nodes) {
        if (n.kind == NodeKind::Layer) {
            if (layer)
                return false;
            layer = &n;
        }
        if (n.kind == NodeKind::AudioEmitter || n.kind == NodeKind::Soundscape)
            ++sinks;
    }
    if (!layer)
        return false;
    pushUndo();
    const auto id = g->addNode(bed ? NodeKind::Soundscape : NodeKind::AudioEmitter,
                               layer->pos[0] + 235,
                               layer->pos[1] + float(sinks) * 135);
    SetAttrS(*g->find(id), "sound", sound);
    if (!g->addLink(layer->id, "instances", id, "source")) {
        g->removeNode(id);
        return false;
    }
    selected = int(id);
    selectedLink = -1;
    return true;
}

bool EditorDoc::setAudioClip(uint32_t node, const std::string& sound) {
    auto* n = current() ? current()->find(node) : nullptr;
    if (!n || (n->kind != NodeKind::AudioEmitter && n->kind != NodeKind::Soundscape) ||
        painting() || !tour::ValidPlacementSoundPath(sound) || GetAttrS(*n, "sound") == sound)
        return false;
    pushUndo();
    SetAttrS(*n, "sound", sound);
    return true;
}

static bool HasRayOutput(const GraphDoc& doc) {
    return std::any_of(doc.nodes.begin(), doc.nodes.end(), [](const auto& entry) {
        return entry.second.kind == NodeKind::RayWorld;
    });
}

void EditorDoc::rememberRayInputs() {
    auto& saved = rayInputs.emplace();
    for (const auto& [id, doc] : graphs) {
        if (!HasRayOutput(doc))
            continue;
        saved.graphs.emplace(id, doc);
        if (const auto it = paintStamps.find(id); it != paintStamps.end() && !it->second.empty())
            saved.paint.emplace(id, it->second);
    }
    saved.paintChanged = false;
}

void EditorDoc::forgetRayInputs() {
    rayInputs.reset();
}

bool EditorDoc::rayInputsChanged() const {
    if (!rayInputs)
        return firstRayOutput().first != 0;
    const auto& saved = *rayInputs;
    size_t count = 0;
    for (const auto& [id, doc] : graphs) {
        if (!HasRayOutput(doc))
            continue;
        const auto old = saved.graphs.find(id);
        if (old == saved.graphs.end() || !SamePlacementInputs(old->second, doc))
            return true;
        ++count;
        const auto before = saved.paint.find(id);
        const auto now = paintStamps.find(id);
        const size_t size = now == paintStamps.end() ? 0 : now->second.size();
        if (size != (before == saved.paint.end() ? 0 : before->second.size()))
            return true;
    }
    if (count != saved.graphs.size())
        return true;
    // Large brush histories only need a full comparison after replacement.
    // During a drag, append, clear and cancellation are covered by sizes.
    if (!saved.paintChanged)
        saved.paintChanged =
            std::any_of(saved.paint.begin(), saved.paint.end(), [&](const auto& p) {
                return p.second != paintStamps.at(p.first);
            });
    return *saved.paintChanged;
}

RayPlan CompileRayPlan(const std::map<uint64_t, GraphDoc>& graphs) {
    RayPlan plan;
    std::vector<RayOutput> shared;
    for (const auto& [id, doc] : graphs) {
        if (!HasRayOutput(doc))
            continue;
        auto result = CompileGraph(doc, id);
        if (!result.ok) {
            plan.error = doc.name + ": " + result.error;
            return plan;
        }
        for (const auto& output : result.rayOutputs) {
            plan.measured |= output.shape == RayShape::Isosurface;
            if (output.source == NodeKind::Layer)
                continue; // Each Layer belongs to its own graph.
            for (const auto& other : shared)
                if (other.overlaps(output)) {
                    plan.error = doc.name + " duplicates a scene source in another RT graph";
                    return plan;
                }
            shared.push_back(output);
        }
        if (!result.rayOutputs.empty())
            plan.graphs.emplace(id, std::move(result.rayOutputs));
    }
    return plan;
}

// ---- EditorDoc ----------------------------------------------------------------------
GraphDoc* EditorDoc::current() {
    auto it = graphs.find(active);
    return it != graphs.end() ? &it->second : nullptr;
}
const GraphDoc* EditorDoc::current() const {
    auto it = graphs.find(active);
    return it != graphs.end() ? &it->second : nullptr;
}
uint64_t EditorDoc::addGraph(const std::string& name) {
    uint64_t id = nextGraph;
    while (graphs.contains(id))
        ++id;
    nextGraph = id + 1;
    GraphDoc doc;
    doc.name = name.empty() ? ("Scatter " + std::to_string(id)) : name;
    BuildDefaultGraph(doc);
    graphs[id] = doc;
    active = id;
    return id;
}
std::pair<uint64_t, uint32_t> EditorDoc::firstRayOutput() const {
    for (const auto& [id, graph] : graphs)
        for (const auto& [node, data] : graph.nodes)
            if (data.kind == NodeKind::RayWorld)
                return {id, node};
    return {};
}

bool EditorDoc::openRayGraph() {
    auto [id, node] = firstRayOutput();
    const bool create = !id;
    if (create) {
        pushUndo();
        addGraph("RT canopy");
        BuildCanopyGraph(*current());
        std::tie(id, node) = firstRayOutput();
    }
    active = id;
    showGraph = true;
    selected = int(node);
    selectedLink = linkFrom = -1;
    pan[0] = pan[1] = 0;
    preview.dirty = true;
    return create;
}

EditorDoc::Snapshot EditorDoc::capture() const {
    Snapshot snap{graphs, {}, active, nextGraph};
    const Snapshot* old =
        undoPos >= 0 && size_t(undoPos) < undoStack.size() ? &undoStack[undoPos] : nullptr;
    constexpr size_t blockSize = 256;
    for (const auto& [id, stamps] : paintStamps) {
        // On release the pending suffix is already visible to the preview.
        // Leave it out of the undo state without mutating the live vector.
        const size_t count = stroke && stroke->graph == id ? stroke->first : stamps.size();
        if (!count)
            continue;
        auto& dst = snap.paint[id];
        const auto* src = old && old->paint.contains(id) ? &old->paint.at(id) : nullptr;
        for (size_t i = 0; i < count; i += blockSize) {
            const auto first = stamps.begin() + i;
            const auto end = stamps.begin() + std::min(count, i + blockSize);
            if (src && dst.size() < src->size()) {
                const auto& prior = (*src)[dst.size()];
                if (std::equal(first, end, prior->begin(), prior->end())) {
                    dst.push_back(prior);
                    continue;
                }
            }
            dst.push_back(std::make_shared<const Snapshot::Block>(first, end));
        }
    }
    return snap;
}

void EditorDoc::restore(const Snapshot& snap) {
    if (rayInputs)
        rayInputs->paintChanged.reset();
    // Keep the property panel on the same node through parameter and
    // stroke edits. IDs are local to a graph and may be reused after deletion.
    if (selected >= 0) {
        const auto* graph = current();
        const auto* old = graph ? graph->find(uint32_t(selected)) : nullptr;
        const auto next = snap.graphs.find(active);
        const auto* restored =
            next == snap.graphs.end() ? nullptr : next->second.find(uint32_t(selected));
        if (snap.active != active || !old || !restored || old->kind != restored->kind)
            selected = -1;
    }
    graphs = snap.graphs;
    paintStamps.clear();
    for (const auto& [id, blocks] : snap.paint) {
        auto& dst = paintStamps[id];
        size_t count = 0;
        for (const auto& block : blocks)
            count += block->size();
        dst.reserve(count);
        for (const auto& block : blocks)
            dst.insert(dst.end(), block->begin(), block->end());
    }
    active = snap.active;
    nextGraph = snap.nextGraph;
    preview.dirty = true;
    selectedLink = linkFrom = -1;
    linkFromPin.clear();
}

void EditorDoc::pushUndo() {
    auto snap = capture();
    // Widget activation can call pushUndo before the user changes anything;
    // keep the redo branch intact for that no-op case. A real branch is
    // discarded here when its before-state differs from the current entry.
    if (undoPos >= 0 && undoPos < (int)undoStack.size() && undoStack[(size_t)undoPos] == snap)
        return;
    if (undoPos + 1 < (int)undoStack.size())
        undoStack.resize((size_t)(undoPos + 1));
    undoStack.push_back(std::move(snap));
    if (undoStack.size() > 50) {
        undoStack.erase(undoStack.begin());
        --undoPos;
    }
    undoPos = (int)undoStack.size() - 1;
}

bool EditorDoc::appendPaint(PaintStamp stamp) {
    if (!current() || (stroke && stroke->graph != active))
        return false;
    auto& stamps = paintStamps[active];
    // Stamps belong to the document. The scene preview limits resident
    // tiles separately and can evict them without losing authored dabs.
    if (!stroke)
        stroke = Stroke{active, stamps.size()};
    stamps.push_back(std::move(stamp));
    if (rayInputs)
        rayInputs->paintChanged.reset();
    preview.dirty = true;
    return true;
}

glm::vec2 EditorDoc::scatterCenter(glm::vec2 camera) {
    if (stroke && stroke->graph == active) {
        const auto& stamps = paintStamps.at(active);
        if (stamps.size() > stroke->first)
            return {stamps.back().x, stamps.back().z};
    }
    auto& anchor = preview.scatter.anchor;
    if (anchor &&
        (anchor->graph != active || anchor->cameraTile != SceneScatterPreview::key(camera)))
        anchor.reset();
    return anchor ? anchor->endpoint : camera;
}

bool EditorDoc::finishPaint(bool cancel, std::optional<glm::vec2> camera) {
    if (!stroke)
        return false;
    const auto [graph, first] = *stroke;
    auto it = paintStamps.find(graph);
    if (it == paintStamps.end() || it->second.size() <= first) {
        stroke.reset();
        return false;
    }
    if (cancel) {
        it->second.resize(first);
        preview.dirty = true;
    } else {
        pushUndo();
        undoStack.resize(size_t(undoPos + 1));
        auto& anchor = preview.scatter.anchor;
        anchor.reset();
        if (camera) {
            const auto& last = it->second.back();
            anchor = SceneScatterPreview::Anchor{
                graph, SceneScatterPreview::key(*camera), {last.x, last.z}};
        }
    }
    stroke.reset();
    return true;
}

bool EditorDoc::undo() {
    if (stroke)
        return false;
    // Capture the current state for redo if the edit has just finished.
    pushUndo();
    if (undoPos <= 0)
        return false;
    restore(undoStack[--undoPos]);
    return true;
}

bool EditorDoc::redo() {
    if (stroke || undoPos < 0 || size_t(undoPos + 1) >= undoStack.size())
        return false;
    // An edit that followed a no-op pushUndo has diverged from history.
    if (capture() != undoStack[undoPos]) {
        undoStack.resize(size_t(undoPos + 1));
        return false;
    }
    restore(undoStack[++undoPos]);
    return true;
}

// ---- EditorApp integration ----------------------------------------------------
// NOTE: EditorApp methods live in namespace editor (NOT editor::placement:
// C++ forbids defining editor::EditorApp members inside placement).
} // namespace editor::placement
