// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace tour {
// Source identity is separate from the resolved mesh artifact. Layers run
// from the directly referenced file down to its geometry-owning base.
struct PrefabBinding {
    struct Layer {
        std::string path;
        uint64_t fingerprint{};
    };
    std::vector<Layer> layers;
    std::string scope;
    // Exact edit stream from the loaded layers. Importing must not pick up
    // a newer, unseen prefab revision when detaching an occurrence.
    std::string localEdits;
    uint32_t firstNode{}, nodeEnd{};
    // Only explicit root references reserve a synthetic document slot.
    uint32_t firstLocalNode{};
    static constexpr unsigned maxLayers = 16;
};

// Empty for the root layer. Repeated occurrences receive distinct scene
// identities, while authored files always use the source-local UUID.
std::string PrefabNodeUuid(const std::string& scope, const std::string& local);

// Optional editor working set. A document always addresses the fully loaded
// page. Omitting a reference compacts both the node and material pools, so
// translate at the editor command boundary, never serialize compact ids.
// Storage scales with bindings, not the number of nodes or triangles.
class ReferenceLayout {
  public:
    using Key = std::vector<uint32_t>; // ordinal at each level, including the owner
    struct Cursor {
        uint32_t nodes, materials;
    };
    std::set<size_t> unloaded;
    std::map<size_t, PrefabBinding> prefabs;
    const PrefabBinding* prefab(size_t index) const {
        const auto it = prefabs.find(index);
        return it == prefabs.end() ? nullptr : &it->second;
    }
    bool partial() const {
        return partial_;
    }
    void begin() {
        prefabs.clear();
        partial_ = !unloaded.empty();
        nodes_ = {};
        materials_ = {};
        if (partial_) {
            nodes_.add(0, 0, 1); // document root
        } else {
            original_.clear();
            shared_.clear();
        }
    }
    void record(const Key& key, const std::string& geometry, Cursor first, Cursor end) {
        const auto count = end.nodes - first.nodes;
        const auto materials = end.materials - first.materials;
        if (!partial_) {
            original_[key] = {first, count, materials, geometry};
            // Repeated bindings may share one uploaded material table.
            if (materials && !geometry.empty())
                shared_.try_emplace(geometry, key);
            return;
        }
        const auto it = original_.find(key);
        if (it == original_.end())
            return;
        const auto& base = it->second;
        if (geometry.empty() || geometry == base.geometry)
            nodes_.add(base.first.nodes, first.nodes, std::min(base.count, count));
        if (!materials)
            return;
        const auto* source = &base;
        if (!base.materials && shared_.contains(geometry))
            source = &original_.at(shared_.at(geometry));
        if (geometry == source->geometry)
            materials_.add(
                source->first.materials, first.materials, std::min(source->materials, materials));
    }
    void finish(Cursor end) {
        if (!partial_) {
            fullEnd_ = end;
            return;
        }
        // New scene-local definitions are allocated after the imported rows.
        nodes_.tail(fullEnd_.nodes, end.nodes);
        materials_.tail(fullEnd_.materials, end.materials);
    }
    uint32_t liveNode(uint32_t slot) const {
        return partial_ ? nodes_.live(slot) : slot;
    }
    uint32_t documentNode(uint32_t live) const {
        return partial_ ? nodes_.document(live) : live;
    }
    uint32_t liveMaterial(uint32_t slot) const {
        return partial_ ? materials_.live(slot) : slot;
    }
    uint32_t documentMaterial(uint32_t live) const {
        return partial_ ? materials_.document(live) : live;
    }
    bool missingNode(uint32_t slot) const {
        return partial_ && slot < fullEnd_.nodes && liveNode(slot) == UINT32_MAX;
    }

  private:
    struct Ranges {
        struct Range {
            uint32_t target, count;
        };
        using Index = std::map<uint32_t, Range>;
        Index toLive, toDocument;
        static uint32_t translate(const Index& index, uint32_t slot) {
            auto it = index.upper_bound(slot);
            if (it == index.begin() || slot == UINT32_MAX)
                return UINT32_MAX;
            --it;
            auto [target, count] = it->second;
            auto offset = slot - it->first;
            return offset < count ? target + offset : UINT32_MAX;
        }
        void add(uint32_t original, uint32_t live, uint32_t count) {
            if (count) {
                toLive[original] = {live, count};
                toDocument[live] = {original, count};
            }
        }
        void tail(uint32_t original, uint32_t live) {
            add(original, live, UINT32_MAX - std::max(original, live));
        }
        uint32_t live(uint32_t slot) const {
            return translate(toLive, slot);
        }
        uint32_t document(uint32_t slot) const {
            return translate(toDocument, slot);
        }
    };
    struct Record {
        Cursor first;
        uint32_t count, materials;
        std::string geometry;
    };
    std::map<Key, Record> original_;
    std::map<std::string, Key> shared_;
    Ranges nodes_, materials_;
    Cursor fullEnd_{};
    bool partial_ = false;
};
} // namespace tour
