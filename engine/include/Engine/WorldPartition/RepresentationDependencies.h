// SPDX-License-Identifier: MIT
#pragma once

// Dependency graph for representation units (RFC "shared change journal and
// derived dependency graph", phase 2). The control layer owns this bookkeeping;
// no spatial algorithm or scheduler lives here. A representation unit (a
// resource key) declares what it depends on: scene sources (world+kind+id) and
// other representation units. When a source changes or a unit republishes, the
// graph marks the dependent units dirty so providers re-derive only the
// affected work.
//
// Lean: header-only, CPU-only, runs when a change lands (not per hot frame).
// Cycle detection rejects self-referential unit dependencies at registration.

#include <cstdint>
#include <map>
#include <variant>
#include <vector>

#include <Engine/WorldPartition/RepresentationWorkLedger.h>
#include <Engine/WorldPartition/SceneChangeJournal.h>

namespace engine::worldpartition {

// Stable scene-source identity (mirrors SceneChangeSource without the slot
// generation, which is about slot reuse, not logical identity).
struct SourceRef {
    WorldId world = 0;
    SceneSourceKind kind = SceneSourceKind::Instance;
    uint64_t id = 0;
    auto operator<=>(const SourceRef&) const = default;
};

// One dependency edge: a unit depends on a scene source or another unit.
using DependencyProducer = std::variant<SourceRef, RepresentationResourceKey>;

struct Dependency {
    DependencyProducer producer;
    uint64_t revision = 0; // last-incorporated producer revision (0 = never)
};

class RepresentationDependencyGraph {
  public:
    RepresentationDependencyGraph() = default;
    RepresentationDependencyGraph(const RepresentationDependencyGraph&) = delete;
    RepresentationDependencyGraph& operator=(const RepresentationDependencyGraph&) = delete;

    // Register (or replace) a unit and its dependencies. Returns false for an
    // invalid key, a self-dependency, or a dependency cycle introduced by the
    // new edges (the graph is left unchanged on failure).
    bool AddUnit(const RepresentationResourceKey& key, std::vector<Dependency> deps) {
        if (!Valid(key))
            return false;
        for (const auto& d : deps) {
            if (const auto* self = std::get_if<RepresentationResourceKey>(&d.producer))
                if (*self == key)
                    return false;
        }
        const auto had = units_.find(key);
        const bool existed = had != units_.end();
        Unit replaced = existed ? std::move(had->second) : Unit{};
        units_[key] = Unit{std::move(deps), false};
        if (HasCycle()) {
            if (existed)
                units_[key] = std::move(replaced);
            else
                units_.erase(key);
            return false;
        }
        return true;
    }

    bool RemoveUnit(const RepresentationResourceKey& key) {
        return units_.erase(key) != 0;
    }

    // A scene source changed to `newRevision`: mark every unit that depends on
    // it dirty and return the affected keys.
    std::vector<RepresentationResourceKey> InvalidateSource(const SourceRef& source,
                                                            uint64_t newRevision) {
        std::vector<RepresentationResourceKey> affected;
        for (auto& [key, unit] : units_) {
            bool hit = false;
            for (auto& d : unit.deps) {
                if (const auto* s = std::get_if<SourceRef>(&d.producer)) {
                    if (*s == source) {
                        d.revision = newRevision;
                        hit = true;
                    }
                }
            }
            if (hit && !unit.dirty) {
                unit.dirty = true;
                affected.push_back(key);
            }
        }
        return affected;
    }

    // A representation unit republished: mark dependent units dirty.
    std::vector<RepresentationResourceKey> InvalidateUnit(const RepresentationResourceKey& key) {
        std::vector<RepresentationResourceKey> affected;
        for (auto& [k, unit] : units_) {
            bool hit = false;
            for (const auto& d : unit.deps) {
                if (const auto* u = std::get_if<RepresentationResourceKey>(&d.producer))
                    hit = hit || (*u == key);
            }
            if (hit && !unit.dirty) {
                unit.dirty = true;
                affected.push_back(k);
            }
        }
        return affected;
    }

    bool Dirty(const RepresentationResourceKey& key) const {
        const auto it = units_.find(key);
        return it != units_.end() && it->second.dirty;
    }
    void ClearDirty(const RepresentationResourceKey& key) {
        const auto it = units_.find(key);
        if (it != units_.end())
            it->second.dirty = false;
    }
    void ClearDirtyAll() {
        for (auto& [key, unit] : units_)
            unit.dirty = false;
    }
    size_t UnitCount() const {
        return units_.size();
    }
    size_t DirtyCount() const {
        size_t n = 0;
        for (const auto& [key, unit] : units_)
            if (unit.dirty)
                ++n;
        return n;
    }

    // True if any unit->unit dependency chain cycles back on itself.
    bool HasCycle() const {
        std::map<RepresentationResourceKey, uint8_t> marks; // 0 white, 1 gray, 2 black
        for (const auto& [key, unit] : units_)
            if (HasCycleFrom(key, marks))
                return true;
        return false;
    }

  private:
    struct Unit {
        std::vector<Dependency> deps;
        bool dirty = false;
    };
    bool HasCycleFrom(const RepresentationResourceKey& key,
                      std::map<RepresentationResourceKey, uint8_t>& marks) const {
        const uint8_t mark = marks[key];
        if (mark == 1)
            return true; // gray -> back edge
        if (mark == 2)
            return false; // black -> already settled
        marks[key] = 1;
        const auto it = units_.find(key);
        if (it != units_.end()) {
            for (const auto& d : it->second.deps) {
                if (const auto* target = std::get_if<RepresentationResourceKey>(&d.producer))
                    if (HasCycleFrom(*target, marks))
                        return true;
            }
        }
        marks[key] = 2;
        return false;
    }
    std::map<RepresentationResourceKey, Unit> units_;
};

} // namespace engine::worldpartition
