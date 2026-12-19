// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Scene/contact_events.h>
#include <Engine/WorldFields/StampDecals.h>
#include <cassert>
#include <iostream>

int main() {
    using namespace tour;
    TransformHierarchy scene;
    const auto foot = addNode(scene, -1, 0);
    const auto floor = addNode(scene, foot, 1);
    scene.metadata[foot].uuid = "00112233445566778899aabbccddeeff";
    scene.nodeNames.push_back("Floor");
    scene.metadata[floor].name = uint32_t(scene.nodeNames.size() - 1);
    scene.globalTransform[foot] = glm::translate(glm::mat4(1), {0, 2, 0});
    scene.globalTransform[floor] = glm::mat4(1);
    SetPhysicsBody(scene, floor, {});
    NodeCollections groups(scene);
    std::string err;
    const NodeId selection[] = {NodeId(foot), NodeId(floor)};
    const auto text = NodeCollections::Author(scene, "Contact", selection, err);
    assert(!text.empty() && groups.Load(text, err));
    assert(groups["Contact"].Contains(MakeNodeHandle(scene, floor)));
    assert(NodeCollections::Author(scene, "[bad]", selection, err).empty());
    assert(groups.Load("[Feet]\nuuid=00112233445566778899aabbccddeeff\n[Ground]\r\nname=Floor\r\n",
                       err));
    auto& feet = groups["Feet"];
    auto& targets = groups["Ground"];
    const auto source = MakeNodeHandle(scene, foot), body = MakeNodeHandle(scene, floor);
    assert(feet.Contains(source) && targets.Contains(body) && !feet.Add(source));
    assert(!groups.Load("[Feet]\nname=unknown", err) && feet.Contains(source));
    scene.metadata[foot].name = scene.metadata[floor].name;
    assert(!groups.Load("[Feet]\n[Ground]\nname=Floor", err));
    assert(feet.Contains(source) && targets.Contains(body));
    scene.metadata[foot].name = UINT32_MAX;
    ContactEvents events(&targets);
    assert(!events.Probe({0, 2, 0}, {}, 4));
    assert(!events.Probe({0, 2, 0}, {0, -1, 0}, 1));
    auto hit = events.Update(feet, 3);
    assert(hit.size() == 1 && hit[0].target == body && hit[0].source == source);
    assert(hit[0].point.y == .5f && hit[0].normal.y == 1 && hit[0].direction.y == -1);
    assert(events.Update(feet, 3).empty());
    scene.globalTransform[foot][3].x = .15f;
    hit = events.Update(feet, 3);
    assert(hit.size() == 1 && hit[0].phase == ContactEvent::Phase::Move);
    assert(targets.Remove(body));
    hit = events.Update(feet, 3);
    assert(hit.size() == 1 && hit[0].phase == ContactEvent::Phase::End);
    assert(events.Update(feet, 3).empty());
    assert(targets.Add(body));
    for (auto shape : {1u, 2u}) {
        ScenePhysicsBody b;
        b.shape = shape;
        SetPhysicsBody(scene, floor, b);
        auto h = events.Probe({0, 2, 0}, {0, -2, 0}, 3);
        assert(h && std::abs(h->point.y - (shape == 1 ? .5f : 1.f)) < 1.e-5f);
    }
    RetireNodeSlot(scene, floor);
    assert(!targets.Contains(body) && !events.Probe({0, 2, 0}, {0, -1, 0}, 3));
    targets.Prune();

    worldchannels::WorldChannels channels(42);
    SurfaceCompressionDesc desc;
    desc.texels = 3;
    desc.width = 3;
    desc.material = 0;
    desc.collision = true;
    auto* a = SurfaceCompression::Create(channels, desc);
    desc.id = 17;
    desc.origin = {8, 0, 0};
    desc.rotation = glm::angleAxis(glm::radians(90.f), glm::vec3(0, 0, 1));
    auto* b = SurfaceCompression::Create(channels, desc);
    assert(a && b);
    ContactEvents ground(nullptr, &channels);
    auto step = ground.Probe({1.5f, 1, 1.5f}, {0, -1, 0}, 2);
    assert(step && step->surface == a->Id && step->Stamp(channels, 1, .125f));
    step = ground.Probe({1.5f, 1, 1.5f}, {0, -1, 0}, 2);
    assert(step && std::abs(step->point.y + .125f) < 1.e-5f);
    auto edge = ground.Probe({2, 1, 1.5f}, {0, -1, 0}, 2);
    assert(edge && std::abs(edge->point.y + .0625f) < 1.e-5f);
    // Cross multiple grid cells from outside the patch and strike the centre.
    auto diagonal = ground.Probe({-1.5f, 1, -1.5f}, {3, -1.125f, 3}, 5);
    assert(diagonal && std::abs(diagonal->point.y + .125f) < 1.e-5f);
    auto wall = ground.Probe({6, 1.5f, 1.5f}, {1, 0, 0}, 4);
    assert(wall && wall->surface == 17 && wall->normal.x < -.99f);
    assert(wall->Stamp(channels, 1, .2f));
    wall = ground.Probe({6, 1.5f, 1.5f}, {1, 0, 0}, 4);
    assert(wall && std::abs(wall->point.x - 8.2f) < 1.e-4f);
    a->Reset();
    step = ground.Probe({1.5f, 1, 1.5f}, {0, -1, 0}, 2);
    assert(step && step->distance == 1);
    assert(channels.Unregister(17) && !wall->Stamp(channels, .1f, .1f));
    auto palette = std::make_shared<StampPalette>();
    const uint8_t sheet[] = {0, 255, 255, 0, 0, 255, 255, 0};
    auto right = palette->Add("right", 2, 2, sheet, 4);
    auto left = palette->Add("left", 2, 2, std::span(sheet).subspan(2), 4);
    assert(right && left && palette->Find("left") == left && !palette->Find("missing"));
    assert(!palette->Add("left", 2, 2, sheet) && !palette->Add("truncated", 3, 3, sheet));
    assert(palette->SizeBytes() == 8);
    desc.palette = palette;
    desc.origin = {5, 0, 0};
    desc.rotation = glm::quat(1, 0, 0, 0);
    auto* textured = SurfaceCompression::Create(channels, desc);
    assert(textured && !wall->Stamp(channels, .1f, .1f));
    auto footprint = ground.Probe({6.5f, 1, 1.5f}, {0, -1, 0}, 2);
    assert(footprint && footprint->Stamp(channels, right, {0, 0, -1}, {2, 2}, .2f));
    assert(textured->LocalVertex(1, 2).y == 0 && textured->LocalVertex(3, 2).y == -.2f);
    assert(std::abs(textured->LocalVertex(2, 2).y + .1f) < 1.e-6f);
    textured->Reset();
    assert(footprint->Stamp(channels, right, {0, 0, -1}, {2, 2}, .2f, true));
    assert(textured->LocalVertex(1, 2).y == -.2f && textured->LocalVertex(3, 2).y == 0);
    StampPalette different;
    auto bad = different.Add("right", 2, 2, sheet);
    assert(!footprint->Stamp(channels, bad, {0, 0, -1}, {2, 2}, .2f));
    assert(!footprint->Stamp(channels, left, {0, 1, 0}, {2, 2}, .2f));
    auto batch = textured->Pending(0);
    auto receipt = std::make_shared<bool>(false);
    textured->TrackSubmission(batch, receipt);
    assert(footprint->Stamp(channels, left, {1, 0, 0}, {2, 2}, .2f));
    *receipt = true;
    assert(textured->Pending(batch.epoch).count == 1);
    assert(textured->LocalVertex(2, 1).y == -.2f);
    textured->Reset();
    const uint8_t solid[] = {255};
    auto dot = palette->Add("dot", 1, 1, solid);
    assert(dot && palette->Find("right") == right);
    assert(textured->StampTexture(dot, {5, 0, 0}, {0, 0, -1}, {1.5f, 1.5f}, .2f));
    assert(textured->LocalVertex(1, 1).y == -.2f && textured->LocalVertex(2, 1).y == 0);
    assert(textured->LocalVertex(0, 0).y == 0);
    for (unsigned i = 1; i < SurfaceCompression::MaxStamps; ++i)
        assert(textured->StampTexture(dot, {5, 0, 0}, {0, 0, -1}, {1.5f, 1.5f}, .1f));
    assert(!footprint->Stamp(channels, right, {0, 0, -1}, {2, 2}, .2f));
    assert(textured->Rejected() == 1 && textured->LocalVertex(2, 2).y == 0);
    textured->Reset();
    assert(!textured->StampTexture(dot, {5, 0, 0}, {0, 0, -1}, {1, 1}, -.1f));
    desc.id = 18;
    desc.origin = {10, 0, 0};
    desc.maxRise = -.1f;
    assert(!SurfaceCompression::Create(channels, desc));
    desc.maxRise = .12f;
    auto* snow = SurfaceCompression::Create(channels, desc);
    auto clump = [&]() {
        return snow->StampTexture(dot, {11.5, 0, 1.5}, {0, 0, -1}, {2, 2}, -.18f);
    };
    assert(snow && clump() && snow->LocalVertex(2, 2).y == .12f);
    // The entire probe segment lies above the original plane.
    auto ridge = ground.Probe({11.5f, .2f, 1.5f}, {0, -1, 0}, .1f);
    assert(ridge && ridge->surface == 18 && std::abs(ridge->point.y - .12f) < 1.e-5f);
    assert(snow->StampLocal({1.5, 1.5}, 1, .04f) && clump());
    assert(snow->LocalVertex(2, 2).y == -.04f && snow->LocalVertex(1, 2).y == .12f);
    snow->Reset();
    assert(snow->LocalVertex(2, 2).y == 0 && snow->LocalVertex(1, 2).y == 0);
    // A projector layer works without a compression field and shares the
    // original palette. Overflow replaces only the oldest mark.
    worldchannels::WorldChannels standalone(88);
    assert(!StampDecals::Create(standalone, palette, 0));
    assert(!StampDecals::Create(standalone, palette, StampDecals::MaxCount + 1));
    auto* decals = StampDecals::Create(standalone, palette, 2);
    assert(decals && !StampDecals::Create(standalone, palette));
    const glm::vec3 normal(0, 2, 0), forward(0, 1, -3);
    const glm::vec2 size(.14f, .32f);
    assert(!decals->Project(bad, {}, normal, forward, size, .04f));
    assert(!decals->Project(right, {}, normal, normal, size, .04f));
    assert(!decals->Project(right, {}, {}, forward, size, .04f));
    assert(!decals->Project(right, {}, normal, forward, size, -1));
    assert(decals->Project(dot, {}, normal, forward, size, .04f));
    assert(decals->Project(right, {1, 0, 0}, normal, forward, size, .04f, true));
    assert(decals->Project(
        left, {2, 0, 0}, normal, forward, size, .04f, false, {.relief = StampRelief::Normal}));
    int seen = 0;
    decals->ForEach([&](const StampDecals::Entry& e) {
        assert(e.forward == glm::vec3(0, 0, -1) && e.normal == glm::vec3(0, 1, 0));
        assert(e.slot == (seen ? left : right).slot && e.mirror == !seen);
        assert(e.style.relief == (seen ? StampRelief::Normal : StampRelief::Parallax));
        ++seen;
        assert(e.centre.x == seen);
    });
    assert(seen == 2 && decals->Count() == 2);
    decals->Reset();
    assert(!decals->Count() && standalone.Unregister(StampDecals::Id));
    std::cout << "PASS packed collections, Jolt contacts, rotated collision and reset\n";
}
