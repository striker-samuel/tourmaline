// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/App/input_tape.h>
#include <Engine/App/keybindings.h>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

#define CHECK(expression)                                                                          \
    do {                                                                                           \
        if (!(expression)) {                                                                       \
            std::cerr << "CHECK failed: " << #expression << " at line " << __LINE__ << "\n";       \
            std::abort();                                                                          \
        }                                                                                          \
    } while (false)

using namespace tour;

static Event KeyEvent(EventType type, Key key, uint16_t mods = 0) {
    Event e;
    e.type = type;
    e.key = key;
    e.mods = mods;
    return e;
}

static void TestChords() {
    using namespace tour::keybind;
    const auto checkPair = [](KeyChord bare, KeyChord ctrl) {
        Input input;
        input.beginFrame();
        input.onKey(Key::RightControl, true);
        input.onKey(ctrl.key, true);
        input.onKey(Key::RightControl, false);
        CHECK(input.isKeyPressed(ctrl) && !input.isKeyPressed(bare));
        CHECK(input.isKeyHeld(ctrl) && input.isKeyHeld(ctrl.key));
        input.beginFrame();
        input.onKey(ctrl.key, true); // duplicate keydown after Ctrl was released
        CHECK(!input.isKeyPressed(bare) && !input.isKeyPressed(ctrl));
        input.onKey(ctrl.key, false);
        CHECK(input.isKeyReleased(ctrl) && !input.isKeyReleased(bare));
        input.onKey(bare.key, true, ModifierCapsLock | ModifierNumLock);
        input.onKey(Key::LeftControl, true);
        CHECK(input.isKeyPressed(bare) && !input.isKeyPressed(ctrl));
        CHECK(input.isKeyHeld(bare) && !input.isKeyHeld(ctrl));
    };
    checkPair(TERRAIN_TOGGLE, HUD_TOGGLE);
    checkPair(PARTICLES_TOGGLE, CULLING_FREEZE_TOGGLE);
    checkPair(MOTION_BLUR_TOGGLE, VRAM_VIEWER_TOGGLE);
    checkPair(GPU_SCENE_TOGGLE, KeyChord{Key::U, ModifierCtrl});
    checkPair(DECAL_SPLAT, KeyChord{Key::J, ModifierCtrl});

    Input input;
    input.BindAction(Input::Action::Jump, HUD_TOGGLE);
    input.BindAction(Input::Action::LookUp, TERRAIN_TOGGLE);
    input.onEvent(KeyEvent(EventType::KeyDown, Key::T, ModifierCtrl | ModifierShift));
    CHECK(!input.IsActionPressed(Input::Action::Jump));
    CHECK(!input.IsActionPressed(Input::Action::LookUp));
    CHECK(input.isKeyPressed(Key::T));
    input.onKey(Key::T, false);
    input.beginFrame();
    input.onEvent(KeyEvent(EventType::KeyDown, Key::T, ModifierCtrl | ModifierCapsLock));
    CHECK(input.IsActionPressed(Input::Action::Jump));
    CHECK(input.IsActionHeld(Input::Action::Jump));
    CHECK(!input.IsActionPressed(Input::Action::LookUp));
    input.onEvent(KeyEvent(EventType::KeyUp, Key::T));
    input.onEvent(KeyEvent(EventType::KeyDown, Key::T));
    CHECK(input.IsActionReleased(Input::Action::Jump));
    CHECK(input.IsActionPressed(Input::Action::Jump));
    CHECK(input.IsActionPressed(Input::Action::LookUp));
    CHECK(!input.IsActionHeld(Input::Action::Jump));
    input.onKey(Key::LeftShift, true);
    input.onKey(Key::W, true);
    CHECK(input.IsActionHeld(Input::Action::Sprint));
    CHECK(input.IsActionHeld(Input::Action::MoveForward));
}

int main() {
    TestChords();
    std::string error;
    InputTape original;
    CHECK(original.BeginFrame(0, error));
    CHECK(original.SetDeltaTime(16'666'667, error));
    CHECK(original.Record(KeyEvent(EventType::KeyDown, Key::W), error));
    CHECK(original.Record(KeyEvent(EventType::KeyDown, Key::LeftShift, ModifierShift), error));
    Event motion;
    motion.type = EventType::MouseMotion;
    motion.x = 320.5f;
    motion.y = 120.0f;
    motion.xrel = -2.25f;
    motion.yrel = 4.5f;
    CHECK(original.Record(motion, error));
    Event gamepad;
    gamepad.type = EventType::GamepadAdded;
    gamepad.gamepadId = 73;
    gamepad.text = "Test pad";
    CHECK(original.Record(gamepad, error));
    gamepad.type = EventType::GamepadAxisMotion;
    gamepad.gamepadAxis = GamepadAxis::LeftX;
    gamepad.axis = -0.765625f;
    gamepad.text.clear();
    CHECK(original.Record(gamepad, error));
    CHECK(original.BeginFrame(1, error));
    CHECK(original.SetDeltaTime(16'666'667, error));
    Event repeat = KeyEvent(EventType::KeyDown, Key::W);
    repeat.repeat = true;
    CHECK(original.Record(repeat, error));
    Event text;
    text.type = EventType::TextInput;
    text.text = "hello";
    CHECK(original.Record(text, error));
    Event wheel;
    wheel.type = EventType::MouseWheel;
    wheel.x = 0.0f;
    wheel.y = -2.0f;
    CHECK(original.Record(wheel, error));
    CHECK(original.BeginFrame(2, error));
    CHECK(original.SetDeltaTime(20'000'000, error));
    CHECK(original.Record(KeyEvent(EventType::KeyUp, Key::W), error));
    CHECK(original.Record(KeyEvent(EventType::KeyUp, Key::LeftShift), error));
    gamepad.type = EventType::GamepadRemoved;
    CHECK(original.Record(gamepad, error));

    std::vector<uint8_t> bytes;
    CHECK(original.Encode(bytes, error));
    InputTape restored;
    CHECK(restored.Decode(bytes, error));
    CHECK(restored.Frames().size() == 3);
    CHECK(restored.Frame(2)->deltaTimeNs == 20'000'000);
    CHECK(restored.Frame(0)->events[2].xrel == -2.25f);
    CHECK(restored.Frame(0)->events[4].axis == -0.765625f);

    // Same inputs, including held/edge states and gamepad identity, must
    // produce identical engine Input states tick for tick.
    Input a, b;
    for (size_t tick = 0; tick < original.Frames().size(); ++tick) {
        a.beginFrame();
        b.beginFrame();
        for (const auto& e : original.Frame(tick)->events)
            a.onEvent(e);
        for (const auto& e : restored.Frame(tick)->events)
            b.onEvent(e);
        CHECK(a.isKeyHeld(Key::W) == b.isKeyHeld(Key::W));
        CHECK(a.isKeyPressed(Key::W) == b.isKeyPressed(Key::W));
        CHECK(a.isKeyReleased(Key::W) == b.isKeyReleased(Key::W));
        CHECK(a.getMods() == b.getMods());
        CHECK(a.getTextInput() == b.getTextInput());
        CHECK(a.getRelativeDeltaX() == b.getRelativeDeltaX());
        CHECK(a.getScrollDeltaY() == b.getScrollDeltaY());
        CHECK(a.gamepadCount() == b.gamepadCount());
        if (a.gamepadCount())
            CHECK(a.gamepad(0)->id == b.gamepad(0)->id);
    }
    CHECK(!a.isKeyHeld(Key::W));
    CHECK(a.isKeyReleased(Key::W));

    const auto destination =
        std::filesystem::temp_directory_path() / "tourmaline_input_tape_test.bin";
    std::error_code ec;
    std::filesystem::remove(destination, ec);
    CHECK(original.Save(destination.string(), error));
    CHECK(!original.Save(destination.string(), error)); // refuse overwrite
    InputTape fromDisk;
    CHECK(fromDisk.Load(destination.string(), error));
    CHECK(fromDisk.Frames().size() == 3);
    std::filesystem::remove(destination, ec);

    // Fail closed on corrupt, truncated, appended, or unknown-version tapes.
    auto corrupt = bytes;
    corrupt[0] = 0;
    CHECK(!restored.Decode(corrupt, error));
    corrupt = bytes;
    corrupt[8] = 2; // version
    CHECK(!restored.Decode(corrupt, error));
    corrupt = bytes;
    corrupt.pop_back();
    CHECK(!restored.Decode(corrupt, error));
    corrupt = bytes;
    corrupt.push_back(0);
    CHECK(!restored.Decode(corrupt, error));
    CHECK(restored.Frames().size() == 3); // failed decode is transactional

    InputTape invalid;
    CHECK(!invalid.BeginFrame(1, error));
    CHECK(invalid.BeginFrame(0, error));
    CHECK(!invalid.BeginFrame(2, error));
    Event bad = KeyEvent(EventType::KeyDown, Key::W);
    bad.x = std::numeric_limits<float>::quiet_NaN();
    CHECK(!invalid.Record(bad, error));
    CHECK(invalid.Record(KeyEvent(EventType::Quit, Key::W), error));
    CHECK(invalid.Frames()[0].events.empty());
    std::cout << "input_tape_tests: passed\n";
}
