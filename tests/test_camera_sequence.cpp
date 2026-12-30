// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Camera/camera_sequence.h>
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
}
