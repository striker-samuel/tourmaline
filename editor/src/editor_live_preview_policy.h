// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <Engine/Renderer/WorldRendererConfig.h>
#include <array>
#include <string_view>

// One inline WorldRenderer can draw one editor viewport at a time.
// F8's baked-GI view needs that renderer (the editor's legacy atlas
// shader cannot sample current baked probe/volume sources). Prefer the
// active baked viewport, then another baked viewport, then viewport 0's
// Lit or editing view. Helpers never take over for an editing mode.
namespace editor {

template <typename Mode, typename ModeAt>
constexpr int SelectLivePreviewViewport(int count,
                                        int active,
                                        ModeAt modeAt,
                                        Mode lit,
                                        Mode baked,
                                        Mode unlit,
                                        Mode matCap,
                                        Mode lods,
                                        Mode meshlets) {
    if (count <= 0)
        return -1;
    if (active >= 0 && active < count && (modeAt(active) == baked || modeAt(active) == meshlets))
        return active;
    for (int vp = 0; vp < count; ++vp)
        if (modeAt(vp) == baked)
            return vp;
    for (int vp = 0; vp < count; ++vp)
        if (modeAt(vp) == meshlets)
            return vp;
    const auto primary = modeAt(0);
    return primary == lit || primary == unlit || primary == matCap || primary == lods ? 0 : -1;
}

// View masks never change the authored look or create passes the host lacks.
// Keep motion vectors for temporal AA and reflections even with blur disabled.
struct LitPreview {
    bool rtGi = true;
    bool blur = true;
    bool sunShadows = true;
    bool fog = true;
    bool ao = true;
    bool reflections = true;
    bool bloom = true;
    bool focus = false;
    bool particles = true;
    bool placement = true;
    bool terrainDetail = true;
    bool sky = true;
    bool clouds = true;
    unsigned placementLimit = 0;
    bool skyFallback = true;
    bool aa = false; // per-session gate, never write back to the authored grade

    tour::WorldRendererConfig passes(tour::WorldRendererConfig c) const {
        c.msaa &= aa;
        // A whole island can project to a few hundred pixels. Keep tiny
        // details that cover a sample and skip only the meshlets between.
        c.meshletSampleCull = true;
        c.smaa &= aa;
        c.motionBlur &= blur;
        c.directionalShadows &= sunShadows;
        c.volumetric &= fog;
        c.ssao &= ao;
        c.ssr &= reflections;
        c.bloom &= bloom;
        c.dof &= focus;
        c.particles &= particles;
        c.proceduralPlacement &= placement;
        c.terrainDetail &= terrainDetail;
        c.skydome &= sky;
        c.clouds &= clouds;
        c.placementLimit = placementLimit;
        return c;
    }
    bool operator==(const LitPreview&) const = default;
};

struct ViewSwitch {
    std::string_view key;
    const char* label;
    bool LitPreview::* field;
};
inline constexpr ViewSwitch viewSwitches[] = {
    {"rt_gi", "Live RT GI", &LitPreview::rtGi},
    {"motion_blur", "Motion blur", &LitPreview::blur},
    {"sun_shadows", "Sun shadows", &LitPreview::sunShadows},
    {"fog", "Volumetric fog", &LitPreview::fog},
    {"ao", "Ambient occlusion", &LitPreview::ao},
    {"ssr", "Screen reflections", &LitPreview::reflections},
    {"bloom", "Bloom", &LitPreview::bloom},
    {"dof", "Depth of field", &LitPreview::focus},
    {"particles", "Particles", &LitPreview::particles},
    {"placement", "Procedural placement", &LitPreview::placement},
    {"terrain_detail", "Scatter and water", &LitPreview::terrainDetail},
    {"sky", "Sky", &LitPreview::sky},
    {"sky_fallback", "DDGI sky fallback", &LitPreview::skyFallback},
    {"aa", "Anti-aliasing", &LitPreview::aa},
    {"clouds", "Clouds", &LitPreview::clouds},
};
} // namespace editor
