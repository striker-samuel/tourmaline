// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "editor_app.h"
#include "editor_brush_path.h"

namespace editor {
// The host owns focus, capture and picking. Both scene and catalog use
// identical angular, screen-space pan and exponential dolly responses.
struct OrbitGesture {
    float dx, dy, wheel;
    bool orbit, pan, dolly;

    // Camera-to-world axes, matching EditorCamEye, including straight-down
    // views where deriving the right vector from a fixed up is singular.
    static glm::mat3 basis(const EditorCam& cam) {
        const float sy = std::sin(cam.yaw), cy = std::cos(cam.yaw);
        const float sp = std::sin(cam.pitch), cp = std::cos(cam.pitch);
        const glm::vec3 right(cy, 0.f, -sy);
        const glm::vec3 back(cp * sy, -sp, cp * cy);
        return {right, glm::cross(back, right), back};
    }

    // Off-axis pivot expressed in the camera's view plane and positive
    // optical depth. Keep the two lateral components during a turn.
    static glm::vec3 pivotOffset(const EditorCam& cam) {
        const auto relative = glm::transpose(basis(cam)) * (cam.target - cam.pivot());
        return {relative.x, relative.y, cam.dist + relative.z};
    }

    static void alignPivot(EditorCam& cam, glm::vec3 offset) {
        // Rebase the optical target to the picked depth once navigation
        // starts. A close pick from an island-wide view now pans locally.
        const auto axes = basis(cam);
        cam.target = cam.pivot() + axes[0] * offset.x + axes[1] * offset.y;
        cam.dist = offset.z;
    }

    void apply(EditorCam& cam, float maxZoom) const {
        const bool ortho = cam.type == EditorCam::Type::Orthographic;
        auto zoom = [&](float factor) {
            if (factor == 1.f)
                return;
            if (ortho) {
                const float before = cam.orthoHalfH;
                cam.orthoHalfH = std::clamp(before * factor, .05f, std::max(5000.f, maxZoom));
                if (cam.terrainFocus && before > 0.f) {
                    const auto axes = basis(cam);
                    const auto offset = pivotOffset(cam);
                    cam.target +=
                        (axes[0] * offset.x + axes[1] * offset.y) * (cam.orthoHalfH / before - 1.f);
                }
            } else if (cam.terrainFocus) {
                const auto offset = pivotOffset(cam);
                if (offset.z > 0.f) {
                    const float depth = std::clamp(
                        offset.z * factor, std::min(offset.z, .2f), std::max(offset.z, maxZoom));
                    alignPivot(cam, offset * (depth / offset.z));
                }
            } else
                cam.dist = std::clamp(cam.dist * factor, .2f, maxZoom);
        };
        if (dolly)
            zoom(DragScale(dy));
        else if (dx != 0.f || dy != 0.f) {
            if (orbit && !ortho) {
                const auto offset = pivotOffset(cam);
                cam.yaw -= dx * .005f;
                cam.pitch = std::clamp(cam.pitch - dy * .005f, -1.55f, 1.55f);
                if (cam.terrainFocus && offset.z > 0.f)
                    alignPivot(cam, offset);
            }
            if (pan) {
                const auto axes = basis(cam);
                const float k =
                    ortho ? cam.orthoHalfH * .0018f : std::max(.05f, pivotOffset(cam).z) * .0016f;
                const auto delta = (axes[1] * dy - axes[0] * dx) * k;
                cam.target += delta;
                if (cam.terrainFocus)
                    *cam.terrainFocus += delta;
            }
        }
        if (wheel != 0.f)
            zoom(wheel > 0.f ? .9f : 1.1f);
    }
};
} // namespace editor
