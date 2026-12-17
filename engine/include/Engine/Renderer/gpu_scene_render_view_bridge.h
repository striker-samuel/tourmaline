// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Bridge the existing per-frame RenderViewSet to GPUScene's origin-relative
// culling and indexed-raster view ABI. A view owns its own visibility result;
// shadow views must never reuse the main camera's culled work list because
// off-screen geometry can cast visible shadows.

#include <Engine/Renderer/gpu_scene_raster.h>
#include <Engine/Renderer/gpu_scene_validation.h>
#include <Engine/Renderer/renderview.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <limits>

#include <glm/gtc/matrix_transform.hpp>

namespace tour::gpu_scene {

struct GpuSceneRenderView {
    InstanceCullGpuView cull{};
    RasterViewData raster{};
    uint32_t sourceViewIndex = smvk::RenderViewSet::kInvalidIndex;
    uint32_t flags = smvk::RenderViewFlagBit_None;
    bool valid = false;
};

// Use a shared main-camera origin even for light views. The shadow VP and
// the GPUScene model position must be evaluated in the SAME relative frame.
// Compute VP * translation(origin) in double before downcasting: directly
// translating a float32 matrix at large coordinates loses cancellation bits.
// This adapter is raster-consistent with today's float32 RenderView; it
// cannot restore precision already lost by the source camera or scene.
[[nodiscard]] inline GpuSceneRenderView MakeGpuSceneRenderView(const smvk::RenderView& source,
                                                               uint32_t sourceIndex,
                                                               glm::dvec3 renderOrigin) {
    GpuSceneRenderView out{};
    out.sourceViewIndex = sourceIndex;
    out.flags = source.m_renderViewFlags;
    const auto cull = LegacyRelativeFrustum(source, renderOrigin);
    if (!PackInstanceCullView(cull, out.cull))
        return out;

    glm::dmat4 shift(1.0);
    shift[3] = glm::dvec4(renderOrigin, 1.0);
    const glm::dmat4 relativeVP = glm::dmat4(source.m_viewProjectionMatrix) * shift;
    for (uint32_t column = 0; column < 4; ++column)
        for (uint32_t row = 0; row < 4; ++row)
            if (!std::isfinite(relativeVP[column][row]) ||
                std::abs(relativeVP[column][row]) > double(3.402823466e38f))
                return out;
    out.raster.relativeViewProjection = glm::mat4(relativeVP);
    out.raster.origin = tour::SplitDoubleFloat(renderOrigin);
    out.valid = true;
    return out;
}

// Upper bound on orthographic shadow texels per world unit. The XY
// row norms are valid for a rigid light view; the spectral bound of
// the two scaled rows also covers a non-orthogonal affine projection.
// Return zero for unsupported or invalid projections, preserving the
// existing perspective LOD policy at the call site.
[[nodiscard]] inline float OrthographicTexelsPerWorldUnit(const glm::mat4& vp,
                                                          uint32_t width,
                                                          uint32_t height) {
    if (width == 0u || height == 0u)
        return 0.0f;
    for (uint32_t c = 0; c < 4; ++c)
        for (uint32_t r = 0; r < 4; ++r)
            if (!std::isfinite(vp[c][r]))
                return 0.0f;
    if (vp[0][3] != 0.0f || vp[1][3] != 0.0f || vp[2][3] != 0.0f || !(vp[3][3] > 0.0f))
        return 0.0f;
    const double invW = 1.0 / double(vp[3][3]);
    const glm::dvec3 x(vp[0][0], vp[1][0], vp[2][0]);
    const glm::dvec3 y(vp[0][1], vp[1][1], vp[2][1]);
    const glm::dvec3 a = x * (0.5 * double(width) * invW);
    const glm::dvec3 b = y * (0.5 * double(height) * invW);
    const double aa = glm::dot(a, a), bb = glm::dot(b, b);
    const double ab = std::abs(glm::dot(a, b));
    if (!(aa > 0.0) || !(bb > 0.0))
        return 0.0f;
    // Gershgorin upper bound on the largest eigenvalue of A*A^T.
    const double bound = std::sqrt((aa > bb ? aa : bb) + ab);
    if (!std::isfinite(bound) || bound > double(3.402823466e38f))
        return 0.0f;
    const float result = float(bound);
    return result > 0.0f ? std::nextafter(result, std::numeric_limits<float>::infinity()) : 0.0f;
}

// Keep the near cascade at its authored budget. Bias toward the far bands
// so a large last-cascade multiplier has little effect near the camera.
[[nodiscard]] inline float ShadowLodBudget(float base,
                                           float farScale,
                                           uint32_t cascade,
                                           uint32_t count) {
    if (count < 2 || !cascade || cascade >= count || !(farScale > 1.0f) || !std::isfinite(farScale))
        return base;
    const float t = float(cascade) / float(count - 1);
    const float budget = base * (1.0f + (farScale - 1.0f) * t * t);
    return std::isfinite(budget) ? budget : base;
}

// Convert the opt-in projected DIAMETER to a per-cascade world radius.
// Use the actual light projection independent of the chosen LOD metric.
// Invalid or perspective views cannot prove a caster small enough to drop.
[[nodiscard]] inline float ShadowMinCasterRadius(const glm::mat4& vp,
                                                 uint32_t width,
                                                 uint32_t height,
                                                 float diameterTexels) {
    if (!(diameterTexels > 0.0f) || !std::isfinite(diameterTexels))
        return 0.0f;
    const float density = OrthographicTexelsPerWorldUnit(vp, width, height);
    if (!(density > 0.0f))
        return 0.0f;
    const float radius = 0.5f * diameterTexels / density;
    return std::isfinite(radius) ? radius : 0.0f;
}

// Upload-ready, index-preserving snapshot of ALL allocated RenderViews.
// Main/CSM/spot/point/custom views share one ABI, while culling and indirect
// work output remain independent per view. Reject invalid views rather than
// inventing all-visible shadow-caster work.
struct GpuSceneRenderViewSet {
    std::array<GpuSceneRenderView, smvk::kMaxRenderViews> views{};
    uint32_t count = 0;

    [[nodiscard]] bool Build(const smvk::RenderViewSet& source, glm::dvec3 renderOrigin) {
        count = 0;
        if (source.Count() > views.size())
            return false;
        for (uint32_t i = 0; i < source.Count(); ++i) {
            views[i] = MakeGpuSceneRenderView(source.Get(i), i, renderOrigin);
            if (!views[i].valid) {
                count = 0;
                return false;
            }
            ++count;
        }
        return true;
    }
};

} // namespace tour::gpu_scene
