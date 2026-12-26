// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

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
                                        Mode lods) {
    if (count <= 0)
        return -1;
    if (active >= 0 && active < count && modeAt(active) == baked)
        return active;
    for (int vp = 0; vp < count; ++vp)
        if (modeAt(vp) == baked)
            return vp;
    const auto primary = modeAt(0);
    return primary == lit || primary == unlit || primary == matCap || primary == lods ? 0 : -1;
}

} // namespace editor
