// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Asset/tour.h>
#include <algorithm>
#include <compare>
#include <filesystem>
#include <map>
#include <set>
#include <source_import/reference_layout.h>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The edit unit is a property of a source-local node, never a row in the
// world's merged node/material pools. A prefab instance is an ordinary
// reference. A variant adds a root reference and its own commands.
namespace editor::prefab {
using tour::Command;
using tour::Doc;
using tour::Verb;
struct Property {
    uint32_t node;
    Verb verb;
    std::string attribute;
    auto operator<=>(const Property&) const = default;
};
struct Row {
    Property key;
    Command value;
    // 0 is the instance, 1..n are the authored layers, nearest first.
    size_t inheritedFrom{};
    bool local{};
    // Only populated for a local property which hides an authored value.
    Command inherited;
};
inline bool isAttribute(Verb v) {
    return v == Verb::SetLightAttr || v == Verb::SetGiVolumeAttr || v == Verb::SetCamAttr ||
           v == Verb::SetCubemapAttr || v == Verb::SetPhysicsBodyAttr ||
           v == Verb::SetTriggerVolumeAttr;
}
inline const char* field(Verb v) {
    switch (v) {
    case Verb::SetTranslate:
        return "Position";
    case Verb::SetRotate:
        return "Rotation";
    case Verb::SetScale:
        return "Scale";
    case Verb::SetVisibility:
        return "Visibility";
    case Verb::SetDitherCloseup:
        return "Close-up dither";
    case Verb::SetNoLightmap:
        return "Lightmap participation";
    case Verb::SetLightmap:
        return "Bake lightmaps";
    case Verb::SetIgnoreSdfBake:
        return "SDF bake";
    case Verb::SetCastsVolumetricShadow:
        return "Volumetric shadow";
    case Verb::SetStatic:
        return "Static";
    case Verb::SetLightAttr:
        return "Light";
    case Verb::SetGiVolumeAttr:
        return "GI volume";
    case Verb::SetCamAttr:
        return "Camera";
    case Verb::SetCubemapAttr:
        return "Cubemap";
    case Verb::SetPhysicsBodyAttr:
        return "Body";
    case Verb::SetTriggerVolumeAttr:
        return "Trigger";
    default:
        return nullptr;
    }
}
inline bool portable(const Command& c) {
    // Scene-local ordinals, renamed logical targets and asset slots cannot
    // be copied into an arbitrary source document.
    return !(c.node & tour::kCreateRefFamilyMask) && field(c.verb) &&
           (!isAttribute(c.verb) || (c.text != "name" && c.text != "cookie"));
}
inline Property property(const Command& c, uint32_t n) {
    return {n, c.verb, isAttribute(c.verb) ? c.text : std::string{}};
}
using Selection = std::set<Property>;
struct Layers {
    std::vector<Doc> files;
    std::vector<Row> rows;
    std::string prefix;
    std::map<uint32_t, std::map<size_t, std::string>> uuids;
    std::map<uint32_t, uint32_t> localNodes; // document slot -> local
    std::set<uint32_t> renamed;
    size_t edits{};
    void collect(const Doc& working,
                 const tour::ReferenceLayout& layout,
                 const tour::PrefabBinding& binding,
                 const tour::ReferenceCmd& ref) {
        prefix.clear();
        if (!ref.root) {
            prefix = !ref.nameSpace.empty() ? ref.nameSpace
                     : !ref.name.empty()    ? ref.name
                                            : std::filesystem::path(ref.source).stem().string();
            prefix += ':';
        }
        rows.clear();
        edits = 0;
        localNodes.clear();
        uuids.clear();
        renamed.clear();
        std::map<Property, Row> byField;
        for (size_t layer = files.size(); layer > 0; --layer) {
            for (const auto& c : files[layer - 1].commands) {
                if (c.node < binding.firstLocalNode ||
                    c.node - binding.firstLocalNode >= binding.nodeEnd - binding.firstNode)
                    continue;
                if (c.verb == Verb::SetUuid)
                    uuids[c.node][layer] = c.uuid;
                if (portable(c)) {
                    const auto key = property(c, c.node);
                    byField[key] = {key, c, layer, false};
                }
            }
        }
        for (const auto& c : working.commands) {
            if (!portable(c) && c.verb != Verb::Rename)
                continue;
            const auto page = layout.liveNode(c.node);
            if (page < binding.firstNode || page >= binding.nodeEnd)
                continue;
            const auto local = page - binding.firstNode + binding.firstLocalNode;
            localNodes[c.node] = local;
            if (c.verb == Verb::Rename) {
                renamed.insert(local);
                continue;
            }
            const auto key = property(c, local);
            auto& row = byField[key];
            if (!row.local && row.inheritedFrom)
                row.inherited = row.value;
            row.key = key;
            row.local = true;
            row.value = c;
        }
        for (auto& [key, row] : byField) {
            if (row.local)
                ++edits;
            rows.push_back(std::move(row));
        }
        std::stable_partition(rows.begin(), rows.end(), [](const auto& r) { return r.local; });
    }

    // A null destination discards local edits. New variants write into
    // an empty file (target layer zero). Validate every row before touching
    // either document. Remove all superseded writes, not just the last one.
    bool transfer(Doc& working,
                  const Selection& selected,
                  Doc* destination,
                  size_t layer,
                  std::string& error) const {
        if (layer > files.size() || (!destination && layer)) {
            error = "Invalid prefab layer.";
            return false;
        }
        std::vector<Command> writes;
        for (const auto& row : rows) {
            if (!row.local || !selected.contains(row.key))
                continue;
            Command c = row.value;
            if (destination) {
                if (row.inheritedFrom && layer > row.inheritedFrom) {
                    error = "A nearer variant overrides this property. Apply to that layer first.";
                    return false;
                }
                if (renamed.contains(row.key.node)) {
                    error = "Keep local renames in the scene. Undo the rename before applying.";
                    return false;
                }
                c.node = row.key.node;
                // An instance UUID must never leak into a source file. Resolve
                // only the identity visible where the command will run.
                c.uuid.clear();
                if (const auto ids = uuids.find(c.node); ids != uuids.end()) {
                    auto id = ids->second.lower_bound(layer);
                    if (id != ids->second.end())
                        c.uuid = id->second;
                }
                if (!isAttribute(c.verb) && !prefix.empty() && c.name.starts_with(prefix))
                    c.name.erase(0, prefix.size());
            }
            writes.push_back(std::move(c));
        }
        if (writes.size() != selected.size()) {
            error = "The override list changed. Refresh first.";
            return false;
        }
        if (destination) {
            std::erase_if(destination->commands, [&](const auto& old) {
                return portable(old) && selected.contains(property(old, old.node));
            });
            destination->commands.insert(destination->commands.end(), writes.begin(), writes.end());
        }
        std::erase_if(working.commands, [&](const auto& c) {
            const auto node = localNodes.find(c.node);
            return node != localNodes.end() && portable(c) &&
                   selected.contains(property(c, node->second));
        });
        return true;
    }
};
enum class Action { Revert, Apply, Variant };

inline bool validLabel(std::string_view label) {
    return !label.empty() && label.size() <= 64 &&
           label.find_first_not_of(
               "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") ==
               std::string_view::npos;
}
struct Inspector {
    size_t index = SIZE_MAX, target = 1;
    uint64_t scene{}, revision{};
    size_t cursor{};
    Layers layers;
    Selection selected;
    std::string error;
    char variant[65]{};
    bool focus{};
    Action confirm{};
};
std::string DisplayValue(const Command& c);
} // namespace editor::prefab
