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

    // --- World composition: noncommuting rotations and nonuniform scale ---
    {
        hi::HierarchyInstance p{};
        p.translate = glm::vec4(100000000.0f, 20, -3, 0);
        p.rotate = glm::vec4(90, 90, 90, 0);
        p.scale = glm::vec4(2, 3, 4, 0);
        tour::gpu_scene::HierarchyTransform local{};
        local.local[3] = glm::vec4(1, 2, 3, 1);
        const glm::dmat4 world = hi::ComposeWorld(p, local);
        // S*(1,2,3)=(2,6,12), Rz=(-6,2,12), Ry=(12,2,6),
        // Rx=(12,-6,2), then translate.
        CHECK(Near(world[3].x, 100000012.0));
        CHECK(Near(world[3].y, 14.0));
        CHECK(Near(world[3].z, -1.0));
        CHECK(hi::PlacementMatchesRoot(p, hi::ComposePlacement(p)));
        glm::dmat4 moved = hi::ComposePlacement(p);
        moved[3].x += 1.0;
        CHECK(!hi::PlacementMatchesRoot(p, moved));
    }

    // --- Page mapping: the placeholder need not precede the merged range ---
    {
        const uint32_t mapped[] = {7, 42, 43, 99};
        uint32_t root = hi::Invalid, first = hi::Invalid;
        CHECK(hi::MapContiguousRange(mapped, 4, 1, 2, 100, root, first));
        CHECK(root == 7 && first == 42);
        CHECK(!hi::MapContiguousRange(mapped, 4, 1, 3, 100, root, first));
        CHECK(!hi::MapContiguousRange(mapped, 4, 3, 2, 100, root, first));
        CHECK(!hi::MapContiguousRange(mapped, 4, 0, 1, 100, root, first));
        const uint32_t hole[] = {0, 5, hi::Invalid};
        CHECK(!hi::MapContiguousRange(hole, 3, 1, 2, 100, root, first));
    }

    // --- Transform ranges: mixed prototypes, reuse, retirement and retry ---
    {
        using namespace tour::gpu_scene;
        Database<2> db;
        HierarchyTransform a[2]{}, b[2]{};
        a[1].local[3].x = 1.0f;
        b[1].local[3].x = 2.0f;
        hi::HierarchyInstance row{};
        row.hierarchyStart = 1;
        row.hierarchyCount = 2;
        hi::TransformRangePublisher<2> publisher;
        CHECK(publisher.Publish(db, row, a, 2, 20));
        row.hierarchyStart = 3;
        CHECK(publisher.Publish(db, row, b, 2, 20));
        row.hierarchyStart = 5;
        CHECK(publisher.Publish(db, row, a, 2, 20));
        CHECK(db.hierarchyInstances.LiveCount() == 3);
        CHECK(db.hierarchyTransforms.LiveCount() == 4);
        CHECK(db.hierarchyInstances.Rows().size() == 3);
        if (db.hierarchyInstances.Rows().size() == 3) {
            const auto& rows = db.hierarchyInstances.Rows();
            CHECK(rows[0].value.transformStart == rows[2].value.transformStart);
            CHECK(rows[0].value.transformStart != rows[1].value.transformStart);
            CHECK(rows[2].value.hierarchyStart == 5);
        }
        row.hierarchyCount = 1;
        CHECK(publisher.Publish(db, row, a, 1, 20));
        CHECK(db.hierarchyTransforms.LiveCount() == 5);
        row.hierarchyCount = 2;
        b[0].local[0].x = std::numeric_limits<float>::quiet_NaN();
        CHECK(!publisher.Publish(db, row, b, 2, 20));
        CHECK(db.hierarchyInstances.LiveCount() == 4);
        const auto old = db.hierarchyInstances.Rows()[0].identity.x;
        const auto writer = [](size_t, const void*, size_t) { return true; };
        CHECK(db.hierarchyInstances.Publish(0, true, writer));
        CHECK(db.hierarchyTransforms.Publish(0, true, writer));
        hi::RetireHierarchyRows(db);
        CHECK(db.hierarchyInstances.LiveCount() == 0);
        CHECK(db.hierarchyTransforms.LiveCount() == 0);
        CHECK(db.hierarchyInstances.PendingRows(0) == 4);
        CHECK(db.hierarchyTransforms.PendingRows(0) == 5);
        hi::TransformRangePublisher<2> rebuilt;
        CHECK(rebuilt.Publish(db, row, a, 2, 20));
        CHECK(db.hierarchyTransforms.LiveCount() == 2);
        CHECK(db.hierarchyInstances.Rows()[0].identity.x != old);
        for (const auto& entry : db.hierarchyInstances.Rows()) {
            if (entry.identity.y != 1u)
                continue;
            const uint32_t first = entry.value.transformStart;
            CHECK(first < db.hierarchyTransforms.Size());
            if (first < db.hierarchyTransforms.Size() &&
                entry.value.hierarchyCount <= db.hierarchyTransforms.Size() - first)
                for (uint32_t k = 0; k < entry.value.hierarchyCount; ++k)
                    CHECK(db.hierarchyTransforms.Rows()[first + k].identity.y == 1u);
        }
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
