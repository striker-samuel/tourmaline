// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// No Vulkan context required. Exercises the hierarchical (sub-hierarchy)
// instancing oracle: placement composition (T * Rx * Ry * Rz * S), range
// validation and the read-only grid detector.
#include <Engine/Renderer/gpu_scene_scene_prototype.h>

#include <cmath>
#include <cstdio>
#include <limits>
#include <vector>

static int checks = 0, failures = 0;
#define CHECK(cond)                                                                                \
    do {                                                                                           \
        ++checks;                                                                                  \
        if (!(cond)) {                                                                             \
            ++failures;                                                                            \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
        }                                                                                          \
    } while (0)

namespace hi = tour::gpu_scene::hierarchy;

static bool Near(double a, double b, double eps = 1e-6) {
    return std::abs(a - b) <= eps;
}

int main() {
    // --- Placement composition ---
    {
        hi::HierarchyInstance id{};
        id.hierarchyCount = 1;
        id.scale = glm::vec4(1, 1, 1, 0);
        const glm::dmat4 m = hi::ComposePlacement(id);
        CHECK(Near(m[0][0], 1.0) && Near(m[1][1], 1.0) && Near(m[2][2], 1.0));
        CHECK(Near(m[3][0], 0.0) && Near(m[3][1], 0.0) && Near(m[3][2], 0.0));
    }
    {
        hi::HierarchyInstance t{};
        t.hierarchyCount = 1;
        t.translate = glm::vec4(10, 20, 30, 0);
        t.scale = glm::vec4(1, 1, 1, 0);
        const glm::dmat4 m = hi::ComposePlacement(t);
        CHECK(Near(m[3][0], 10.0) && Near(m[3][1], 20.0) && Near(m[3][2], 30.0));
    }
    {
        // 90 degrees around Z: X -> Y.
        hi::HierarchyInstance r{};
        r.hierarchyCount = 1;
        r.rotate = glm::vec4(0, 0, 90, 0);
        r.scale = glm::vec4(1, 1, 1, 0);
        const glm::dmat4 m = hi::ComposePlacement(r);
        CHECK(Near(m[0][0], 0.0) && Near(m[0][1], 1.0));  // X axis -> +Y
        CHECK(Near(m[1][0], -1.0) && Near(m[1][1], 0.0)); // Y axis -> -X
    }
    {
        hi::HierarchyInstance s{};
        s.hierarchyCount = 1;
        s.scale = glm::vec4(2, 3, 4, 0);
        const glm::dmat4 m = hi::ComposePlacement(s);
        CHECK(Near(m[0][0], 2.0) && Near(m[1][1], 3.0) && Near(m[2][2], 4.0));
    }

    // --- Range validation ---
    {
        std::vector<hi::HierarchyInstance> insts(2);
        insts[0].hierarchyStart = 0;
        insts[0].hierarchyCount = 10;
        insts[0].scale = glm::vec4(1, 1, 1, 0);
        insts[1].hierarchyStart = 10;
        insts[1].hierarchyCount = 5;
        insts[1].scale = glm::vec4(1, 1, 1, 0);
        CHECK(hi::Validate(insts, 15));
    }
    {
        auto bad = std::vector<hi::HierarchyInstance>(1);
        bad[0].hierarchyCount = 0; // empty range
        CHECK(!hi::Validate(bad, 10));
    }
    {
        auto bad = std::vector<hi::HierarchyInstance>(1);
        bad[0].hierarchyStart = 8;
        bad[0].hierarchyCount = 5; // out of range (8 + 5 > 10)
        CHECK(!hi::Validate(bad, 10));
    }
    {
        auto bad = std::vector<hi::HierarchyInstance>(1);
        bad[0].hierarchyCount = 1;
        bad[0].translate = glm::vec4(std::numeric_limits<float>::infinity(), 0, 0, 0);
        CHECK(!hi::Validate(bad, 10));
    }

    // --- DetectGrid: repeated identical subtrees are detected without names ---
    {
        std::vector<hi::GridNode> nodes;
        const auto addNode = [&](uint32_t parent, uint32_t mesh, glm::dvec3 t) {
            hi::GridNode n{};
            n.parent = parent;
            n.mesh = mesh;
            n.material = (mesh == hi::Invalid) ? hi::Invalid : 5u;
            n.local[3] = glm::dvec4(t, 1.0);
            nodes.push_back(n);
            return static_cast<uint32_t>(nodes.size() - 1);
        };
        const uint32_t root = addNode(hi::Invalid, hi::Invalid, glm::dvec3(0, 0, 0));
        for (int cell = 0; cell < 3; ++cell) {
            const uint32_t c = addNode(root, hi::Invalid, glm::dvec3(cell * 40.0, 0, 0));
            addNode(c, 0, glm::dvec3(0, 0, 0)); // mesh A
            addNode(c, 1, glm::dvec3(1, 0, 0)); // mesh B
        }
        const hi::GridDetection det = hi::DetectGrid(nodes);
        CHECK(det.detected);
        CHECK(det.cellCount == 3);
        CHECK(det.prototypeCount == 1);
        CHECK(det.meshPerCell == 2);
        CHECK(det.flatInstances == 6);
    }

    // --- DetectGrid: a single (non-repeated) cell is not detected ---
    {
        std::vector<hi::GridNode> nodes;
        const auto addNode = [&](uint32_t parent, uint32_t mesh, glm::dvec3 t) {
            hi::GridNode n{};
            n.parent = parent;
            n.mesh = mesh;
            n.local[3] = glm::dvec4(t, 1.0);
            nodes.push_back(n);
            return static_cast<uint32_t>(nodes.size() - 1);
        };
        const uint32_t root = addNode(hi::Invalid, hi::Invalid, glm::dvec3(0, 0, 0));
        const uint32_t cell = addNode(root, hi::Invalid, glm::dvec3(0, 0, 0));
        addNode(cell, 0, glm::dvec3(0, 0, 0));
        const hi::GridDetection det = hi::DetectGrid(nodes);
        CHECK(!det.detected);
        CHECK(det.cellCount < 2);
        CHECK(det.flatInstances == 1);
    }

    std::printf("gpu_scene_scene_prototype_tests: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
