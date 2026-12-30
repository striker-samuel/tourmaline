// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_app.h"
#include "editor_camera_gestures.h"
#include <Engine/Camera/camera.h>
#include <algorithm>
#include <array>
#include <cmath>

namespace editor {
tcp::Result EditorApp::OrientCamera(orientation::Target target,
                                    int viewport,
                                    orientation::Command op) {
    using namespace orientation;
    Lens lens;
    const bool edit = op != Command::Inspect;
    if (target == Target::Scene) {
        if (!m_world || m_workspace != Workspace::World || viewport < 0 ||
            viewport >= ViewportCount())
            return {"no_viewport"};
        const auto& v = m_viewports[viewport];
        if (v.boundNode >= 0 || (m_vpLayout == 2 && viewport == 1))
            return {"locked_camera"};
        if (v.viewMode == ViewMode::FlatUv0 || v.viewMode == ViewMode::FlatUv1 ||
            size_t(v.camIdx) >= m_editorCams.size())
            return {"no_viewport"};
        auto& cam = m_editorCams[size_t(v.camIdx)];
        auto offset = OrbitGesture::pivotOffset(cam);
        const bool pinned = cam.terrainFocus && offset.z > 0.f;
        lens = {cam.yaw,
                -cam.pitch,
                pinned ? offset.z : cam.dist,
                cam.fovYDeg,
                cam.orthoHalfH,
                cam.type == EditorCam::Type::Orthographic};
        if (edit) {
            lens.apply(op);
            cam.type = lens.ortho ? EditorCam::Type::Orthographic : EditorCam::Type::Perspective;
            cam.dist = lens.distance;
            cam.pitch = -lens.elevation;
            cam.yaw = lens.yaw;
            cam.orthoHalfH = lens.halfHeight;
            if (pinned) {
                offset.z = lens.distance;
                OrbitGesture::alignPivot(cam, offset);
            }
            m_activeVp = viewport;
        }
    } else if (target == Target::Prefab) {
        if (!m_prefab.world || !m_showPrefabWindow)
            return {"no_viewport"};
        lens = {m_prefab.yaw, m_prefab.pitch, m_prefab.distance, 45.f, 0, m_prefab.orthographic};
        lens.halfHeight = lens.distance * lens.tangent();
        if (edit) {
            lens.apply(op);
            m_prefab.yaw = lens.yaw;
            m_prefab.pitch = lens.elevation;
            m_prefab.orthographic = lens.ortho;
        }
    } else {
        auto& lab = ActiveParticleLab();
        if (!lab.showStage)
            return {"no_viewport"};
        auto& p = lab.playback;
        lens = {glm::radians(p.camera[0]),
                glm::radians(p.camera[1]),
                p.camera[2],
                44.f,
                0,
                p.orthographic};
        lens.halfHeight = lens.distance * lens.tangent();
        if (edit) {
            lens.apply(op);
            p.camera[0] = glm::degrees(lens.yaw);
            p.camera[1] = glm::degrees(lens.elevation);
            p.orthographic = lens.ortho;
        }
    }
    tcp::Result result;
    result.scene = m_tcpScene;
    result.data = lens;
    return result;
}

bool EditorApp::DrawCameraCompass(orientation::Target target,
                                  int viewport,
                                  ImVec2 origin,
                                  ImVec2 size) {
    using namespace orientation;
    if (size.x < 156 || size.y < 156)
        return false;
    const auto info = OrientCamera(target, viewport, Command::Inspect);
    const auto* lens = std::get_if<Lens>(&info.data);
    if (!lens)
        return false;
    const float s = std::clamp(ImGui::GetFontSize() / 17.f, .75f, std::min(1.45f, size.y / 155.f));
    const ImVec2 center{origin.x + size.x - 64 * s, origin.y + 61 * s};
    const auto point = [&](float x, float y) { return ImVec2(center.x + x * s, center.y + y * s); };
    const auto mouse = ImGui::GetMousePos();
    const float mx = (mouse.x - center.x) / s, my = (mouse.y - center.y) / s;
    const bool hover = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
                       std::abs(mx) < 57 && my >= -55 && my < 80;
    const auto pitch = lens->elevation, yaw = lens->yaw;
    const glm::vec3 eye(
        std::cos(pitch) * std::sin(yaw), std::sin(pitch), std::cos(pitch) * std::cos(yaw));
    const glm::mat3 view(tour::SafeLookAt(eye, glm::vec3(0)));
    struct Arm {
        int index;
        glm::vec2 dir;
        float depth;
    };
    std::array<Arm, 3> arms{};
    for (int i = 0; i < 3; ++i) {
        auto v = view[i];
        glm::vec2 dir(v.x, -v.y);
        // Keep both ends clickable even when looking directly down an axis.
        if (glm::dot(dir, dir) < .04f)
            dir = {.7071f, -.7071f};
        arms[i] = {i, glm::normalize(dir), v.z};
    }
    // Apart from exact poles two projected axes can coincide. Separate
    // nearby tips symmetrically while retaining their positive signs.
    for (int k = 0; k < 4; ++k)
        for (int i = 0; i < 3; ++i)
            for (int j = i + 1; j < 3; ++j) {
                auto& a = arms[i].dir;
                auto& b = arms[j].dir;
                const float dot = glm::dot(a, b);
                if (std::abs(dot) < .82f)
                    continue;
                float sign = dot < 0 ? -1.f : 1.f;
                const auto mid = glm::normalize(a + sign * b);
                auto side = glm::vec2(-mid.y, mid.x);
                if (glm::dot(side, a) < 0)
                    side = -side;
                a = .94f * mid + .341f * side;
                b = sign * (.94f * mid - .341f * side);
            }
    auto* dl = ImGui::GetWindowDrawList();
    const auto white = IM_COL32_WHITE;
    const auto labelInk = ImGui::GetColorU32(ImGuiCol_Text);
    const ImU32 axisInk[] = {
        IM_COL32(241, 86, 87, 255), IM_COL32(101, 211, 111, 255), IM_COL32(84, 161, 255, 255)};
    const char* labels[] = {"X", "-X", "Y", "-Y", "Z", "-Z"};
    const char* tips[] = {"Right", "Left", "Top", "Bottom", "Front", "Back"};
    const auto bg = ImGui::GetColorU32(ImGuiCol_WindowBg, hover ? .95f : .72f);
    const auto text = [&](ImVec2 p, const char* label, float font, ImU32 ink) {
        const auto wh = ImGui::CalcTextSize(label);
        const float scale = font * s / ImGui::GetFontSize();
        dl->AddText(ImGui::GetFont(),
                    font * s,
                    {p.x - wh.x * .5f * scale, p.y - wh.y * .5f * scale},
                    ink,
                    label);
    };
    dl->PushClipRect(origin, {origin.x + size.x, origin.y + size.y}, true);
    dl->AddCircleFilled(center, 55 * s, bg, 48);
    const bool projection =
        hover && ((std::abs(mx) < 17 && std::abs(my) < 17) || (std::abs(mx) < 38 && my >= 55));
    int hit = -1;
    for (const auto& arm : arms) {
        for (int side = 0; side < 2; ++side) {
            const int index = 2 * arm.index + side;
            const auto v = arm.dir * (side ? -41.f : 41.f);
            const auto p = point(v.x, v.y);
            const float dx = mx - v.x, dy = my - v.y;
            const bool hot = hover && dx * dx + dy * dy < 14 * 14;
            if (hot)
                hit = index;
            const auto ink = axisInk[arm.index];
            dl->AddLine(center, point(v.x * .75f, v.y * .75f), ink, side ? s : 2 * s);
            dl->AddCircleFilled(p,
                                11 * s,
                                hot    ? white
                                : side ? ImGui::GetColorU32(ImGuiCol_WindowBg)
                                       : ink,
                                20);
            if (side)
                dl->AddCircle(p, 11 * s, ink, 20, 1.5f * s);
            text(p, labels[index], 13.f, side && !hot ? labelInk : IM_COL32(12, 14, 18, 255));
        }
    }
    // Draw only the three visible cube faces, including exact axial views.
    for (const auto& arm : arms) {
        const int i = arm.index;
        if (std::abs(arm.depth) < .0001f)
            continue;
        const auto face = view[i] * (arm.depth < 0 ? -1.f : 1.f);
        auto corner = [&](float a, float b) {
            const auto v = face + view[(i + 1) % 3] * a + view[(i + 2) % 3] * b;
            return point(10 * v.x, -10 * v.y);
        };
        const auto a = corner(-1, -1), b = corner(1, -1), c = corner(1, 1), d = corner(-1, 1);
        const int tone = projection ? 255 : int(145 + 100 * face.z);
        dl->AddQuadFilled(a, b, c, d, IM_COL32(tone, tone, tone, 255));
        dl->AddQuad(a, b, c, d, IM_COL32(36, 38, 41, 255));
    }
    dl->AddRectFilled(point(-38, 55),
                      point(38, 78),
                      ImGui::GetColorU32(projection ? ImGuiCol_ButtonHovered : ImGuiCol_WindowBg),
                      5 * s);
    text(point(0, 66), lens->ortho ? "Ortho" : "Persp", 15, labelInk);
    dl->PopClipRect();
    if (hover && (hit >= 0 || projection)) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (hit >= 0)
            ImGui::SetTooltip("%s view", tips[hit]);
        else
            ImGui::SetTooltip("Switch to %s projection",
                              lens->ortho ? "perspective" : "orthographic");
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
            OrientCamera(
                target, viewport, hit < 0 ? Command::Toggle : Command(int(Command::Right) + hit));
    }
    if (hover && ImGui::IsMouseClicked(ImGuiMouseButton_Right))
        OrientCamera(target, viewport, Command::Iso);
    return hover;
}
} // namespace editor
