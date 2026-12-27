// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Particles/motion_asset.h>
#include <cmath>
#include <glm/gtc/matrix_transform.hpp>

namespace tour::motion {
namespace {
bool finite(glm::vec4 v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w);
}
void box(Binding& b, glm::vec3 half) {
    for (int dir : {-1, 1})
        for (int axis = 0; axis < 3; ++axis) {
            glm::vec3 n(0), u(0), v(0);
            n[axis] = float(dir);
            u[(axis + 1) % 3] = float(dir);
            v[(axis + 2) % 3] = 1;
            auto base = uint32_t(b.vertices.size());
            for (auto corner : {n - u - v, n + u - v, n + u + v, n - u + v})
                b.vertices.push_back({{corner * half, 1}, {n, 0}});
            for (unsigned i : {0, 1, 2, 2, 3, 0})
                b.indices.push_back(base + i);
        }
}
} // namespace
std::string Binding::validate() const {
    if (!plan)
        return plan.error.empty() ? "invalid program" : plan.error;
    if (!plan.params.count || plan.params.count > maxSlots || !plan.params.lifeTicks)
        return "invalid emission bounds";
    if (plan.kernel == Kernel::Fracture)
        return plan.target == "fracture.screen" ? "" : "missing fracture mesh";
    if (!finite(color) || !(size > 0 && size <= 1000))
        return "invalid material or size";
    if (vertices.empty() || vertices.size() > maxSlots || indices.empty() || indices.size() % 3 ||
        indices.size() > maxSlots * 6)
        return "invalid piece geometry";
    for (auto& v : vertices)
        if (!finite(v.position) || !finite(v.normal))
            return "non-finite vertex";
    for (auto i : indices)
        if (i >= vertices.size())
            return "piece index out of bounds";
    if (plan.kernel == Kernel::Wall) {
        if (targets.size() != plan.params.count)
            return "one rest transform required per target";
        for (auto& t : targets)
            if (!finite(t.positionRow) || !finite(t.rotation) || t.positionRow.w < 0 ||
                t.positionRow.w > 1 || std::abs(glm::dot(t.rotation, t.rotation) - 1) > 0.001f)
                return "invalid rest transform";
    } else if (plan.kernel == Kernel::Surface) {
        if (!source || source.triangles.size() > maxSlots)
            return "missing or oversized fixed surface";
        float previous = 0;
        for (auto& t : source.triangles) {
            if (!finite(t.aCdf) || !finite(t.b) || !finite(t.c) || t.aCdf.w < previous ||
                t.aCdf.w > 1)
                return "invalid area distribution";
            previous = t.aCdf.w;
        }
        if (previous != 1)
            return "incomplete area distribution";
    } else
        return "unsupported kernel";
    return {};
}
Binding fixture(const Plan& plan) {
    Binding b;
    b.plan = plan;
    if (!plan)
        return b;
    if (plan.kernel == Kernel::Wall && plan.target == "wall.rest") {
        const auto count = plan.params.count;
        b.targets = wall(count, uint32_t(std::ceil(std::sqrt(double(count)))));
    } else if (plan.kernel == Kernel::Surface && plan.target == "surface.panel") {
        const glm::vec3 corners[] = {{-2, -1, 0}, {2, -1, 0}, {2, 1, 0}, {-2, 1, 0}};
        const uint32_t indices[] = {0, 1, 2, 0, 2, 3};
        b.source = surface(corners, indices, 1);
        b.color = {0.1f, 0.62f, 0.97f, 0.17f};
    }
    if (plan.prototype == "brick")
        box(b, {.155f, .075f, .08f});
    if (plan.prototype == "chip")
        box(b, glm::vec3(.035f));
    return b;
}
glm::mat4 panelPose(uint32_t tick) {
    const float t = float(tick) / hz;
    return glm::rotate(
        glm::translate(glm::mat4(1), {std::sin(t * 2), 0, 0}), t, glm::vec3(0, 1, 0));
}
} // namespace tour::motion
