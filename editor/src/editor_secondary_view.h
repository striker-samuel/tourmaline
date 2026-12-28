// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Renderer/WorldRenderer.h>

namespace editor {
// Leave the library and document enough room for both node and parameter panes.
inline float AssetPreviewWidth(float width) {
    return width >= 1280.f ? std::min(780.f, width * .33f) : 0.f;
}
// Keep enough of the library visible to switch sources while auditioning.
// On a short display the existing resizable floating preview is preferable.
inline float AssetStageHeight(float height) {
    return height < 540.f ? 0.f : std::min(460.f, height * .52f);
}
// Both views record into one frame. A secondary TLAS publication would
// invalidate the descriptor set already bound by the scene. Automatic GI
// can also request live DDGI when a capture source is present.
inline tour::RenderQualityConfig SecondaryQuality(tour::RenderQualityConfig quality) {
    quality.rayTracedSunShadowsEnabled = false;
    quality.opacityMicromapsEnabled = false;
    switch (tour::AmbientMode(quality.giMode)) {
    case tour::AmbientMode::Probes:
    case tour::AmbientMode::Baked:
    case tour::AmbientMode::Off:
        break;
    default:
        quality.giMode = int(tour::AmbientMode::SkyIbl);
        break;
    }
    return quality;
}
} // namespace editor
