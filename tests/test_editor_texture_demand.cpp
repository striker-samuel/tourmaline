// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_texture_demand.h"
#include <iostream>
#include <memory>

namespace {
int failures = 0;

void Check(bool ok, const char* message) {
    if (!ok) {
        ++failures;
        std::cerr << "FAIL " << message << '\n';
    }
}

void TestEdits() {
    editor::TextureDemand demand;
    auto page = std::make_unique<tour::WorldPage>(nullptr);
    tour::World world;
    const glm::vec3 eye(0);
    Check(demand.BySlot(world, eye).empty(), "empty world");
    for (int i = 0; i < 2; ++i) {
        tour::Material material{};
        material.values.textures = {0, 1 + i, -1, -1};
        material.values.textures2.x = 7 + i;
        world.materialLocations.push_back(
            {page.get(), page->materials.create(std::move(material))});
    }
    auto& models = world.m_hierarchy.globalTransform;
    models.resize(2, glm::mat4(1));
    models[0][3].x = .5f;
    models[1][3].x = 5;
    world.drawItems = {{0, 0, 0, tour::IteratorFlagBit_Renderable},
                       {1, 0, 1, tour::IteratorFlagBit_Renderable}};
    world.RebuildDrawOrder();
    auto slots = demand.BySlot(world, eye);
    Check(slots.size() == 5 && slots.at(0) == 1 && slots.at(2) == 5 && slots.at(7) == 1,
          "one-metre floor and minimum across shared slots");
    page->materials.get(world.materialLocations[1].handle)->values.textures2.x = 19;
    auto& secondary = page->materials.get(world.materialLocations[1].handle)->values.textures2;
    secondary.y = 31;
    secondary.z = 750;
    secondary.w = 122;
    slots = demand.BySlot(world, eye);
    Check(slots.size() == 6 && slots.at(31) == 5 && !slots.contains(750) && !slots.contains(122),
          "cavity map participates without interpreting numeric controls as texture slots");
    Check(!slots.contains(8) && slots.at(19) == 5, "slot retarget on a stationary frame");

    models[0][3].x = 10;
    ++world.m_hierarchy.globalTransformRevision;
    Check(demand.BySlot(world, eye).at(0) == 5, "moved closest mesh");
    Check(demand.BySlot(world, {9, 0, 0}).at(0) == 1, "moved camera");
    Check(demand.BySlot(world, eye).at(1) == 10, "camera returned");
    for (auto& item : world.drawItems)
        item.material = 1 - item.material;
    world.RebuildDrawOrder();
    Check(demand.BySlot(world, eye).at(1) == 5, "same-size material reassignment");
    for (auto& item : world.drawItems)
        if (item.node == 1)
            item.flags = tour::IteratorFlagBit_None;
    world.RebuildDrawOrder();
    slots = demand.BySlot(world, eye);
    Check(!slots.contains(1) && slots.at(0) == 10, "same-size visibility change");
    for (auto& item : world.drawItems)
        if (item.node == 0)
            item.node = 1;
    ++world.gpuSceneTopologyRevision;
    Check(demand.BySlot(world, eye).at(0) == 5, "replaced renderable");
    demand = {};
    Check(demand.BySlot(world, eye).at(0) == 5, "reloaded world");
}

void TestLargeWorld() {
    tour::World world;
    editor::TextureDemand demand;
    const glm::vec3 eye(5, 7, 11);
    world.materialLocations.resize(137);
    auto& models = world.m_hierarchy.globalTransform;
    models.resize(131072, glm::mat4(1));
    std::vector<float> expected(world.materialLocations.size(),
                                std::numeric_limits<float>::infinity());
    for (uint32_t i = 0; i < models.size(); ++i) {
        const glm::vec3 p(i % 149, i % 23, i % 89);
        models[i][3] = glm::vec4(p, 1);
        const uint32_t m = i % 138;
        const tour::IteratorFlags flags =
            i % 5 ? tour::IteratorFlagBit_Renderable : tour::IteratorFlagBit_None;
        world.drawItems.push_back({i, 0, m, flags});
        world.itemFlags.push_back(flags);
        if (flags && m < expected.size())
            expected[m] = std::min(expected[m], glm::dot(eye - p, eye - p));
    }
    Check(demand.Nearest(world, eye) == expected, "parallel reduction against a serial scan");
    Check(demand.Nearest(world, eye) == expected, "stationary large world");
    world.materialLocations.resize(138);
    const auto& expanded = demand.Nearest(world, eye);
    Check(expanded.size() == 138 && std::isfinite(expanded.back()), "newly resolved material");
}
} // namespace

int main() {
    TestEdits();
    TestLargeWorld();
    return failures ? 1 : 0;
}
