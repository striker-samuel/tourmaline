// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Scene/scene.h>
#include <algorithm>
#include <map>
#include <span>
#include <string_view>

namespace tour {
// Sparse sorted, packed handles. No per-node storage or fixed tag budget.
// A collection is local to one live hierarchy. Re-resolve authored identities
// after replacing the world, just like other long-lived NodeHandle users.
class NodeSet {
  public:
    explicit NodeSet(const TransformHierarchy& scene) : scene_(&scene) {}
    bool Add(NodeHandle h) {
        if (!NodeHandleValid(*scene_, h))
            return false;
        auto at = std::lower_bound(members_.begin(), members_.end(), h);
        if (at != members_.end() && *at == h)
            return false;
        members_.insert(at, h);
        return true;
    }
    bool Remove(NodeHandle h) {
        auto at = std::lower_bound(members_.begin(), members_.end(), h);
        if (at == members_.end() || *at != h)
            return false;
        members_.erase(at);
        return true;
    }
    bool Contains(NodeHandle h) const {
        return NodeHandleValid(*scene_, h) &&
               std::binary_search(members_.begin(), members_.end(), h);
    }
    const TransformHierarchy& Scene() const {
        return *scene_;
    }
    void Clear() {
        members_.clear();
    }
    void Prune() {
        std::erase_if(members_, [&](auto h) { return !NodeHandleValid(*scene_, h); });
    }
    template <class F> void ForEach(F&& visit) const {
        for (auto h : members_)
            if (NodeHandleValid(*scene_, h))
                visit(h);
    }

  private:
    const TransformHierarchy* scene_;
    std::vector<NodeHandle> members_;
};

class NodeCollections {
  public:
    // Export selected scene nodes without serializing runtime slots. Prefer
    // durable UUIDs. Verify the same resolver can read the entire selection.
    static std::string Author(const TransformHierarchy& scene,
                              std::string_view group,
                              std::span<const NodeId> nodes,
                              std::string& error) {
        error.clear();
        if (group.empty() || group.find_first_of("[]\r\n") != group.npos || group.front() == ' ' ||
            group.back() == ' ' || nodes.empty()) {
            error = "Enter a collection name and select one or more nodes";
            return {};
        }
        std::string out = "[" + std::string(group) + "]\n";
        for (auto node : nodes) {
            if (node >= scene.metadata.size() || !IsNodeAlive(scene, node)) {
                error = "Selection contains a retired node";
                return {};
            }
            const auto& id = scene.metadata[node].uuid;
            const auto key = id.empty() ? getNodeName(scene, int(node)) : id;
            if (key.empty() || key.find_first_of("\r\n") != key.npos) {
                error = "A selected node has no usable UUID or name";
                return {};
            }
            out += (id.empty() ? "name=" : "uuid=") + key + "\n";
        }
        NodeCollections verify(scene);
        if (!verify.Load(out, error))
            return {};
        for (auto node : nodes)
            if (!verify[group].Contains(MakeNodeHandle(scene, node))) {
                error = "Selection contains an ambiguous identity";
                return {};
            }
        return out;
    }
    explicit NodeCollections(const TransformHierarchy& scene) : scene_(&scene) {}
    NodeSet& operator[](std::string_view name) {
        if (auto it = sets_.find(name); it != sets_.end())
            return it->second;
        return sets_.try_emplace(std::string(name), *scene_).first->second;
    }
    // Atomic named-set replacement. Existing references to sets remain valid.
    // Unknown or ambiguous identities reject the whole document.
    bool Load(std::string_view text, std::string& error) {
        std::map<std::string_view, NodeSet, std::less<>> next;
        struct Match {
            NodeHandle node = kNodeInvalidHandle;
            bool seen = false;
        };
        std::map<std::string_view, Match, std::less<>> names, uuids;
        struct Request {
            NodeSet* group;
            Match* match;
            unsigned line;
        };
        std::vector<Request> requests;
        auto trim = [](std::string_view s) {
            const auto begin = s.find_first_not_of(" \t\r");
            if (begin == s.npos)
                return std::string_view{};
            return s.substr(begin, s.find_last_not_of(" \t\r") - begin + 1);
        };
        error.clear();
        NodeSet* current = nullptr;
        unsigned line = 0;
        while (!text.empty()) {
            ++line;
            auto split = text.find('\n');
            const auto token = trim(text.substr(0, split));
            text.remove_prefix(split == text.npos ? text.size() : split + 1);
            if (token.empty() || token.starts_with('#'))
                continue;
            if (token.starts_with('[') && token.ends_with(']')) {
                const auto group = trim(token.substr(1, token.size() - 2));
                if (!group.empty()) {
                    current = &next.try_emplace(group, *scene_).first->second;
                    continue;
                }
            } else if (current && (token.starts_with("uuid=") || token.starts_with("name="))) {
                auto& table = token.starts_with("uuid=") ? uuids : names;
                const auto key = trim(token.substr(5));
                if (!key.empty()) {
                    requests.push_back({current, &table[key], line});
                    continue;
                }
            }
            error = "Invalid or ambiguous collection entry at line " + std::to_string(line);
            return false;
        }
        // A single load-time scan resolves only requested keys. Storage
        // scales with the authored entries, even in a million-node world.
        auto resolve = [](auto& table, std::string_view key, NodeHandle node) {
            if (table.empty() || key.empty())
                return;
            auto it = table.find(key);
            if (it == table.end())
                return;
            auto& m = it->second;
            m.node = m.seen ? kNodeInvalidHandle : node;
            m.seen = true;
        };
        for (size_t i = 0; i < scene_->metadata.size() && !requests.empty(); ++i) {
            const auto h = MakeNodeHandle(*scene_, NodeId(i));
            if (h == kNodeInvalidHandle)
                continue;
            const auto& meta = scene_->metadata[i];
            resolve(uuids, meta.uuid, h);
            if (!scene_->namesStripped && meta.name < scene_->nodeNames.size())
                resolve(names, scene_->nodeNames[meta.name], h);
        }
        for (const auto& r : requests) {
            if (r.match->node == kNodeInvalidHandle) {
                error = "Unknown or ambiguous node at line " + std::to_string(r.line);
                return false;
            }
            r.group->Add(r.match->node);
        }
        for (auto& [name, members] : next)
            (*this)[name] = std::move(members);
        return true;
    }

  private:
    const TransformHierarchy* scene_;
    std::map<std::string, NodeSet, std::less<>> sets_;
};
} // namespace tour
