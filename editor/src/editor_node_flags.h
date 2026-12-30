// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "editor_commands.h"
#include "editor_node_plugs.h"
#include <Engine/Asset/tour.h>

namespace editor::plugs {
// One mapping for the inspector, history highlighting and wide override picker.
// The underlying plug reads the local mark, independent of inherited flags.
struct Flag {
    const Descriptor& plug;
    EditVerb edit;
    tour::OverrideAttr rule;
    const char* help;
    bool inverted = false;
};
inline constexpr Flag flags[] = {
    {*Find(NodeType::Transform, "node.visibility"),
     EditVerb::SetVisibility,
     tour::OverrideAttr::Visibility,
     "Show this node when its ancestors are visible.",
     true},
    {*Find(NodeType::Transform, "node.static"),
     EditVerb::SetStatic,
     tour::OverrideAttr::Static,
     "Freeze subtree transforms after the initial build."},
    {*Find(NodeType::Transform, "node.lightmap"),
     EditVerb::SetLightmap,
     tour::OverrideAttr::Lightmap,
     "Include this subtree in lightmap baking. Children also inherit their parent's inclusion."},
    {*Find(NodeType::Transform, "node.ditherCloseup"),
     EditVerb::SetDitherCloseup,
     tour::OverrideAttr::DitherCloseup,
     "Fade this subtree near the camera from hidden at 1 m to solid at 8 m."},
    {*Find(NodeType::Transform, "node.volumetricShadow"),
     EditVerb::SetCastsVolumetricShadow,
     tour::OverrideAttr::VolumetricShadow,
     "Cast shadows into fog. Use for large occluders such as buildings or cliffs."}};
// Keep the full undo chain. A field owns a local override only while
// its final value differs from the value inherited before the first edit.
struct FlagDelta {
    bool seen{}, initial{}, current{};
    void add(const EditCmd& edit) {
        if (!seen)
            initial = edit.beforeFlag;
        seen = true;
        current = edit.afterFlag;
    }
    bool changed() const {
        return seen && initial != current;
    }
};
inline bool IsNodeFlag(EditVerb verb) {
    for (const auto& flag : flags)
        if (flag.edit == verb)
            return true;
    return verb == EditVerb::SetNoLightmap || verb == EditVerb::SetIgnoreSdfBake;
}
inline bool Authorable(std::string_view path) {
    // Older files can still replay retired plugs.
    return path != "node.noLightmap" && path != "node.ignoreSdfBake";
}
} // namespace editor::plugs
