// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Camera/camera_sequence.h>
#include <Engine/ImGui/subtitles.h>
#include <cassert>
#include <limits>

int main() {
    using Asset = tour::CameraSequence;
    using Player = tour::CameraSequencePlayer;
    const auto floor = [](float, float) { return -100.f; };
    tour::CinematicCameraAsset bank;
    bank.machine.states = {"chase", "wide"};
    bank.machine.entry = 0;
    bank.shots.resize(2);
    bank.shots[0].moveSeconds = 1;
    bank.shots[0].endOffset = {0, 4, 25};
    bank.shots[1].offset = {4, 10, 20};
    bank.shots[1].moveSeconds = 4;
    bank.shots[1].endOffset = {0, 8, 24};
    bank.shots[1].fovY = 62;
    const Asset sequence{
        6,
        {1, "Pack"},
        {2, "View"},
        {{20, 2, 1, 2, 4, Asset::Chase{}}, {10, 2, 1, 0, 2, Asset::Shot{"wide", .25, 2}}},
        {{2, 2}, {0, 1}, {2, 3}, {4, 4, true}, {5, 5}, {6, 6, true}}};
    auto group = std::make_shared<tour::SequenceSubjects>();
    group->members.push_back({{0, 2, 0}, 1});
    auto otherGroup = std::make_shared<tour::SequenceSubjects>(*group);
    otherGroup->members[0].center.x = 40;
    auto view = std::make_shared<tour::SequenceView>();
    const auto second = std::make_shared<tour::SequenceView>();
    const Player::Bindings bind{1, 2, group, view};
    {
        auto story = sequence;
        story.subtitles = {{0, 2, "A"}, {2, 4, "B"}};
        auto optics = bank;
        optics.shots[1].lensKeys = {{0, 40, {2, 1, 0, -1, 0}}, {4, 70, {16, 5, 6, 1, 1}}};
        Player reel(story, optics);
        assert(reel.Play(bind, floor));
        assert(reel.TakeCut() && !view->CanInterpolate());
        assert(reel.TakeMarkers() == std::vector<uint32_t>{1});
        const auto start = view->frame;
        assert(reel.NextTickTime() == 1. / 60);
        reel.AdvanceTick(floor);
        const auto end = view->frame;
        assert(view->CanInterpolate() && end.lens && start.lens);
        assert(view->Interpolated(0).eye == start.eye && view->Interpolated(1).eye == end.eye);
        for (int draw = 0; draw < 5; ++draw) {
            const auto inner = view->Interpolated(.5f);
            assert(inner.eye == glm::mix(start.eye, end.eye, .5f));
            assert(inner.target == glm::mix(start.target, end.target, .5f));
            assert(inner.fovY == std::lerp(start.fovY, end.fovY, .5f));
            assert(inner.lens->focusDistance ==
                   std::lerp(start.lens->focusDistance, end.lens->focusDistance, .5f));
            assert(inner.lens->blurRadius ==
                   std::lerp(start.lens->blurRadius, end.lens->blurRadius, .5f));
            assert(inner.lens->motionBlur ==
                   std::lerp(start.lens->motionBlur, end.lens->motionBlur, .5f));
            assert(inner.lens->exposureStops ==
                   std::lerp(start.lens->exposureStops, end.lens->exposureStops, .5f));
            assert(inner.lens->focusRange ==
                   std::lerp(start.lens->focusRange, end.lens->focusRange, .5f));
        }
        assert(reel.Time() == 1. / 60 && !reel.TakeCut() && reel.TakeMarkers().empty());
        reel.Pause(true);
        reel.AdvanceTick(floor);
        assert(reel.NextTickTime() == 1. / 60);
        reel.Pause(false);
        for (int tick = 2; tick < 120; ++tick) {
            assert(reel.NextTickTime() == tick / 60.);
            reel.AdvanceTick(floor);
        }
        assert(reel.CurrentSubtitle()->text == "A" && reel.TakeMarkers().empty());
        reel.AdvanceTick(floor);
        assert(reel.Time() == 2 && reel.CurrentSubtitle()->text == "B");
        assert(reel.TakeCut() && !view->CanInterpolate() &&
               view->Interpolated(0).eye == view->frame.eye);
        assert((reel.TakeMarkers() == std::vector<uint32_t>{2, 3}));
        for (int tick = 120; tick < 360; ++tick)
            reel.AdvanceTick(floor);
        assert(!reel.Active() && reel.TakeCompletion() && !view->CanInterpolate());
        assert((reel.TakeMarkers() == std::vector<uint32_t>{4, 5, 6}));
        assert(reel.Play(bind, floor));
        reel.AdvanceTick(floor, 120);
        assert(reel.Time() == 1. / 120);
        assert(reel.Seek(.75, {}, floor) && !view->CanInterpolate());
        reel.AdvanceTick(floor, 30);
        assert(reel.Time() == .75 + 1. / 30);
        reel.Advance(.125, floor);
        assert(!view->CanInterpolate());
        const double t = reel.Time();
        reel.AdvanceTick(floor, 30);
        assert(reel.Time() == t + 1. / 30);
        reel.AdvanceTick(floor, 60);
        assert(reel.Time() == t + 1. / 30 + 1. / 60);
        bool invalid = false;
        try {
            reel.AdvanceTick(floor, 0);
        } catch (const std::invalid_argument&) {
            invalid = true;
        }
        assert(invalid);
        invalid = false;
        try {
            (void)view->Interpolated(std::numeric_limits<float>::quiet_NaN());
        } catch (const std::invalid_argument&) {
            invalid = true;
        }
        assert(invalid);
        reel.Stop();
        assert(!view->CanInterpolate());
    }
    {
        auto story = sequence;
        story.subtitles = {{0, 1, "First line", "Pier"},
                           {1, 2.5, "Through the cut"},
                           {4, 5, "We found them.\nBoth of them.", "Tower"}};
        Player reel(story, bank);
        assert(!reel.CurrentSubtitle());
        assert(reel.Play(bind, floor));
        assert(reel.CurrentSubtitle()->speaker == "Pier");
        reel.Advance(1, floor);
        assert(reel.CurrentSubtitle()->text == "Through the cut");
        reel.Pause(true);
        reel.Advance(3, floor);
        assert(reel.CurrentSubtitle()->text == "Through the cut");
        reel.Pause(false);
        reel.Advance(1, floor);
        assert(reel.Shot() == "chase" && reel.CurrentSubtitle()->text == "Through the cut");
        reel.Advance(.5, floor);
        assert(!reel.CurrentSubtitle());
        reel.Advance(1.5, floor);
        assert(reel.CurrentSubtitle()->speaker == "Tower");

        ImGui::CreateContext();
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = {1280, 720};
        unsigned char* pixels;
        int w, h;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
        ImGui::NewFrame();
        auto& dl = *ImGui::GetForegroundDrawList();
        const ImVec2 origin{100, 40}, extent{380, 210};
        tour::DrawSubtitle(dl, origin, extent, nullptr);
        assert(dl.VtxBuffer.empty());
        tour::DrawSubtitle(dl, origin, extent, reel.CurrentSubtitle());
        assert(dl.VtxBuffer.Size > 4);
        const auto outline = dl.VtxBuffer.Size;
        const auto drawBox = [&](const Asset::Subtitle* cue) {
            tour::DrawSubtitle(
                dl, origin, extent, cue, IM_COL32_WHITE, tour::SubtitleBackdrop::DarkBox);
        };
        drawBox(nullptr);
        assert(dl.VtxBuffer.Size == outline);
        drawBox(reel.CurrentSubtitle());
        assert(dl.VtxBuffer.Size > outline);
        auto boxes = [&](int start) {
            std::vector<float> widths;
            float bottom = origin.y;
            for (int i = start; i < dl.VtxBuffer.Size; ++i) {
                if (dl.VtxBuffer[i].col != IM_COL32(0, 0, 0, 184))
                    continue;
                assert(i + 3 < dl.VtxBuffer.Size);
                const auto a = dl.VtxBuffer[i].pos, b = dl.VtxBuffer[i + 2].pos;
                assert(a.y > bottom && b.y > a.y && b.x > a.x);
                widths.push_back(b.x - a.x);
                bottom = b.y;
                i += 3;
            }
            return widths;
        };
        const auto widths = boxes(outline);
        assert(widths.size() == 3 && widths[0] < widths[2] && widths[2] < widths[1]);
        for (auto v : dl.VtxBuffer) {
            assert(v.pos.x > origin.x && v.pos.x < origin.x + extent.x);
            assert(v.pos.y > origin.y + extent.y * .5f && v.pos.y < origin.y + extent.y);
        }
        const auto first = dl.VtxBuffer.Size;
        const Asset::Subtitle longLine{
            0, 1, "The hydrophone picked up a whistle under the boards. Can you hear it too?"};
        drawBox(&longLine);
        // Every soft wrap produces a new, non-overlapping box too.
        assert(boxes(first).size() >= 2);
        for (int i = first; i < dl.VtxBuffer.Size; ++i) {
            const auto v = dl.VtxBuffer[i].pos;
            assert(v.x > origin.x && v.x < origin.x + extent.x);
            assert(v.y > origin.y && v.y < origin.y + extent.y);
        }
        ImGui::Render();
        ImGui::DestroyContext();

        assert(reel.Seek(.25, {}, floor) && reel.CurrentSubtitle()->speaker == "Pier");
        reel.Skip(floor);
        assert(!reel.CurrentSubtitle());
        assert(reel.Play(bind, floor) && reel.CurrentSubtitle());
        reel.Stop();
        assert(!reel.CurrentSubtitle());
        for (auto bad :
             std::vector<Asset::Subtitle>{{.9, 2, "Overlap"},
                                          {1, 1, "Empty"},
                                          {1, 7, "Past end"},
                                          {1, 2, "   "},
                                          {1, 2, "Hello", "Bad\nname"},
                                          {1, std::numeric_limits<double>::quiet_NaN(), "Nan"}}) {
            story.subtitles[1] = bad;
            try {
                Player invalid(story, bank);
                assert(false);
            } catch (const std::invalid_argument&) {
            }
        }
    }
    // Lens time respects clip offset and playback speed, even when the dolly is stationary.
    {
        auto keyed = bank;
        auto& shot = keyed.shots[1];
        shot.moveSeconds = 0;
        shot.lensKeys = {{.5f, 50, {3, 1, 0, -1, 0}}, {2.f, 30, {9, 3, 12, 1, 1}}};
        Player rack(sequence, keyed);
        assert(rack.Play(bind, floor));
        assert(view->frame.lens && view->frame.lens->focusDistance == 3 && view->frame.fovY == 50);
        rack.Advance(.5, floor);
        const auto mid = view->frame.lens.value();
        assert(mid.focusDistance == 6 && mid.focusRange == 2 && mid.blurRadius == 6);
        assert(mid.exposureStops == 0 && mid.motionBlur == .5f && view->frame.fovY == 40);
        assert(rack.Seek(1.75, {}, floor) && view->frame.lens->focusDistance == 9);
        assert(rack.Seek(.5, {}, floor) && view->frame.lens->focusDistance == 6);
        rack.Advance(1.5, floor);
        assert(!view->frame.lens); // unkeyed chase restores scene settings at cut
        rack.Stop();
        const auto rejects = [&](tour::CinematicLensKey key) {
            shot.lensKeys[1] = key;
            try {
                Player bad(sequence, keyed);
            } catch (const std::invalid_argument&) {
                return true;
            }
            return false;
        };
        auto k = shot.lensKeys.back();
        assert(rejects(shot.lensKeys.front()));
        k.lens.blurRadius = -1;
        assert(rejects(k));
        k.lens.blurRadius = 1;
        k.lens.focusDistance = std::numeric_limits<float>::quiet_NaN();
        assert(rejects(k));
    }
    {
        // Infinite reverse-Z with 10 cm near plane.
        glm::mat4 inv(1.f);
        inv[2] = {0, 0, 0, 10};
        inv[3] = {0, 0, -1, 0};
        assert(tour::FocusPlaneDistance(inv, {.5f, .5f}, .02f) ==
               tour::FocusPlaneDistance(inv, {.95f, .2f}, .02f));
        assert(std::abs(*tour::FocusPlaneDistance(inv, {.9f, .2f}, .02f) - 5) < .001f);
        assert(tour::FocusPlaneDistance(inv, {}, .000001f));
        assert(!tour::FocusPlaneDistance(inv, {}, 0));
        assert(!tour::FocusPlaneDistance(inv, {}, std::numeric_limits<float>::quiet_NaN()));
        assert(tour::FocusDragRadius(8, .25f) == 24);
        assert(tour::FocusDragRadius(8, -1) == 0 && tour::FocusDragRadius(8, 1) == 64);
    }
    Player a(sequence, bank), b(sequence, bank);
    assert(!a.Play({9, 2, group, view}, floor) && !view->Owned());
    assert(!a.Play({1, 2, {}, view}, floor) && !view->Owned());
    assert(a.Play(bind, floor) && view->Owned() && a.TakeCut() && !a.TakeCut());
    assert(!b.Play(bind, floor));
    assert(b.Play({1, 2, otherGroup, second}, floor));
    assert(a.Shot() == "wide" && a.Time() == 0 && view->frame.fovY == 62);
    assert(a.TakeMarkers() == std::vector<uint32_t>{1});
    const auto same = [](auto x, auto y) {
        return glm::length(x.eye - y.eye) < .0001f && glm::length(x.target - y.target) < .0001f &&
               x.fovY == y.fovY;
    };
    tour::CinematicCamera rig(bank);
    assert(same(view->frame, rig.SampleShot(1, .25f, group->members, group->motion, 1, floor)));
    auto initial = second->frame;
    a.Pause(true);
    a.Advance(3, floor);
    assert(a.Time() == 0 && a.TakeMarkers().empty());
    a.Pause(false);
    a.Advance(1.9, floor);
    assert(!a.TakeCut());
    a.Advance(.2, floor);
    assert(a.Shot() == "chase" && a.TakeCut() && !a.TakeCut());
    assert(a.TakeMarkers() == std::vector<uint32_t>({2, 3}));
    assert(b.Time() == 0 && same(initial, second->frame));
    rig.Update(0, group->members, group->motion, 1, floor);
    assert(same(view->frame, rig.Update(.1f, group->members, group->motion, 1, floor)));
    const auto chase = view->frame;
    assert(!a.Seek(3, {}, floor) && a.Time() == 2.1 && same(view->frame, chase));
    std::vector<Player::ReplayStep> history{{0, *group}, {1.9, *group}, {2.1, *group}};
    group->motion.direction = {1, 0, 0};
    a.Advance(.1, floor);
    const auto moved = view->frame;
    history.push_back({2.2, *group});
    assert(a.Seek(2.2, history, floor) && a.TakeMarkers().empty() && same(view->frame, moved));
    assert(a.Seek(1.9, {}, floor) && a.TakeCut());
    a.Advance(2. - 1.9, floor);
    assert(a.Time() == 2 && a.Shot() == "chase" && a.TakeCut() && !a.TakeCut());
    assert(a.TakeMarkers() == std::vector<uint32_t>({2, 3}));
    a.Skip(floor);
    a.Skip(floor);
    assert(!a.Active() && !view->Owned() && a.TakeCompletion() && !a.TakeCompletion());
    assert(a.TakeMarkers() == std::vector<uint32_t>({4, 6}));
    b.Stop();
    b.Stop();
    assert(!second->Owned() && second->frame.eye == glm::vec3(0) && !b.TakeCompletion());
    auto restore = sequence;
    restore.exit = Asset::Exit::Restore;
    Player c(restore, bank);
    const auto saved = view->frame;
    assert(c.Play(bind, floor));
    c.Advance(20, floor);
    assert(c.TakeCompletion() && !c.TakeCompletion() && same(saved, view->frame));
    assert(c.TakeMarkers() == std::vector<uint32_t>({1, 2, 3, 4, 5, 6}));
    assert(c.Play(bind, floor));
    history.push_back({6, *group});
    assert(c.Seek(6, history, floor) && c.Active() && !c.TakeCompletion() && view->Owned());
    c.Advance(0, floor);
    assert(c.Active() && !c.TakeCompletion());
    c.Advance(.1, floor);
    assert(c.TakeCompletion() && c.TakeMarkers() == std::vector<uint32_t>{1});
    assert(c.Play(bind, floor));
    bool invalidDelta = false;
    try {
        c.Advance(-1, floor);
    } catch (const std::invalid_argument&) {
        invalidDelta = true;
    }
    assert(invalidDelta && c.Time() == 0);
    group.reset();
    c.Advance(.1, floor);
    assert(!view->Owned() && !c.Active() && same(saved, view->frame));
    auto disposed = std::make_shared<tour::SequenceView>();
    assert(c.Play({1, 2, otherGroup, disposed}, floor));
    disposed.reset();
    c.Advance(.1, floor);
    assert(!c.Active() && !c.TakeCompletion());
    auto reject = [&](auto change) {
        auto bad = sequence;
        change(bad);
        try {
            Player p(bad, bank);
        } catch (const std::invalid_argument&) {
            return true;
        }
        return false;
    };
    assert(reject([](Asset& x) { x.clips[1].duration = 1; }));
    assert(reject([](Asset& x) { x.clips[1].duration = 3; }));
    assert(reject([](Asset& x) { x.clips[0].start = std::numeric_limits<double>::quiet_NaN(); }));
    assert(reject([](Asset& x) { x.clips[0].source = Asset::Shot{"unknown"}; }));
    assert(reject([](Asset& x) { x.clips[0].source = Asset::Shot{"wide", 0, 0}; }));
    assert(reject([](Asset& x) { x.view.id = 1; }));
    assert(reject([](Asset& x) { x.clips[0].id = 10; }));
    assert(reject([](Asset& x) { x.markers[0].seconds = 7; }));

    // Motion is evaluated before framing. Role order and edit order are independent.
    using Motion = tour::SequenceMotion;
    auto edit = sequence;
    edit.motion.roles = {{3, "Gate", 0}, {4, "Observer"}};
    edit.motion.clips = {{21, 4, 0, 6, Motion::LookAt{3}},
                         {22, 3, 4, 1, Motion::Path{{10, 2, 0}, {14, 2, 0}}},
                         {24, 3, 1, 1, Motion::Path{{0, 2, 0}, {8, 2, 0}, 4, .5, 2}}};
    auto gate = std::make_shared<tour::SequenceActor>();
    auto observer = std::make_shared<tour::SequenceActor>();
    gate->position = {-2, 2, 0};
    observer->position = {-4, 2, 0};
    const Player::Bindings cast{1, 2, otherGroup, view, {{4, observer}, {3, gate}}};
    Player director(edit, bank);
    auto missing = cast;
    missing.actors.pop_back();
    assert(!director.Play(missing, floor));
    assert(!view->Owned() && !gate->PositionOwned() && !observer->DirectionOwned());
    auto failed = cast;
    failed.actors[0].object = gate;
    assert(!director.Play(failed, floor));
    assert(!gate->PositionOwned() && !gate->DirectionOwned());
    assert(director.Play(cast, floor));
    assert(gate->PositionOwned() && !gate->DirectionOwned() && observer->DirectionOwned());
    assert(observer->forward == glm::vec3(1, 0, 0));
    // The host's original group is never mutated.
    const auto hostCenter = otherGroup->members[0].center;
    Player thief(edit, bank);
    auto competing = cast;
    competing.output = second;
    assert(!thief.Play(competing, floor) && !second->Owned());
    director.Advance(1.5, floor);
    assert(gate->position.x == 3 && otherGroup->members[0].center == hostCenter);
    auto framed = otherGroup->members;
    framed[0].center = gate->position;
    auto expected = rig.SampleShot(1, 3.25f, framed, otherGroup->motion, 1, floor);
    assert(same(view->frame, expected));
    director.Advance(1.5, floor);
    assert(gate->position.x == 5); // Endpoint held through a gap.
    const auto chaseWithActor = view->frame;
    std::vector<Player::ReplayStep> ticks{{0, *otherGroup}, {1.5, *otherGroup}, {3, *otherGroup}};
    assert(director.Seek(.5, {}, floor) && gate->position.x == -2);
    assert(director.Seek(3, ticks, floor) && gate->position.x == 5 &&
           same(view->frame, chaseWithActor));
    ticks[1].sample.members.clear();
    assert(!director.Seek(3, ticks, floor) && director.Time() == 3 && gate->position.x == 5);
    assert(director.Seek(.5, {}, floor) && gate->position.x == -2);
    director.Advance(3.5, floor);
    assert(gate->position.x == 10); // Jump past the first move to the next start.
    director.Skip(floor);
    assert(gate->position.x == 14 && !gate->PositionOwned() && !observer->DirectionOwned());
    assert(director.Play(cast, floor));
    director.Advance(1.5, floor);
    observer.reset();
    director.Advance(.1, floor);
    assert(!director.Active() && !view->Owned() && !gate->PositionOwned());
    assert(gate->position.x == 14 && !director.TakeCompletion());

    // An authored path and a simultaneous look-at can own distinct channels
    // of one actor. The aim endpoint stays fixed while the path continues.
    auto walking = edit;
    walking.motion.clips[0] = {21, 3, 0, 1.5, Motion::LookAt{4}};
    auto anchor = std::make_shared<tour::SequenceActor>();
    anchor->position = {3, 2, 1};
    auto walker = cast;
    walker.actors[0].object = anchor;
    Player moving(walking, bank);
    assert(moving.Play(walker, floor) && gate->PositionOwned() && gate->DirectionOwned());
    moving.Advance(3, floor);
    assert(gate->position.x == 5 && gate->forward == glm::vec3(0, 0, 1));
    anchor->position = {0, 7, 0};
    assert(moving.Seek(1.75, {}, floor) && gate->forward == glm::vec3(0, 0, 1));
    moving.Stop();
    assert(gate->position.x == 14 && gate->forward == glm::vec3(0, 0, -1) &&
           anchor->position == glm::vec3(0, 7, 0));

    // Distinct roles may alias only for nonoverlapping writes. Report the two IDs.
    edit.motion.clips[0] = {23, 4, 0, 1.5, Motion::Path{{-3, 2, 0}, {-1, 2, 0}}};
    Player overlapping(edit, bank);
    assert(!overlapping.Play(failed, floor));
    assert(overlapping.ActorError().find("position overlap between clips 23 and 24") !=
           std::string::npos);
    assert(!gate->PositionOwned() && !view->Owned());
    edit.motion.clips[0].duration = 1;
    edit.exit = Asset::Exit::Restore;
    Player adjacent(edit, bank);
    assert(adjacent.Play(failed, floor));
    adjacent.Advance(1, floor);
    assert(gate->position.x == 1);
    adjacent.Skip(floor);
    assert(gate->position.x == 14 && !gate->PositionOwned());

    auto& motion = edit.motion.clips[2];
    assert(motion.TrimLeft(.25) && motion.start == 1.25 && motion.duration == .75);
    assert(!motion.TrimLeft(.75) && std::get<Motion::Path>(motion.source).offset == 1);
    std::get<Motion::Path>(motion.source).seconds = 1;
    std::get<Motion::Path>(motion.source).loop = true;
    Player loop(edit, bank);
    assert(loop.Play(failed, floor));
    assert(loop.Seek(1.25, {}, floor) && gate->position.x == 0);
    assert(loop.Seek(1.5, {}, floor) && gate->position.x == 4);
    loop.Stop();
    assert(!gate->PositionOwned() && gate->position.x == 14);
    auto invalidTrack = [&](auto change) {
        return reject([&](Asset& a) {
            a.motion = edit.motion;
            change(a.motion);
        });
    };
    assert(invalidTrack([](Motion& x) { x.roles[1].name = "Pack"; }));
    assert(invalidTrack([](Motion& x) {
        x.clips[0].actor = 3;
        x.clips[0].duration = 1.5;
    }));
    assert(invalidTrack([](Motion& x) { x.clips[0].source = Motion::LookAt{42}; }));
    assert(invalidTrack([](Motion& x) { std::get<Motion::Path>(x.clips[0].source).rate = 0; }));
    assert(invalidTrack([](Motion& x) { x.clips[1].id = 10; }));
}
