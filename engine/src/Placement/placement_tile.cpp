// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/Placement/placement_tile.h>

#include "../../shaders/placement_shared.hlsl.h"
#include <Engine/Placement/placement_replay.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <unordered_map>
#include <unordered_set>

namespace tour {
namespace {

bool Finite(float value) {
    return std::isfinite(value);
}
template <typename V> bool Finite(const V& value) {
    for (int i = 0; i < value.length(); ++i)
        if (!Finite(value[i]))
            return false;
    return true;
}
template <typename V> bool AllFinite(const V& values) {
    for (const auto& value : values)
        if (!Finite(value))
            return false;
    return true;
}

// Model matrix for transient draws is built by the caller; yaw-only here.
float SlopeDegFromNormal(const glm::vec3& n) {
    if (n.y >= 1.0f)
        return 0.0f;
    if (n.y <= 0.0f)
        return 90.0f;
    return std::acos(std::clamp(n.y, -1.0f, 1.0f)) * 57.29578f;
}

} // namespace

void PlacementSystem::registerLayer(LayerBinding layer) {
    layers_[layer.programId] = std::move(layer);
}

bool PlacementSystem::hasLayer(uint64_t programId) const {
    return layers_.find(programId) != layers_.end();
}

size_t PlacementSystem::generateTile(uint64_t programId,
                                     TileID tile,
                                     const DependencyVersions& deps) {
    uint64_t generation = 0;
    if (!GenerateTilePending(programId, tile, deps, generation))
        return 0;
    // The synchronous form publishes immediately (the result IS complete
    // when this returns; the token never goes stale in between).
    PublishActivation(TileKey{tile, programId}, generation);
    const PlacementTile* t = findTile(programId, tile);
    return t ? t->instances.size() : 0;
}

bool PlacementSystem::GenerateTilePending(uint64_t programId,
                                          TileID tile,
                                          const DependencyVersions& deps,
                                          uint64_t& generationOut) {
    generationOut = 0;
    auto it = layers_.find(programId);
    if (it == layers_.end())
        return false;
    TileKey key{tile, programId};
    PlacementTile& t = tiles_[key]; // creates on demand
    t.key = key;
    // The token contract: a Generating tile KEEPS its in-flight
    // activation token (UpdateResidency's claim) — the caller publishes
    // against THAT token and a re-activation (bumping past it) refuses
    // the stale job. Every other state (fresh, Resident-refresh, Dirty)
    // claims a NEW token.
    if (t.state != TileState::Generating)
        t.generation = ++tick_;
    t.state = TileState::Generating;
    t.deps = deps;
    t.lastAccess = tick_;
    generationOut = t.generation;
    std::vector<StableID> ids;
    t.instances = EvaluateTile(it->second, tile, &ids);
    // Sort for the instanced draw path: contiguous per-prototype runs.
    // Key (prototypeId, StableID) is fully deterministic, so regen and
    // cross-platform order agree exactly.
    SortInstancesForDraw(t.instances, ids);
    ComputeTileBounds(t);
    return true;
}

void PlacementSystem::invalidateLayer(uint64_t programId) {
    for (auto& [key, tile] : tiles_) {
        if (key.programId != programId)
            continue;
        InvalidateTileInFlight(tile);
    }
}

void PlacementSystem::invalidateAll() {
    for (auto& [key, tile] : tiles_)
        InvalidateTileInFlight(tile);
}

// Shared invalidation step. Resident tiles just go Dirty. GENERATING
// tiles need their in-flight activation token RETIRED as well: the
// running job evaluated the pre-edit state, and UpdateResidency keeps a
// Generating tile's token when the deps are unchanged — without the
// retire, the stale result would publish as fresh. Retiring (bump the
// token + mark Dirty) makes the delayed publish refuse (state/generation
// mismatch) and the next residency tick re-activate with a new token.
void PlacementSystem::InvalidateTileInFlight(PlacementTile& tile) {
    if (tile.state == TileState::Resident) {
        tile.state = TileState::Dirty;
    } else if (tile.state == TileState::Generating) {
        tile.generation = ++tick_;
        tile.state = TileState::Dirty;
    }
}

void PlacementSystem::evictBeyond(size_t maxResident, const std::vector<TileKey>& keep) {
    ++tick_;
    for (const TileKey& k : keep) {
        auto it = tiles_.find(k);
        if (it != tiles_.end())
            it->second.lastAccess = tick_;
    }
    // Collect resident candidates, oldest first.
    std::vector<std::pair<uint64_t, TileKey>> order;
    for (const auto& [key, tile] : tiles_)
        if (tile.state == TileState::Resident)
            order.emplace_back(tile.lastAccess, key);
    if (order.size() <= maxResident)
        return;
    std::sort(
        order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (size_t i = 0; i < order.size() - maxResident; ++i) {
        auto it = tiles_.find(order[i].second);
        if (it != tiles_.end()) {
            it->second.state = TileState::Evicting;
            it->second.instances.clear();
            it->second.instances.shrink_to_fit();
            tiles_.erase(it);
        }
    }
}

void PlacementSystem::pushVisibleDraws(
    uint64_t programId,
    const std::function<bool(const glm::vec3&, float)>& frustumTest,
    std::vector<TransientDraw>& out) const {
    for (const auto& [key, tile] : tiles_) {
        if (key.programId != programId || tile.state != TileState::Resident)
            continue;
        for (const RenderInstance& in : tile.instances) {
            const float radius = 0.5f * std::max(in.scale.x, std::max(in.scale.y, in.scale.z));
            if (frustumTest && !frustumTest(in.position, radius))
                continue;
            TransientDraw d;
            d.position = in.position;
            d.rotation = in.rotation;
            d.scale = in.scale;
            d.prototypeId = in.prototypeId;
            d.stableLow = in.stableLow;
            out.push_back(d);
        }
    }
}

size_t PlacementSystem::residentTileCount() const {
    size_t n = 0;
    for (const auto& [key, tile] : tiles_)
        if (tile.state == TileState::Resident)
            ++n;
    return n;
}
size_t PlacementSystem::residentInstanceCount(uint64_t programId) const {
    size_t n = 0;
    for (const auto& [key, tile] : tiles_)
        if (key.programId == programId && tile.state == TileState::Resident)
            n += tile.instances.size();
    return n;
}

const PlacementTile* PlacementSystem::findTile(uint64_t programId, TileID tile) const {
    auto it = tiles_.find(TileKey{tile, programId});
    return it != tiles_.end() ? &it->second : nullptr;
}

// ---------------------------------------------------------------------------
// World-tile residency (PR05)
// ---------------------------------------------------------------------------
void PlacementSystem::UpdateResidency(uint64_t programId,
                                      float tileSize,
                                      const glm::vec4* rects,
                                      size_t rectCount,
                                      const DependencyVersions& deps,
                                      size_t maxResidentTiles,
                                      std::vector<ActivationRequest>& out) {
    out.clear();
    if (tileSize <= 0.0f || !hasLayer(programId))
        return;
    // The half-open interest tile set (deduplicated; small — a linear
    // member test beats a hash dependency).
    std::vector<TileID> wanted;
    auto addTile = [&](TileID t) {
        for (const TileID& w : wanted)
            if (w == t)
                return;
        wanted.push_back(t);
    };
    auto hasTile = [&](TileID t) {
        for (const TileID& w : wanted)
            if (w == t)
                return true;
        return false;
    };
    for (size_t r = 0; r < rectCount; ++r) {
        const glm::vec4& rc = rects[r]; // minX, minZ, maxX, maxZ
        if (!(rc.z > rc.x) || !(rc.w > rc.y))
            continue;
        // Floor at the min, exclusive at the max (the half-open rule:
        // a max exactly on a tile boundary does NOT include the next
        // tile — neighbors never duplicate shared borders).
        const int32_t tx0 = (int32_t)std::floor(rc.x / tileSize);
        const int32_t tz0 = (int32_t)std::floor(rc.y / tileSize);
        const int32_t tx1 = (int32_t)std::ceil(rc.z / tileSize) - 1;
        const int32_t tz1 = (int32_t)std::ceil(rc.w / tileSize) - 1;
        for (int32_t tz = tz0; tz <= tz1; ++tz)
            for (int32_t tx = tx0; tx <= tx1; ++tx)
                addTile(TileID{tx, 0, tz});
    }

    // 1) Fresh interests enter Generating; stale residents (deps changed
    // OR region-invalidated Dirty) regenerate with a NEW token; tiles
    // already Generating keep their in-flight claim (a deps change OR a
    // region invalidation under them retires the claim via
    // InvalidateTileInFlight + re-activates — the older result's publish
    // refuses).
    for (const TileID& tile : wanted) {
        const TileKey key{tile, programId};
        auto it = tiles_.find(key);
        if (it == tiles_.end()) {
            PlacementTile& t = tiles_[key];
            t.key = key;
            t.state = TileState::Generating;
            t.deps = deps;
            t.generation = ++tick_;
            t.lastAccess = tick_;
            ActivationRequest req;
            req.key = key;
            req.generation = t.generation;
            req.deps = deps;
            req.regenerate = false;
            out.push_back(req);
        } else if (it->second.state == TileState::Generating) {
            // In flight. If the deps CHANGED under it, re-activate with a
            // new token — the in-flight result evaluated the old deps and
            // its publish must be refused (never publish stale contents
            // recorded as fresh).
            if (it->second.deps != deps) {
                it->second.deps = deps;
                it->second.generation = ++tick_;
                it->second.lastAccess = tick_;
                ActivationRequest req;
                req.key = key;
                req.generation = it->second.generation;
                req.deps = deps;
                req.regenerate = true;
                out.push_back(req);
            } else {
                it->second.lastAccess = ++tick_;
            }
        } else if (it->second.state == TileState::Resident && it->second.deps == deps) {
            // Resident + fresh: keep (the LRU touch below covers it).
            // Camera movement NEVER regenerates an unchanged tile.
        } else {
            // Resident-with-changed-deps, or region-Dirtied (the
            // InvalidateRegion path): regenerate with a NEW token.
            it->second.state = TileState::Generating;
            it->second.deps = deps;
            it->second.generation = ++tick_;
            it->second.lastAccess = tick_;
            ActivationRequest req;
            req.key = key;
            req.generation = it->second.generation;
            req.deps = deps;
            req.regenerate = true;
            out.push_back(req);
        }
    }

    // All requested dirty tiles have just received replacement tokens.
    // Any remaining dirty entry is outside the interest set. Retire it
    // now so it cannot retain an uncounted GPU slot or a removed canopy.
    std::erase_if(tiles_, [programId](const auto& entry) {
        return entry.first.programId == programId && entry.second.state == TileState::Dirty;
    });

    // 2) LRU-touch every resident interest tile (never evict interests).
    for (const TileID& tile : wanted) {
        auto it = tiles_.find(TileKey{tile, programId});
        if (it != tiles_.end() && it->second.state == TileState::Resident)
            it->second.lastAccess = ++tick_;
    }

    // 3) Evict beyond budget: NON-interest residents first, LRU. The
    // interest set itself is the caller's budget responsibility (it
    // derives from the camera interest — bounded by construction).
    {
        size_t kept = 0; // the interest set's residents AND in-flight
        for (const auto& [key, t] : tiles_)
            if (key.programId == programId &&
                (t.state == TileState::Resident || t.state == TileState::Generating) &&
                hasTile(key.tile))
                ++kept;
        size_t nonInterest = 0;
        for (const auto& [key, t] : tiles_)
            if (key.programId == programId && t.state == TileState::Resident && !hasTile(key.tile))
                ++nonInterest;
        size_t toDrop =
            kept + nonInterest > maxResidentTiles ? kept + nonInterest - maxResidentTiles : 0;
        if (toDrop > 0) {
            std::vector<std::pair<uint64_t, TileKey>> order;
            order.reserve(nonInterest);
            for (const auto& [key, t] : tiles_)
                if (key.programId == programId && t.state == TileState::Resident &&
                    !hasTile(key.tile))
                    order.emplace_back(t.lastAccess, key);
            std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) {
                return a.first < b.first;
            });
            for (size_t i = 0; i < order.size() && toDrop > 0; ++i) {
                auto it = tiles_.find(order[i].second);
                if (it != tiles_.end()) {
                    tiles_.erase(it);
                    --toDrop;
                }
            }
        }
    }
}

void PlacementSystem::ForgetTile(const TileKey& key) {
    tiles_.erase(key);
}

void PlacementSystem::InvalidateRegion(uint64_t programId,
                                       float tileSize,
                                       const glm::vec2& rectMin,
                                       const glm::vec2& rectMax,
                                       float haloMeters) {
    if (tileSize <= 0.0f)
        return;
    // The rect + halo (the cross-boundary influence: a min-spacing
    // winner or a central-difference normal reading a neighbour's edge
    // data), then the same half-open walk.
    const glm::vec2 mn = rectMin - glm::vec2(haloMeters);
    const glm::vec2 mx = rectMax + glm::vec2(haloMeters);
    const int32_t tx0 = (int32_t)std::floor(mn.x / tileSize);
    const int32_t tz0 = (int32_t)std::floor(mn.y / tileSize);
    const int32_t tx1 = (int32_t)std::ceil(mx.x / tileSize) - 1;
    const int32_t tz1 = (int32_t)std::ceil(mx.y / tileSize) - 1;
    for (int32_t tz = tz0; tz <= tz1; ++tz)
        for (int32_t tx = tx0; tx <= tx1; ++tx) {
            auto it = tiles_.find(TileKey{TileID{tx, 0, tz}, programId});
            if (it != tiles_.end())
                InvalidateTileInFlight(it->second);
        }
}

bool PlacementSystem::PublishActivation(const TileKey& key, uint64_t generation) {
    auto it = tiles_.find(key);
    if (it == tiles_.end())
        return false; // dropped while running
    PlacementTile& t = it->second;
    // The stale-token refusal: a newer activation took the tile (or it
    // was invalidated + re-activated) while this job ran — drop the
    // result; the next residency tick regenerates with the fresh deps.
    if (t.state != TileState::Generating || t.generation != generation)
        return false;
    t.state = TileState::Resident;
    t.lastAccess = ++tick_;
    return true;
}

bool PlacementSystem::CancelActivation(const TileKey& key,
                                       uint64_t generation,
                                       bool revertToDirty) {
    auto it = tiles_.find(key);
    if (it == tiles_.end())
        return false;
    PlacementTile& t = it->second;
    if (t.state != TileState::Generating || t.generation != generation)
        return false; // published / stale under a newer token: stands
    if (revertToDirty) {
        // The tile had content (a regeneration was deferred): keep the
        // current contents serving and re-emit the activation next tick.
        t.state = TileState::Dirty;
    } else {
        tiles_.erase(it); // fresh: nothing existed; re-request clean
    }
    return true;
}

static std::vector<RenderInstance> EvaluateTileImpl(const PlacementSystem::LayerBinding& layer,
                                                    TileID tile,
                                                    std::vector<StableID>* idsOut,
                                                    const PlacementFieldPlan* plan,
                                                    PlacementReplay::Rotation rotation) {
    std::vector<float> scratch(plan ? plan->ScalarCount() : 0);
    const bool scheduleTerrain = plan && layer.domainKind == DomainKind::Heightfield &&
                                 layer.heightfield && layer.heightfield->field && !layer.spline;
    std::vector<RenderInstance> accepted;
    std::vector<StableID> acceptedIds;
    const uint32_t n = layer.domainKind == DomainKind::PointCloud && layer.pointCloud
                           ? layer.pointCloud->pointCount()
                           : layer.config.candidatesPerTile;
    accepted.reserve(n / 4);
    acceptedIds.reserve(n / 4);

    for (uint32_t i = 0; i < n; ++i) {
        StableID id = MakeStableID(layer.program.graphSeed, layer.program.nodeId, tile, 0, i);
        DomainSample s;
        float yaw = YawFromId(id);
        switch (layer.domainKind) {
        case DomainKind::Grid:
            if (!layer.grid)
                continue;
            s = layer.grid->sample(id, i);
            break;
        case DomainKind::MeshSurface:
            if (!layer.mesh)
                continue;
            s = SampleMeshSurface(*layer.mesh, id);
            break;
        case DomainKind::Heightfield:
            if (!layer.heightfield)
                continue;
            if (layer.spline && layer.spline->settings().area) {
                s = layer.heightfield->sample(id);
                s.p.y += layer.spline->settings().lift;
            } else if (layer.spline) {
                auto key = MakeStableID(layer.program.graphSeed, layer.program.nodeId, {}, 0, i);
                if (!layer.spline->sample(
                        *layer.heightfield, Random02Of(key, RandomChannel::Position), i, n, s, yaw))
                    continue;
            } else if (scheduleTerrain) {
                const auto& hf = *layer.heightfield;
                const Random02 j = Random02Of(id, RandomChannel::Position);
                const float x = hf.extentMin.x + j.x * (hf.extentMax.x - hf.extentMin.x);
                const float z = hf.extentMin.y + j.y * (hf.extentMax.y - hf.extentMin.y);
                s.p = {x, plan->NeedsHeight() ? hf.field->sampleHeight(x, z) : 0.f, z};
                if (plan->NeedsNormal())
                    s.n = hf.field->sampleNormal(x, z);
            } else
                s = layer.heightfield->sample(id);
            break;
        case DomainKind::PointCloud:
            if (!layer.pointCloud || !(layer.pointCloud->tile == tile) ||
                !layer.pointCloud->valid() || i >= layer.pointCloud->pointCount())
                continue;
            s = layer.pointCloud->sample(i);
            break;
        }
        if (!layer.program.valid())
            continue;
        float density =
            plan ? EvaluatePlannedField(*plan, s, layer.ecotope, scratch.data(), scratch.size())
                 : EvaluateProgram(layer.program, s, layer.ecotope)[layer.program.acceptIndex];
        if (layer.spline && layer.domainKind == DomainKind::Heightfield)
            density *= layer.spline->coverage(*layer.heightfield, {s.p.x, s.p.z});
        if (!AcceptCandidate(density, id, layer.config.densityScale))
            continue;

        if (scheduleTerrain) {
            const auto& field = *layer.heightfield->field;
            if (!plan->NeedsHeight())
                s.p.y = field.sampleHeight(s.p.x, s.p.z);
            if (!plan->NeedsNormal() && layer.config.slopeToRock && layer.prototypes.size() > 1)
                s.n = field.sampleNormal(s.p.x, s.p.z);
        }

        // Prototype: weighted pick on VARIANT, optional slope-to-rock rule.
        uint32_t proto = 0;
        if (!layer.prototypes.empty()) {
            float r = Random01(id, RandomChannel::Variant);
            proto = layer.prototypes.select(r).value_or(0);
            if (layer.config.slopeToRock && layer.prototypes.size() > 1)
                proto = SelectBySlope(layer.prototypes,
                                      SlopeDegFromNormal(s.n),
                                      layer.config.slopeThresholdDeg,
                                      proto,
                                      1);
        }
        RenderInstance in;
        in.position = s.p;
        if (rotation == PlacementReplay::Rotation::FieldShader) {
            const auto yw = placement_shared::PlacementHeightfieldYaw(yaw);
            in.rotation = {0.f, yw.x, 0.f, yw.y};
        } else {
            in.rotation = QuatFromYaw(yaw);
        }
        float sc = UniformScaleFromId(id, layer.config.minScale, layer.config.maxScale);
        in.scale = glm::vec3(sc);
        in.prototypeId = proto;
        in.stableLow = id.w[0];
        in.customB = i; // candidate index: GPU constraint passes recompute IDs
        accepted.push_back(in);
        acceptedIds.push_back(id);
    }

    if (layer.config.minSpacing > 0.0f && accepted.size() > 1)
        ApplyMinDistance(
            accepted, acceptedIds, layer.config.minSpacing, ConstraintVolumeForLayer(layer));
    if (idsOut)
        *idsOut = acceptedIds;
    return accepted;
}

std::vector<RenderInstance> EvaluateTile(const PlacementSystem::LayerBinding& layer,
                                         TileID tile,
                                         std::vector<StableID>* idsOut) {
    // A heightfield brush preview can regenerate several thousand samples
    // per changed tile. Reuse the replay scheduler's scratch and defer terrain
    // samples until acceptance when density needs only the paint mask.
    // Keep the reference path for programs the scheduler cannot represent.
    PlacementFieldPlan plan;
    const bool schedule =
        layer.domainKind == DomainKind::Heightfield && !layer.spline &&
        plan.Compile(layer.program, layer.ecotope ? layer.ecotope->channels : 0) ==
            PlacementFieldPlan::Error::None;
    return EvaluateTileImpl(
        layer, tile, idsOut, schedule ? &plan : nullptr, PlacementReplay::Rotation::Native);
}

std::optional<PlacementReplay> PlacementReplay::Capture(const PlacementSystem::LayerBinding& src,
                                                        TileID tile,
                                                        Rotation rotation) {
    if (rotation == Rotation::FieldShader &&
        (src.domainKind != DomainKind::Heightfield || src.spline))
        return std::nullopt;
    PlacementReplay copy;
    copy.rotation_ = rotation;
    copy.tile_ = tile;
    if (copy.plan_.Compile(src.program, src.ecotope ? src.ecotope->channels : 0) !=
        PlacementFieldPlan::Error::None)
        return std::nullopt;
    const auto& cfg = src.config;
    if (!Finite(cfg.densityScale) || !Finite(cfg.minSpacing) || cfg.minSpacing < 0 ||
        !Finite(cfg.minScale) || !Finite(cfg.maxScale) || !Finite(cfg.slopeThresholdDeg) ||
        !Finite(src.prototypes.totalWeight()) ||
        (src.spline && src.domainKind != DomainKind::Heightfield))
        return std::nullopt;
    copy.layer_.programId = src.programId;
    copy.layer_.program = src.program;
    copy.layer_.domainKind = src.domainKind;
    copy.layer_.prototypes = src.prototypes;
    copy.layer_.config = src.config;
    auto spacingValid = [](glm::vec2 s) {
        return s.x > 0 && s.y > 0 && std::isfinite(s.x) && std::isfinite(s.y);
    };
    // Bilinear sampling reads base and base+1. For very large planes
    // the float upper clamp can round to the last texel itself.
    auto sampleable = [](uint32_t n) {
        return n >= 2 && double(float(n) - 1.001f) < double(n - 1);
    };
    // Match ConstraintVolumeForLayer's float divisions before rounding.
    // The volume dimensions are uint32 and the linear cell key is int64.
    auto fitsVolume = [&](glm::vec2 extent, float height, uint32_t yPad) {
        if (!cfg.minSpacing)
            return true;
        const float x = extent.x / cfg.minSpacing, y = height / cfg.minSpacing,
                    z = extent.y / cfg.minSpacing;
        if (!(x < 0x1p32f && y < 0x1p32f && z < 0x1p32f))
            return false;
        return (uint64_t(x) + 2) <= uint64_t(INT64_MAX) / (uint64_t(y) + yPad) / (uint64_t(z) + 2);
    };
    auto fitsUnbounded = [&](const auto& positions) {
        if (cfg.minSpacing)
            for (const auto& p : positions)
                for (int i = 0; i < 3; ++i)
                    if (!(std::abs(p[i] / cfg.minSpacing) < 0x1p63f))
                        return false;
        return true;
    };
    if (src.ecotope) {
        if (!sampleable(src.ecotope->width) || !sampleable(src.ecotope->height) ||
            !src.ecotope->valid() || !spacingValid(src.ecotope->spacing) ||
            !Finite(src.ecotope->origin) || !AllFinite(src.ecotope->weights) ||
            src.ecotope->weights.size() / src.ecotope->channels !=
                size_t(src.ecotope->width) * src.ecotope->height)
            return std::nullopt;
        copy.mask_ = *src.ecotope;
    }
    switch (src.domainKind) {
    case DomainKind::Grid:
        if (!src.grid || !src.grid->cellCount() || !Finite(src.grid->origin) ||
            !spacingValid(src.grid->extent) || !fitsVolume(src.grid->extent, 128.f, 2) ||
            uint64_t(src.grid->cellsX) * src.grid->cellsZ > UINT32_MAX)
            return std::nullopt;
        copy.grid_ = *src.grid;
        break;
    case DomainKind::MeshSurface:
        if (!src.mesh || !src.mesh->triangleCount() || src.mesh->indices.size() % 3 ||
            src.mesh->triangleCount() > UINT32_MAX || !AllFinite(src.mesh->positions) ||
            !fitsUnbounded(src.mesh->positions) || !AllFinite(src.mesh->normals) ||
            !AllFinite(src.mesh->uvs) ||
            ((!src.mesh->aliasProb.empty() || !src.mesh->aliasIndex.empty()) &&
             !src.mesh->hasAlias()))
            return std::nullopt;
        for (auto index : src.mesh->indices)
            if (index >= src.mesh->positions.size() ||
                (!src.mesh->normals.empty() && index >= src.mesh->normals.size()) ||
                (!src.mesh->uvs.empty() && index >= src.mesh->uvs.size()))
                return std::nullopt;
        if (src.mesh->hasAlias()) {
            if (src.mesh->aliasIndex.size() != src.mesh->triangleCount())
                return std::nullopt;
            for (float prob : src.mesh->aliasProb)
                if (!(prob >= 0.f && prob <= 1.f))
                    return std::nullopt;
            for (auto index : src.mesh->aliasIndex)
                if (index >= src.mesh->triangleCount())
                    return std::nullopt;
        }
        copy.mesh_ = *src.mesh;
        break;
    case DomainKind::PointCloud:
        if (!src.pointCloud || !src.pointCloud->valid() || !(src.pointCloud->tile == tile) ||
            src.pointCloud->positions.size() > UINT32_MAX ||
            !AllFinite(src.pointCloud->positions) || !fitsUnbounded(src.pointCloud->positions) ||
            !AllFinite(src.pointCloud->normals))
            return std::nullopt;
        copy.points_ = *src.pointCloud;
        break;
    case DomainKind::Heightfield:
        if (!src.heightfield || !src.heightfield->field || !src.heightfield->field->valid() ||
            !sampleable(src.heightfield->field->width) ||
            !sampleable(src.heightfield->field->height) ||
            !spacingValid(src.heightfield->field->spacing) ||
            !Finite(src.heightfield->field->origin) ||
            !AllFinite(src.heightfield->field->heights) ||
            !spacingValid(src.heightfield->extentMax - src.heightfield->extentMin))
            return std::nullopt;
        if (cfg.minSpacing) {
            const auto& samples = src.heightfield->field->heights;
            auto [lo, hi] = std::minmax_element(samples.begin(), samples.end());
            if (!fitsVolume(src.heightfield->extentMax - src.heightfield->extentMin, *hi - *lo, 3))
                return std::nullopt;
        }
        copy.domain_ = *src.heightfield;
        copy.domain_.field = nullptr;
        copy.heights_ = *src.heightfield->field;
        if (src.spline) {
            if (!src.spline->valid())
                return std::nullopt;
            copy.spline_ = *src.spline;
        }
        break;
    default:
        return std::nullopt;
    }
    return copy;
}

// PLR1: five little-endian header words followed by 16 words per survivor.
// Include the full ID, omit redundant stableLow and all ABI padding.
static void EncodePlacementReplay(PlacementReplayResult& result, TileID tile) {
    SortInstancesForDraw(result.instances, result.ids);
    auto& bytes = result.bytes;
    bytes.reserve(20 + 64 * result.instances.size());
    auto word = [&](uint32_t x) {
        for (unsigned shift = 0; shift < 32; shift += 8)
            bytes.push_back(uint8_t(x >> shift));
    };
    auto scalar = [&](float x) { word(x == 0.f ? 0u : std::bit_cast<uint32_t>(x)); };
    word(0x31524c50u);
    word(uint32_t(tile.x));
    word(uint32_t(tile.y));
    word(uint32_t(tile.z));
    word(uint32_t(result.instances.size()));
    for (size_t i = 0; i < result.instances.size(); ++i) {
        const auto& row = result.instances[i];
        for (auto lane : result.ids[i].w)
            word(lane);
        word(row.prototypeId);
        word(row.customB);
        for (int k = 0; k < 3; ++k)
            scalar(row.position[k]);
        for (int k = 0; k < 4; ++k)
            scalar(row.rotation[k]);
        for (int k = 0; k < 3; ++k)
            scalar(row.scale[k]);
    }
}

PlacementReplayResult PlacementReplay::Run(Backend backend) const {
    // Bind only local views. Copies, moves and concurrent replay never
    // retain pointers into the original layer or a previous snapshot.
    auto binding = layer_;
    auto hf = domain_;
    hf.field = &heights_;
    binding.grid = &grid_;
    binding.mesh = &mesh_;
    binding.pointCloud = &points_;
    binding.heightfield = &hf;
    binding.ecotope = mask_.valid() ? &mask_ : nullptr;
    binding.spline = spline_ ? &*spline_ : nullptr;
    PlacementReplayResult result;
    result.instances = EvaluateTileImpl(
        binding, tile_, &result.ids, backend == Backend::Scheduled ? &plan_ : nullptr, rotation_);
    EncodePlacementReplay(result, tile_);
    return result;
}

std::optional<std::vector<uint8_t>> PlacementReplay::EncodeReadback(const RenderInstance* survivors,
                                                                    size_t survivorCount,
                                                                    uint32_t overflow) const {
    const uint32_t count = layer_.domainKind == DomainKind::PointCloud
                               ? points_.pointCount()
                               : layer_.config.candidatesPerTile;
    if (overflow || survivorCount > count || (survivorCount && !survivors))
        return std::nullopt;
    PlacementReplayResult result;
    std::unordered_set<uint32_t> seen;
    result.ids.reserve(survivorCount);
    result.instances.reserve(survivorCount);
    for (size_t i = 0; i < survivorCount; ++i) {
        const auto& row = survivors[i];
        if (row.prototypeId >= std::max<size_t>(1, layer_.prototypes.size()) ||
            !Finite(row.position) || !Finite(row.rotation) || !Finite(row.scale))
            return std::nullopt;
        if (row.rootGrade || row.customB >= count || !seen.insert(row.customB).second)
            return std::nullopt;
        auto id =
            MakeStableID(layer_.program.graphSeed, layer_.program.nodeId, tile_, 0, row.customB);
        if (row.stableLow != id.w[0])
            return std::nullopt;
        result.ids.push_back(id);
        result.instances.push_back(row);
    }
    EncodePlacementReplay(result, tile_);
    return std::move(result.bytes);
}

ConstraintVolume ConstraintVolumeForLayer(const PlacementSystem::LayerBinding& layer) {
    ConstraintVolume vol;
    vol.spacing = layer.config.minSpacing;
    if (!(vol.spacing > 0.0f) || !std::isfinite(vol.spacing))
        return vol;
    // Constraint volume covers the tile that spawned these candidates.
    // Grid candidates live in [grid.origin, +extent]; mesh candidates
    // may overshoot and skip via the out-of-volume rule (same on GPU).
    if (layer.domainKind == DomainKind::Grid && layer.grid) {
        vol.origin =
            glm::vec3(layer.grid->origin.x, layer.grid->origin.y - 64.0f, layer.grid->origin.z);
        vol.dimX = (uint32_t)(layer.grid->extent.x / vol.spacing) + 2;
        vol.dimY = (uint32_t)(128.0f / vol.spacing) + 2;
        vol.dimZ = (uint32_t)(layer.grid->extent.y / vol.spacing) + 2;
    } else if (layer.domainKind == DomainKind::Heightfield && layer.heightfield &&
               layer.heightfield->field && layer.heightfield->field->valid()) {
        // Bound Y from the ACTUAL height samples, not an arbitrary [-64,64]
        // band. This permits GPU min-distance for flat/rolling terrain even
        // at 1-2m spacing and never excludes a sampled candidate height.
        // The CPU oracle shares this exact volume and cell ownership.
        const HeightfieldData& hf = *layer.heightfield->field;
        float lo = hf.heights[0], hi = hf.heights[0];
        for (size_t i = 1; i < hf.heights.size(); ++i) {
            if (hf.heights[i] < lo)
                lo = hf.heights[i];
            if (hf.heights[i] > hi)
                hi = hf.heights[i];
        }
        const glm::vec2 emin = layer.heightfield->extentMin;
        const glm::vec2 emax = layer.heightfield->extentMax;
        const float lift = layer.spline ? layer.spline->settings().lift : 0;
        vol.origin = glm::vec3(emin.x, lo + lift - vol.spacing, emin.y);
        vol.dimX = (uint32_t)((emax.x - emin.x) / vol.spacing) + 2;
        vol.dimY = (uint32_t)((hi - lo) / vol.spacing) + 3;
        vol.dimZ = (uint32_t)((emax.y - emin.y) / vol.spacing) + 2;
    }
    return vol;
}

namespace {
// 3D cell key for the min-distance spatial hash.
struct CellKey {
    int32_t x, y, z;
    bool operator==(const CellKey& o) const {
        return x == o.x && y == o.y && z == o.z;
    }
};
struct CellKeyHash {
    size_t operator()(const CellKey& k) const {
        uint32_t h = SplitMix32((uint32_t)k.x + 0x9e3779b9u);
        h = HashMix32(h, (uint32_t)k.y);
        h = HashMix32(h, (uint32_t)k.z);
        return (size_t)h;
    }
};
} // namespace

void ApplyMinDistance(std::vector<RenderInstance>& instances,
                      std::vector<StableID>& ids,
                      float spacing,
                      const ConstraintVolume& volume) {
    if (instances.empty() || spacing <= 0.0f)
        return;
    const size_t n = instances.size();
    const bool bounded =
        volume.dimX > 0 && volume.dimY > 0 && volume.dimZ > 0 && volume.spacing > 0.0f;
    const float cs = bounded ? volume.spacing : spacing;

    struct EKey {
        int64_t a, b, c;
        bool operator==(const EKey& o) const {
            return a == o.a && b == o.b && c == o.c;
        }
    };
    struct EKeyHash {
        size_t operator()(const EKey& k) const {
            uint32_t h = SplitMix32((uint32_t)(k.a & 0xFFFFFFFF) + 0x9e3779b9u);
            h = HashMix32(h, (uint32_t)(k.b & 0xFFFFFFFF));
            h = HashMix32(h, (uint32_t)(k.c & 0xFFFFFFFF));
            return (size_t)h;
        }
    };

    // Volume-cell coords of p; false when outside a bounded volume.
    // Unbounded volumes use absolute spacing-sized cells instead.
    auto volCell = [&](const glm::vec3& p, int64_t& ox, int64_t& oy, int64_t& oz) -> bool {
        if (!bounded) {
            ox = (int64_t)std::floor(p.x / cs);
            oy = (int64_t)std::floor(p.y / cs);
            oz = (int64_t)std::floor(p.z / cs);
            return true;
        }
        ox = (int64_t)std::floor((p.x - volume.origin.x) / volume.spacing);
        oy = (int64_t)std::floor((p.y - volume.origin.y) / volume.spacing);
        oz = (int64_t)std::floor((p.z - volume.origin.z) / volume.spacing);
        return ox >= 0 && oy >= 0 && oz >= 0 && ox < (int64_t)volume.dimX &&
               oy < (int64_t)volume.dimY && oz < (int64_t)volume.dimZ;
    };
    // Elector key from cell coords: volume-linear when bounded (exact for
    // any origin alignment), raw coords otherwise.
    auto keyFor = [&](int64_t ix, int64_t iy, int64_t iz) -> EKey {
        if (bounded)
            return EKey{(iz * (int64_t)volume.dimY + iy) * (int64_t)volume.dimX + ix, 0, 0};
        return EKey{ix, iy, iz};
    };

    // Phase 1 — elect: per key, argmax (priority, tie -> smaller index).
    std::unordered_map<EKey, size_t, EKeyHash> winner;
    winner.reserve(n * 2);
    std::vector<uint8_t> inVolume(n, 1);
    std::vector<int64_t> coX(n, 0), coY(n, 0), coZ(n, 0);
    for (size_t i = 0; i < n; ++i) {
        int64_t ix, iy, iz;
        if (!volCell(instances[i].position, ix, iy, iz)) {
            inVolume[i] = 0;
            continue;
        }
        coX[i] = ix;
        coY[i] = iy;
        coZ[i] = iz;
        EKey k = keyFor(ix, iy, iz);
        auto it = winner.find(k);
        if (it == winner.end()) {
            winner[k] = i;
        } else {
            size_t j = it->second;
            uint64_t pi = PriorityOf(ids[i]), pj = PriorityOf(ids[j]);
            if (pi > pj || (pi == pj && i < j))
                it->second = i;
        }
    }
    // Phase 2 — kill vs the winner snapshot (order-free: reads never
    // observe concurrent writes, so any thread order agrees bit-exactly).
    std::vector<uint8_t> alive(n, 0);
    for (auto& [k, idx] : winner)
        alive[idx] = 1;
    const float minD2 = spacing * spacing;
    std::vector<size_t> order;
    order.reserve(winner.size());
    for (auto& [k, idx] : winner)
        order.push_back(idx);
    std::sort(order.begin(), order.end()); // deterministic traversal only
    for (size_t idx : order) {
        // Neighbourhood walk in cell-COORDINATE space: any conflicting
        // partner (dist < spacing <= cell size) is at most one cell away
        // per axis, whatever the volume alignment. Bounded neighbours get
        // bounds-checked (outside -> no winner there).
        for (int dx = -1; dx <= 1; ++dx)
            for (int dy = -1; dy <= 1; ++dy)
                for (int dz = -1; dz <= 1; ++dz) {
                    int64_t nx = coX[idx] + dx, ny = coY[idx] + dy, nz = coZ[idx] + dz;
                    if (bounded && (nx < 0 || ny < 0 || nz < 0 || nx >= (int64_t)volume.dimX ||
                                    ny >= (int64_t)volume.dimY || nz >= (int64_t)volume.dimZ))
                        continue;
                    auto it = winner.find(keyFor(nx, ny, nz));
                    if (it == winner.end() || it->second == idx)
                        continue;
                    size_t j = it->second;
                    glm::vec3 d = instances[idx].position - instances[j].position;
                    if (glm::dot(d, d) < minD2) {
                        uint64_t pi = PriorityOf(ids[idx]), pj = PriorityOf(ids[j]);
                        if (pj > pi || (pj == pi && j < idx)) {
                            alive[idx] = 0;
                            goto nextCand;
                        }
                    }
                }
    nextCand:;
    }
    // Compact: survivors plus out-of-volume skips, ascending index order.
    // ids compact in parallel so they stay aligned with instances.
    std::vector<RenderInstance> kept;
    kept.reserve(n);
    std::vector<StableID> keptIds;
    keptIds.reserve(n);
    for (size_t i = 0; i < n; ++i)
        if (alive[i] || !inVolume[i]) {
            kept.push_back(instances[i]);
            keptIds.push_back(ids[i]);
        }
    instances.swap(kept);
    ids.swap(keptIds);
}

void SortInstancesForDraw(std::vector<RenderInstance>& instances, std::vector<StableID>& ids) {
    const size_t n = instances.size();
    if (n < 2 || ids.size() != n)
        return;
    std::vector<size_t> order(n);
    for (size_t i = 0; i < n; ++i)
        order[i] = i;
    auto less = [&](size_t a, size_t b) {
        if (instances[a].prototypeId != instances[b].prototypeId)
            return instances[a].prototypeId < instances[b].prototypeId;
        for (int w = 0; w < 4; ++w)
            if (ids[a].w[w] != ids[b].w[w])
                return ids[a].w[w] < ids[b].w[w];
        return instances[a].customB < instances[b].customB;
    };
    std::sort(order.begin(), order.end(), less);
    std::vector<RenderInstance> si;
    si.reserve(n);
    std::vector<StableID> sj;
    sj.reserve(n);
    for (size_t k : order) {
        si.push_back(instances[k]);
        sj.push_back(ids[k]);
    }
    instances.swap(si);
    ids.swap(sj);
}

void ComputeTileBounds(PlacementTile& tile) {
    if (tile.instances.empty()) {
        tile.boundsMin = tile.boundsMax = glm::vec3(0.0f);
        return;
    }
    glm::vec3 mn = tile.instances[0].position;
    glm::vec3 mx = mn;
    for (const RenderInstance& in : tile.instances) {
        mn = glm::min(mn, in.position);
        mx = glm::max(mx, in.position);
    }
    tile.boundsMin = mn;
    tile.boundsMax = mx;
}

} // namespace tour
