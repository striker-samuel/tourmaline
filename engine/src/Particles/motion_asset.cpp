// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Particles/motion_asset.h>
#include <Engine/Renderer/mesh.h>
#include <cmath>
#include <glm/gtc/matrix_transform.hpp>

namespace tour::motion {
namespace {
constexpr glm::vec3 panelBind[panelVertices] =
    {{-2, -1, 0}, {0, -1, 0}, {2, -1, 0}, {-2, 1, 0}, {0, 1, 0}, {2, 1, 0}};
constexpr uint32_t panelIndices[] = {0, 1, 4, 0, 4, 3, 1, 2, 5, 1, 5, 4};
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
std::vector<Shard> fracture(uint32_t count, uint32_t seed) {
    std::vector<Shard> result;
    if (!count || count > maxSlots)
        return result;
    result.reserve(count);
    const auto rows = uint32_t(std::sqrt(double(count)));
    const uint32_t base = count / rows, extra = count % rows;
    auto random = [seed](uint32_t id) {
        return float(mixBits(id ^ seed) >> 8) * (2.f / 16777216.f) - 1.f;
    };
    for (uint32_t y = 0; y < rows; ++y) {
        const uint32_t columns = base + (y < extra);
        auto corner = [&](uint32_t u, uint32_t v) {
            const auto key = 2 * (v * 512 + u);
            const bool edge = u == 0 || u == columns;
            // Where row lengths change, keep both sides of the seam straight.
            const float dx = edge ? 0 : .29f * random(key);
            const float dy = v == 0 || v == rows || v == extra ? 0 : .29f * random(key + 1);
            return glm::vec2{(u + dx) / columns, (v + dy) / rows};
        };
        for (uint32_t x = 0; x < columns; ++x) {
            auto a = corner(x, y), b = corner(x + 1, y), c = corner(x, y + 1),
                 d = corner(x + 1, y + 1);
            const auto pivot = (a + b + c + d) * .25f;
            const auto id = 0x100000u + 3 * uint32_t(result.size());
            glm::vec2 speed = (pivot - glm::vec2(.5f)) * .84f +
                              glm::vec2(.18f * random(id), -.24f + .15f * random(id + 1));
            result.push_back({{a, b}, {c, d}, {pivot, speed}, {random(id + 2) * 4.f, 0, 0, 0}});
        }
    }
    return result;
}
std::string Binding::validate() const {
    if (!plan)
        return plan.error.empty() ? "invalid program" : plan.error;
    if (!validPlan(plan))
        return "invalid motion parameters or kernel layout";
    if (plan.kernel == Kernel::Fracture) {
        if (shards.size() != plan.params.count || !std::isfinite(plan.params.strength) ||
            plan.params.strength < 0 || plan.params.strength > 100)
            return "invalid fracture mesh or impulse";
        for (auto& q : shards) {
            if (!finite(q.top) || !finite(q.bottom) || !finite(q.pivotSpeed) || !finite(q.spin))
                return "non-finite fracture data";
            for (int i = 0; i < 4; i++)
                if (q.top[i] < 0 || q.top[i] > 1 || q.bottom[i] < 0 || q.bottom[i] > 1)
                    return "fracture UV out of bounds";
        }
        return {};
    }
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
bool skinSurface(std::span<const glm::vec3> bind,
                 std::span<const PackedSkinInfluences> influences,
                 std::span<const glm::mat4> palette,
                 std::span<glm::vec4> positions) {
    if (bind.empty() || bind.size() != influences.size() || positions.size() != bind.size() ||
        palette.empty() || palette.size() > 256)
        return false;
    for (size_t i = 0; i < bind.size(); ++i) {
        const auto [joints, weights] = influences[i];
        const glm::vec4 p(bind[i], 1);
        // Same four packed bytes and zero-weight fallback as gfxskinning.
        // A missing active joint signals a lost source instead of snapping
        // live particles to the last available joint of another skeleton.
        glm::vec4 sum(0);
        uint32_t total = 0;
        for (unsigned shift = 0; shift < 32; shift += 8) {
            const auto weight = (weights >> shift) & 255u;
            if (!weight)
                continue;
            const auto joint = (joints >> shift) & 255u;
            if (joint >= palette.size())
                return false;
            sum += (palette[joint] * p) * float(weight);
            total += weight;
        }
        positions[i] = total ? sum / float(total) : palette[0] * p;
        if (!finite(positions[i]))
            return false;
    }
    return true;
}

bool skinPanel(uint32_t tick, std::span<glm::vec4> positions) {
    constexpr PackedSkinInfluences weights[] = {
        {0, 255}, {256, 0x807f}, {1, 255}, {0, 255}, {256, 0x807f}, {1, 255}};
    const float bend = 1.1f * std::sin(5.f * float(tick) / hz);
    const glm::mat4 palette[] = {glm::mat4(1), glm::rotate(glm::mat4(1), bend, glm::vec3(0, 1, 0))};
    return skinSurface(panelBind, weights, palette, positions);
}

Binding builtInBinding(const Plan& plan) {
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
    if (plan.kernel == Kernel::Surface && plan.target == skinnedPanel) {
        b.source = surface(panelBind, panelIndices, 2);
        b.color = {0.1f, 0.62f, 0.97f, 0.17f};
    }
    if (plan.kernel == Kernel::Fracture && plan.target == "fracture.screen")
        b.shards = fracture(plan.params.count, plan.params.seed);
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
