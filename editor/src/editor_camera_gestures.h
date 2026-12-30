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

    void apply(EditorCam& cam, float maxZoom) const {
        const bool ortho = cam.type == EditorCam::Type::Orthographic;
        auto zoom = [&](float factor) {
            if (ortho)
                cam.orthoHalfH =
                    std::clamp(cam.orthoHalfH * factor, .05f, std::max(5000.f, maxZoom));
            else
                cam.dist = std::clamp(cam.dist * factor, .2f, maxZoom);
        };
        if (dolly)
            zoom(DragScale(dy));
        else {
            if (orbit && !ortho) {
                cam.yaw -= dx * .005f;
                cam.pitch = std::clamp(cam.pitch - dy * .005f, -1.55f, 1.55f);
            }
            if (pan) {
                const glm::vec3 right(std::cos(cam.yaw), 0.f, -std::sin(cam.yaw));
                const auto up = glm::cross(glm::normalize(EditorCamEye(cam) - cam.target), right);
                const float k = ortho ? cam.orthoHalfH * .0018f : cam.dist * .0016f;
                cam.target += (up * dy - right * dx) * k;
            }
        }
        if (wheel != 0.f)
            zoom(wheel > 0.f ? .9f : 1.1f);
    }
};
} // namespace editor
