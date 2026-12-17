// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
//
// Backend-neutral input state: keyboard, mouse, gamepads, text input and a
// small action-binding layer.
//
// THIS HEADER MUST NOT INCLUDE A PLATFORM BACKEND. The SDL3 translation
// lives in engine/src/App/input_sdl3.cpp (Engine/App/input_sdl3.h) and
// hands Input a normalized tour::Event; hosts never spell an SDL type to
// read input. Physical KEY ids are USB HID keyboard usages (the same
// numbering SDL exposes as scancodes), so the adapter can cast them after
// a range check and the engine keeps a stable, hardware-defined key ABI.
//
// Call sites spell keys either as tour::Key / tour::MouseButton or as the
// engine-owned TOUR_KEY_* / TOUR_MOUSE_BUTTON_* constants (same ids; see the
// alias block below). No GLFW naming survives — this engine is SDL3-only.
//
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace tour {

// Physical key ids: USB HID usage page 0x07 (SDL scancode numbering).
// Only the keys the engine names are listed; any other scancode value in
// [0, KeyCount) still round-trips through the array-backed state.
enum class Key : uint16_t {
    Unknown = 0,
    A = 4,
    B = 5,
    C = 6,
    D = 7,
    E = 8,
    F = 9,
    G = 10,
    H = 11,
    I = 12,
    J = 13,
    K = 14,
    L = 15,
    M = 16,
    N = 17,
    O = 18,
    P = 19,
    Q = 20,
    R = 21,
    S = 22,
    T = 23,
    U = 24,
    V = 25,
    W = 26,
    X = 27,
    Y = 28,
    Z = 29,
    Num1 = 30,
    Num2 = 31,
    Num3 = 32,
    Num4 = 33,
    Num5 = 34,
    Num6 = 35,
    Num7 = 36,
    Num8 = 37,
    Num9 = 38,
    Num0 = 39,
    Enter = 40,
    Escape = 41,
    Backspace = 42,
    Tab = 43,
    Space = 44,
    Minus = 45,
    Equal = 46,
    LeftBracket = 47,
    RightBracket = 48,
    Backslash = 49,
    Semicolon = 51,
    Apostrophe = 52,
    GraveAccent = 53,
    Comma = 54,
    Period = 55,
    Slash = 56,
    CapsLock = 57,
    F1 = 58,
    F2 = 59,
    F3 = 60,
    F4 = 61,
    F5 = 62,
    F6 = 63,
    F7 = 64,
    F8 = 65,
    F9 = 66,
    F10 = 67,
    F11 = 68,
    F12 = 69,
    PrintScreen = 70,
    ScrollLock = 71,
    Pause = 72,
    Insert = 73,
    Home = 74,
    PageUp = 75,
    Delete = 76,
    End = 77,
    PageDown = 78,
    Right = 79,
    Left = 80,
    Down = 81,
    Up = 82,
    NumLock = 83,
    KeypadDivide = 84,
    KeypadMultiply = 85,
    KeypadSubtract = 86,
    KeypadAdd = 87,
    KeypadEnter = 88,
    Keypad1 = 89,
    Keypad2 = 90,
    Keypad3 = 91,
    Keypad4 = 92,
    Keypad5 = 93,
    Keypad6 = 94,
    Keypad7 = 95,
    Keypad8 = 96,
    Keypad9 = 97,
    Keypad0 = 98,
    KeypadDecimal = 99,
    KeypadEqual = 103,
    Menu = 118,
    LeftControl = 224,
    LeftShift = 225,
    LeftAlt = 226,
    LeftSuper = 227,
    RightControl = 228,
    RightShift = 229,
    RightAlt = 230,
    RightSuper = 231,
};

// USB HID scancode space (SDL_SCANCODE_COUNT). Not a key.
inline constexpr int KeyCount = 512;

// SDL mouse buttons are 1-based (LEFT=1 .. X2=5); slot 0 is unused.
enum class MouseButton : int {
    Left = 1,
    Middle = 3,
    Right = 2,
    X1 = 4,
    X2 = 5,
};
inline constexpr int MouseButtonCount = 9;

// Standard console-pad layout. Mirroring SDL's gamepad ordering keeps the
// adapter a cast (verified by static_assert in input_sdl3.cpp).
enum class GamepadButton : int {
    South = 0,
    East,
    West,
    North,
    Back,
    Guide,
    Start,
    LeftStick,
    RightStick,
    LeftShoulder,
    RightShoulder,
    DpadUp,
    DpadDown,
    DpadLeft,
    DpadRight,
    Misc1,
    RightPaddle1,
    LeftPaddle1,
    RightPaddle2,
    LeftPaddle2,
    Touchpad,
    Misc2,
    Misc3,
    Misc4,
    Misc5,
    Misc6,
    Count
};
enum class GamepadAxis : int { LeftX = 0, LeftY, RightX, RightY, LeftTrigger, RightTrigger, Count };
inline constexpr int GamepadButtonCount = static_cast<int>(GamepadButton::Count);
inline constexpr int GamepadAxisCount = static_cast<int>(GamepadAxis::Count);
using GamepadId = uint32_t;

// Modifier bits carried by key events (generic, not SDL_Keymod).
enum Modifier : uint16_t {
    ModifierNone = 0,
    ModifierShift = 1u << 0,
    ModifierCtrl = 1u << 1,
    ModifierAlt = 1u << 2,
    ModifierSuper = 1u << 3,
    ModifierCapsLock = 1u << 4,
    ModifierNumLock = 1u << 5,
};

// A Key query accepts any modifiers (for example Shift+W still moves).
// A KeyChord matches exactly the Shift/Ctrl/Alt/Super combination at press.
// Lock keys are ignored. The primary key owns the chord until its release.
struct KeyChord {
    Key key;
    uint16_t modifiers = ModifierNone;
};

enum class EventType : uint8_t {
    None = 0,
    Quit,
    WindowClose,
    KeyDown,
    KeyUp,
    TextInput,
    MouseButtonDown,
    MouseButtonUp,
    MouseMotion,
    MouseWheel,
    GamepadAdded,
    GamepadRemoved,
    GamepadAxisMotion,
    GamepadButtonDown,
    GamepadButtonUp,
    FileDrop,
    PenProximityIn,
    PenProximityOut,
    PenDown,
    PenUp,
    PenMotion,
    PenAxis,
    PenButtonDown,
    PenButtonUp,
};

enum class PenAxis : uint8_t {
    Pressure,
    XTilt,
    YTilt,
    Distance,
    Rotation,
    Slider,
    TangentialPressure,
    Count
};
using PenId = uint32_t;
inline constexpr int PenAxisCount = static_cast<int>(PenAxis::Count);

// One normalized event. Deliberately a flat POD-ish struct: the adapter
// fills only the fields its EventType defines, Input consumes it, and
// hosts (App::OnInputEvent) can inspect any of them without a backend
// type. Text input and dropped paths ride `text`.
struct Event {
    EventType type = EventType::None;
    Key key = Key::Unknown;
    MouseButton mouseButton = MouseButton::Left;
    GamepadButton gamepadButton = GamepadButton::South;
    GamepadAxis gamepadAxis = GamepadAxis::LeftX;
    GamepadId gamepadId = 0;
    PenId penId = 0;
    PenAxis penAxis = PenAxis::Pressure;
    uint8_t penButton = 0;
    bool penEraser = false;
    float penValue = 0.0f;
    uint16_t mods = 0;
    float axis = 0.0f;
    float x = 0.0f;
    float y = 0.0f;
    float xrel = 0.0f;
    float yrel = 0.0f;
    bool repeat = false;
    std::string text;
};

} // namespace tour

namespace tour {

// --- Engine key aliases ---
// Short, engine-owned names for the physical key ids. These are NOT a
// backend shim (there is no GLFW in the tree): TOUR_KEY_* is simply the
// readable spelling of tour::Key, kept as constant-expression ints so the
// existing int query API and the typed API accept the same names. New code
// may use tour::Key::A directly; both resolve to the same id.
inline constexpr int TOUR_KEY_UNKNOWN = -1;
inline constexpr int TOUR_KEY_SPACE = static_cast<int>(tour::Key::Space);
inline constexpr int TOUR_KEY_APOSTROPHE = static_cast<int>(tour::Key::Apostrophe);
inline constexpr int TOUR_KEY_COMMA = static_cast<int>(tour::Key::Comma);
inline constexpr int TOUR_KEY_MINUS = static_cast<int>(tour::Key::Minus);
inline constexpr int TOUR_KEY_PERIOD = static_cast<int>(tour::Key::Period);
inline constexpr int TOUR_KEY_SLASH = static_cast<int>(tour::Key::Slash);
inline constexpr int TOUR_KEY_0 = static_cast<int>(tour::Key::Num0);
inline constexpr int TOUR_KEY_1 = static_cast<int>(tour::Key::Num1);
inline constexpr int TOUR_KEY_2 = static_cast<int>(tour::Key::Num2);
inline constexpr int TOUR_KEY_3 = static_cast<int>(tour::Key::Num3);
inline constexpr int TOUR_KEY_4 = static_cast<int>(tour::Key::Num4);
inline constexpr int TOUR_KEY_5 = static_cast<int>(tour::Key::Num5);
inline constexpr int TOUR_KEY_6 = static_cast<int>(tour::Key::Num6);
inline constexpr int TOUR_KEY_7 = static_cast<int>(tour::Key::Num7);
inline constexpr int TOUR_KEY_8 = static_cast<int>(tour::Key::Num8);
inline constexpr int TOUR_KEY_9 = static_cast<int>(tour::Key::Num9);
inline constexpr int TOUR_KEY_SEMICOLON = static_cast<int>(tour::Key::Semicolon);
inline constexpr int TOUR_KEY_EQUAL = static_cast<int>(tour::Key::Equal);
inline constexpr int TOUR_KEY_A = static_cast<int>(tour::Key::A);
inline constexpr int TOUR_KEY_B = static_cast<int>(tour::Key::B);
inline constexpr int TOUR_KEY_C = static_cast<int>(tour::Key::C);
inline constexpr int TOUR_KEY_D = static_cast<int>(tour::Key::D);
inline constexpr int TOUR_KEY_E = static_cast<int>(tour::Key::E);
inline constexpr int TOUR_KEY_F = static_cast<int>(tour::Key::F);
inline constexpr int TOUR_KEY_G = static_cast<int>(tour::Key::G);
inline constexpr int TOUR_KEY_H = static_cast<int>(tour::Key::H);
inline constexpr int TOUR_KEY_I = static_cast<int>(tour::Key::I);
inline constexpr int TOUR_KEY_J = static_cast<int>(tour::Key::J);
inline constexpr int TOUR_KEY_K = static_cast<int>(tour::Key::K);
inline constexpr int TOUR_KEY_L = static_cast<int>(tour::Key::L);
inline constexpr int TOUR_KEY_M = static_cast<int>(tour::Key::M);
inline constexpr int TOUR_KEY_N = static_cast<int>(tour::Key::N);
inline constexpr int TOUR_KEY_O = static_cast<int>(tour::Key::O);
inline constexpr int TOUR_KEY_P = static_cast<int>(tour::Key::P);
inline constexpr int TOUR_KEY_Q = static_cast<int>(tour::Key::Q);
inline constexpr int TOUR_KEY_R = static_cast<int>(tour::Key::R);
inline constexpr int TOUR_KEY_S = static_cast<int>(tour::Key::S);
inline constexpr int TOUR_KEY_T = static_cast<int>(tour::Key::T);
inline constexpr int TOUR_KEY_U = static_cast<int>(tour::Key::U);
inline constexpr int TOUR_KEY_V = static_cast<int>(tour::Key::V);
inline constexpr int TOUR_KEY_W = static_cast<int>(tour::Key::W);
inline constexpr int TOUR_KEY_X = static_cast<int>(tour::Key::X);
inline constexpr int TOUR_KEY_Y = static_cast<int>(tour::Key::Y);
inline constexpr int TOUR_KEY_Z = static_cast<int>(tour::Key::Z);
inline constexpr int TOUR_KEY_LEFT_BRACKET = static_cast<int>(tour::Key::LeftBracket);
inline constexpr int TOUR_KEY_BACKSLASH = static_cast<int>(tour::Key::Backslash);
inline constexpr int TOUR_KEY_RIGHT_BRACKET = static_cast<int>(tour::Key::RightBracket);
inline constexpr int TOUR_KEY_GRAVE_ACCENT = static_cast<int>(tour::Key::GraveAccent);
inline constexpr int TOUR_KEY_ESCAPE = static_cast<int>(tour::Key::Escape);
inline constexpr int TOUR_KEY_ENTER = static_cast<int>(tour::Key::Enter);
inline constexpr int TOUR_KEY_TAB = static_cast<int>(tour::Key::Tab);
inline constexpr int TOUR_KEY_BACKSPACE = static_cast<int>(tour::Key::Backspace);
inline constexpr int TOUR_KEY_INSERT = static_cast<int>(tour::Key::Insert);
inline constexpr int TOUR_KEY_DELETE = static_cast<int>(tour::Key::Delete);
inline constexpr int TOUR_KEY_RIGHT = static_cast<int>(tour::Key::Right);
inline constexpr int TOUR_KEY_LEFT = static_cast<int>(tour::Key::Left);
inline constexpr int TOUR_KEY_DOWN = static_cast<int>(tour::Key::Down);
inline constexpr int TOUR_KEY_UP = static_cast<int>(tour::Key::Up);
inline constexpr int TOUR_KEY_PAGE_UP = static_cast<int>(tour::Key::PageUp);
inline constexpr int TOUR_KEY_PAGE_DOWN = static_cast<int>(tour::Key::PageDown);
inline constexpr int TOUR_KEY_HOME = static_cast<int>(tour::Key::Home);
inline constexpr int TOUR_KEY_END = static_cast<int>(tour::Key::End);
inline constexpr int TOUR_KEY_CAPS_LOCK = static_cast<int>(tour::Key::CapsLock);
inline constexpr int TOUR_KEY_SCROLL_LOCK = static_cast<int>(tour::Key::ScrollLock);
inline constexpr int TOUR_KEY_NUM_LOCK = static_cast<int>(tour::Key::NumLock);
inline constexpr int TOUR_KEY_PRINT_SCREEN = static_cast<int>(tour::Key::PrintScreen);
inline constexpr int TOUR_KEY_PAUSE = static_cast<int>(tour::Key::Pause);
inline constexpr int TOUR_KEY_F1 = static_cast<int>(tour::Key::F1);
inline constexpr int TOUR_KEY_F2 = static_cast<int>(tour::Key::F2);
inline constexpr int TOUR_KEY_F3 = static_cast<int>(tour::Key::F3);
inline constexpr int TOUR_KEY_F4 = static_cast<int>(tour::Key::F4);
inline constexpr int TOUR_KEY_F5 = static_cast<int>(tour::Key::F5);
inline constexpr int TOUR_KEY_F6 = static_cast<int>(tour::Key::F6);
inline constexpr int TOUR_KEY_F7 = static_cast<int>(tour::Key::F7);
inline constexpr int TOUR_KEY_F8 = static_cast<int>(tour::Key::F8);
inline constexpr int TOUR_KEY_F9 = static_cast<int>(tour::Key::F9);
inline constexpr int TOUR_KEY_F10 = static_cast<int>(tour::Key::F10);
inline constexpr int TOUR_KEY_F11 = static_cast<int>(tour::Key::F11);
inline constexpr int TOUR_KEY_F12 = static_cast<int>(tour::Key::F12);
inline constexpr int TOUR_KEY_KP_0 = static_cast<int>(tour::Key::Keypad0);
inline constexpr int TOUR_KEY_KP_1 = static_cast<int>(tour::Key::Keypad1);
inline constexpr int TOUR_KEY_KP_2 = static_cast<int>(tour::Key::Keypad2);
inline constexpr int TOUR_KEY_KP_3 = static_cast<int>(tour::Key::Keypad3);
inline constexpr int TOUR_KEY_KP_4 = static_cast<int>(tour::Key::Keypad4);
inline constexpr int TOUR_KEY_KP_5 = static_cast<int>(tour::Key::Keypad5);
inline constexpr int TOUR_KEY_KP_6 = static_cast<int>(tour::Key::Keypad6);
inline constexpr int TOUR_KEY_KP_7 = static_cast<int>(tour::Key::Keypad7);
inline constexpr int TOUR_KEY_KP_8 = static_cast<int>(tour::Key::Keypad8);
inline constexpr int TOUR_KEY_KP_9 = static_cast<int>(tour::Key::Keypad9);
inline constexpr int TOUR_KEY_KP_DECIMAL = static_cast<int>(tour::Key::KeypadDecimal);
inline constexpr int TOUR_KEY_KP_DIVIDE = static_cast<int>(tour::Key::KeypadDivide);
inline constexpr int TOUR_KEY_KP_MULTIPLY = static_cast<int>(tour::Key::KeypadMultiply);
inline constexpr int TOUR_KEY_KP_SUBTRACT = static_cast<int>(tour::Key::KeypadSubtract);
inline constexpr int TOUR_KEY_KP_ADD = static_cast<int>(tour::Key::KeypadAdd);
inline constexpr int TOUR_KEY_KP_ENTER = static_cast<int>(tour::Key::KeypadEnter);
inline constexpr int TOUR_KEY_KP_EQUAL = static_cast<int>(tour::Key::KeypadEqual);
inline constexpr int TOUR_KEY_LEFT_SHIFT = static_cast<int>(tour::Key::LeftShift);
inline constexpr int TOUR_KEY_LEFT_CONTROL = static_cast<int>(tour::Key::LeftControl);
inline constexpr int TOUR_KEY_LEFT_ALT = static_cast<int>(tour::Key::LeftAlt);
inline constexpr int TOUR_KEY_LEFT_SUPER = static_cast<int>(tour::Key::LeftSuper);
inline constexpr int TOUR_KEY_RIGHT_SHIFT = static_cast<int>(tour::Key::RightShift);
inline constexpr int TOUR_KEY_RIGHT_CONTROL = static_cast<int>(tour::Key::RightControl);
inline constexpr int TOUR_KEY_RIGHT_ALT = static_cast<int>(tour::Key::RightAlt);
inline constexpr int TOUR_KEY_RIGHT_SUPER = static_cast<int>(tour::Key::RightSuper);
inline constexpr int TOUR_KEY_MENU = static_cast<int>(tour::Key::Menu);
inline constexpr int TOUR_KEY_LAST = tour::KeyCount;
inline constexpr int TOUR_MOUSE_BUTTON_1 = static_cast<int>(tour::MouseButton::Left);
inline constexpr int TOUR_MOUSE_BUTTON_2 = static_cast<int>(tour::MouseButton::Right);
inline constexpr int TOUR_MOUSE_BUTTON_3 = static_cast<int>(tour::MouseButton::Middle);
inline constexpr int TOUR_MOUSE_BUTTON_4 = static_cast<int>(tour::MouseButton::X1);
inline constexpr int TOUR_MOUSE_BUTTON_5 = static_cast<int>(tour::MouseButton::X2);
inline constexpr int TOUR_MOUSE_BUTTON_6 = 6;
inline constexpr int TOUR_MOUSE_BUTTON_7 = 7;
inline constexpr int TOUR_MOUSE_BUTTON_8 = 8;
inline constexpr int TOUR_MOUSE_BUTTON_LAST = 8;
inline constexpr int TOUR_MOUSE_BUTTON_LEFT = TOUR_MOUSE_BUTTON_1;
inline constexpr int TOUR_MOUSE_BUTTON_RIGHT = TOUR_MOUSE_BUTTON_2;
inline constexpr int TOUR_MOUSE_BUTTON_MIDDLE = TOUR_MOUSE_BUTTON_3;

class Input {
  public:
    static constexpr int KeyCount = tour::KeyCount;
    static constexpr int MouseButtonCount = tour::MouseButtonCount;

    enum class Action : uint8_t {
        MoveForward,
        MoveBack,
        MoveLeft,
        MoveRight,
        MoveUp,
        MoveDown,
        Sprint,
        Crouch,
        Jump,
        LookUp,
        LookDown,
        LookLeft,
        LookRight,
        UiConfirm,
        UiCancel,
        Count
    };

    Input() {
        SetDefaultBindings();
    }

    void beginFrame() {
        keysPressed.fill(0);
        keysReleased.fill(0);
        mousePressed.fill(false);
        mouseReleased.fill(false);
        mouseDeltaX = 0.0;
        mouseDeltaY = 0.0;
        relMouseDeltaX = 0.0f;
        relMouseDeltaY = 0.0f;
        scrollDeltaX = 0.0;
        scrollDeltaY = 0.0;
        textInput.clear();
        penPressed_ = penReleased_ = false;
        // Gamepad edge states are per-frame.
        for (auto& gp : gamepads_)
            gp.beginFrame();
    }

    // --- Backend-neutral event ingestion (called by App::PollEvents with
    // events produced by the platform adapter) ---
    // Returns true when the window should close (QUIT / window-close).
    bool onEvent(const tour::Event& e) {
        switch (e.type) {
        case tour::EventType::Quit:
            quitRequested = true;
            return true;
        case tour::EventType::WindowClose:
            quitRequested = true;
            return true;
        case tour::EventType::KeyDown:
            if (!e.repeat)
                onKey(e.key, true, e.mods);
            else
                keyMods = static_cast<int>(e.mods);
            return false;
        case tour::EventType::KeyUp:
            onKey(e.key, false, e.mods);
            return false;
        case tour::EventType::TextInput:
            textInput += e.text;
            return false;
        case tour::EventType::MouseButtonDown:
            onMouseButton(static_cast<int>(e.mouseButton), true, 0);
            return false;
        case tour::EventType::MouseButtonUp:
            onMouseButton(static_cast<int>(e.mouseButton), false, 0);
            return false;
        case tour::EventType::MouseMotion:
            onCursorMove(static_cast<double>(e.x), static_cast<double>(e.y), e.xrel, e.yrel);
            return false;
        case tour::EventType::MouseWheel:
            onScroll(static_cast<double>(e.x), static_cast<double>(e.y));
            return false;
        case tour::EventType::PenProximityIn:
            pen_ = {};
            pen_.id = e.penId;
            pen_.inProximity = true;
            return false;
        case tour::EventType::PenProximityOut:
            if (pen_.inProximity && pen_.id == e.penId) {
                penReleased_ |= pen_.down;
                pen_ = {};
            }
            return false;
        case tour::EventType::PenDown:
        case tour::EventType::PenUp:
        case tour::EventType::PenMotion:
        case tour::EventType::PenAxis:
        case tour::EventType::PenButtonDown:
        case tour::EventType::PenButtonUp: {
            if (!pen_.inProximity || pen_.id != e.penId) {
                pen_ = {};
                pen_.id = e.penId;
                pen_.inProximity = true;
            }
            pen_.x = e.x;
            pen_.y = e.y;
            if (e.type == tour::EventType::PenDown) {
                penPressed_ |= !pen_.down;
                pen_.down = true;
                pen_.eraser = e.penEraser;
            } else if (e.type == tour::EventType::PenUp) {
                penReleased_ |= pen_.down;
                pen_.down = false;
                pen_.eraser = e.penEraser;
                pen_.axes[0] = 0.0f;
            } else if (e.type == tour::EventType::PenAxis) {
                const int axisIndex = static_cast<int>(e.penAxis);
                if (axisIndex >= 0 && axisIndex < tour::PenAxisCount)
                    pen_.axes[axisIndex] = e.penValue;
            } else if ((e.type == tour::EventType::PenButtonDown ||
                        e.type == tour::EventType::PenButtonUp) &&
                       e.penButton >= 1 && e.penButton <= 8) {
                const uint8_t mask = static_cast<uint8_t>(1u << (e.penButton - 1));
                if (e.type == tour::EventType::PenButtonDown)
                    pen_.buttons |= mask;
                else
                    pen_.buttons &= static_cast<uint8_t>(~mask);
            }
            return false;
        }
        case tour::EventType::GamepadAdded:
            addGamepad(e.gamepadId, e.text);
            return false;
        case tour::EventType::GamepadRemoved:
            removeGamepad(e.gamepadId);
            return false;
        case tour::EventType::GamepadAxisMotion:
            onGamepadAxis(e.gamepadId, e.gamepadAxis, e.axis);
            return false;
        case tour::EventType::GamepadButtonDown:
            onGamepadButton(e.gamepadId, e.gamepadButton, true);
            return false;
        case tour::EventType::GamepadButtonUp:
            onGamepadButton(e.gamepadId, e.gamepadButton, false);
            return false;
        default:
            return false;
        }
    }

    void onKey(int scancode, bool down, int mods = 0) {
        if (scancode < 0 || scancode >= KeyCount)
            return;
        if (down) {
            if (!keysDown[scancode]) {
                // SDL carries a modifier snapshot. Tapes and game code may
                // instead supply individual physical key events without mods.
                uint16_t active = static_cast<uint16_t>(mods);
                if (isKeyHeld(Key::LeftControl) || isKeyHeld(Key::RightControl))
                    active |= ModifierCtrl;
                if (isKeyHeld(Key::LeftShift) || isKeyHeld(Key::RightShift))
                    active |= ModifierShift;
                if (isKeyHeld(Key::LeftAlt) || isKeyHeld(Key::RightAlt))
                    active |= ModifierAlt;
                if (isKeyHeld(Key::LeftSuper) || isKeyHeld(Key::RightSuper))
                    active |= ModifierSuper;
                keysDown[scancode] = ChordBit(active);
                keysPressed[scancode] |= keysDown[scancode];
            }
        } else {
            keysReleased[scancode] |= keysDown[scancode];
            keysDown[scancode] = 0;
        }
        keyMods = mods;
    }
    void onKey(tour::Key key, bool down, uint16_t mods = 0) {
        onKey(static_cast<int>(key), down, static_cast<int>(mods));
    }

    void onMouseButton(int button, bool down, int /*mods*/) {
        if (button < 0 || button >= MouseButtonCount)
            return;
        if (down) {
            if (!mouseDown[button])
                mousePressed[button] = true;
            mouseDown[button] = true;
        } else {
            if (mouseDown[button])
                mouseReleased[button] = true;
            mouseDown[button] = false;
        }
    }

    void onCursorMove(double x, double y, float xrel = 0.0f, float yrel = 0.0f) {
        if (!hasMousePosition) {
            mouseX = x;
            mouseY = y;
            lastMouseX = x;
            lastMouseY = y;
            hasMousePosition = true;
            return;
        }
        mouseDeltaX += x - lastMouseX;
        mouseDeltaY += y - lastMouseY;
        relMouseDeltaX += xrel;
        relMouseDeltaY += yrel;
        lastMouseX = x;
        lastMouseY = y;
        mouseX = x;
        mouseY = y;
    }

    void onScroll(double xoffset, double yoffset) {
        scrollDeltaX += xoffset;
        scrollDeltaY += yoffset;
    }

    // --- Keyboard queries (physical-key ids; TOUR_KEY_* aliases work) ---
    bool isKeyHeld(int key) const {
        return validKey(key) && keysDown[key];
    }
    bool isKeyPressed(int key) const {
        return validKey(key) && keysPressed[key];
    }
    bool isKeyReleased(int key) const {
        return validKey(key) && keysReleased[key];
    }
    bool isKeyHeld(tour::Key key) const {
        return isKeyHeld(static_cast<int>(key));
    }
    bool isKeyPressed(tour::Key key) const {
        return isKeyPressed(static_cast<int>(key));
    }
    bool isKeyReleased(tour::Key key) const {
        return isKeyReleased(static_cast<int>(key));
    }
    bool isKeyHeld(KeyChord chord) const {
        return Matches(keysDown, static_cast<int>(chord.key), ChordBit(chord.modifiers));
    }
    bool isKeyPressed(KeyChord chord) const {
        return Matches(keysPressed, static_cast<int>(chord.key), ChordBit(chord.modifiers));
    }
    bool isKeyReleased(KeyChord chord) const {
        return Matches(keysReleased, static_cast<int>(chord.key), ChordBit(chord.modifiers));
    }
    bool anyKeyPressed() const {
        for (auto b : keysPressed)
            if (b)
                return true;
        return false;
    }

    // --- Mouse queries (TOUR_MOUSE_BUTTON_* aliases work) ---
    bool isMouseButtonHeld(int button) const {
        return validMouseButton(button) && mouseDown[button];
    }
    bool isMouseButtonPressed(int button) const {
        return validMouseButton(button) && mousePressed[button];
    }
    bool isMouseButtonReleased(int button) const {
        return validMouseButton(button) && mouseReleased[button];
    }
    bool isMouseButtonHeld(tour::MouseButton button) const {
        return isMouseButtonHeld(static_cast<int>(button));
    }
    bool isMouseButtonPressed(tour::MouseButton button) const {
        return isMouseButtonPressed(static_cast<int>(button));
    }
    bool isMouseButtonReleased(tour::MouseButton button) const {
        return isMouseButtonReleased(static_cast<int>(button));
    }

    double getMouseX() const {
        return mouseX;
    }
    double getMouseY() const {
        return mouseY;
    }
    double getMouseDeltaX() const {
        return mouseDeltaX;
    }
    double getMouseDeltaY() const {
        return mouseDeltaY;
    }
    // Relative-mode deltas straight from the platform motion events (FPS look).
    float getRelativeDeltaX() const {
        return relMouseDeltaX;
    }
    float getRelativeDeltaY() const {
        return relMouseDeltaY;
    }
    double getScrollDeltaX() const {
        return scrollDeltaX;
    }
    double getScrollDeltaY() const {
        return scrollDeltaY;
    }
    int getMods() const {
        return keyMods;
    }
    const std::string& getTextInput() const {
        return textInput;
    }
    bool isQuitRequested() const {
        return quitRequested;
    }
    void clearQuitRequested() {
        quitRequested = false;
    }

    // --- Pen (one active stylus; no synthesized mouse clicks) ---
    struct PenState {
        tour::PenId id = 0;
        bool inProximity = false, down = false, eraser = false;
        float x = 0.0f, y = 0.0f;
        std::array<float, tour::PenAxisCount> axes{};
        uint8_t buttons = 0;
        float pressure() const {
            return axes[0];
        }
        float tiltX() const {
            return axes[1];
        }
        float tiltY() const {
            return axes[2];
        }
        bool buttonHeld(unsigned index) const {
            return index >= 1 && index <= 8 && (buttons & (1u << (index - 1))) != 0;
        }
    };
    const PenState& pen() const {
        return pen_;
    }
    bool isPenPressed() const {
        return penPressed_;
    }
    bool isPenReleased() const {
        return penReleased_;
    }

    // --- Gamepad ---
    struct GamepadState {
        tour::GamepadId id = 0;
        std::string name; // device name at open time (for UI status)
        std::array<float, tour::GamepadAxisCount> axes{};
        std::array<bool, tour::GamepadButtonCount> btnDown{};
        std::array<bool, tour::GamepadButtonCount> btnPressed{};
        std::array<bool, tour::GamepadButtonCount> btnReleased{};
        void beginFrame() {
            btnPressed.fill(false);
            btnReleased.fill(false);
        }
    };

    int gamepadCount() const {
        return static_cast<int>(gamepads_.size());
    }
    bool hasGamepad() const {
        return !gamepads_.empty();
    }
    const GamepadState* gamepad(int index = 0) const {
        if (index < 0 || index >= static_cast<int>(gamepads_.size()))
            return nullptr;
        return &gamepads_[index];
    }
    // Display name of gamepad `index` ("Controller 1" fallback). Empty when none.
    std::string gamepadName(int index = 0) const {
        const GamepadState* gp = gamepad(index);
        if (!gp)
            return {};
        if (!gp->name.empty())
            return gp->name;
        return "Controller " + std::to_string(index + 1);
    }
    float gamepadAxis(int index, tour::GamepadAxis axis) const {
        const GamepadState* gp = gamepad(index);
        if (!gp || axis < tour::GamepadAxis::LeftX || axis >= tour::GamepadAxis::Count)
            return 0.0f;
        const bool isTrigger =
            axis == tour::GamepadAxis::LeftTrigger || axis == tour::GamepadAxis::RightTrigger;
        const bool isRight = axis == tour::GamepadAxis::RightX || axis == tour::GamepadAxis::RightY;
        const float dz = isTrigger ? triggerDeadzone_ : (isRight ? lookDeadzone_ : stickDeadzone_);
        float v = gp->axes[static_cast<int>(axis)];
        // Small dead-zone so resting sticks/triggers read exactly 0.
        if (v > -dz && v < dz)
            return 0.0f;
        return v;
    }
    // Legacy numeric overload: SDL_GamepadAxis values map 1:1 to the engine
    // enum, so external hosts that still spell backend constants keep working.
    float gamepadAxis(int index, int axis) const {
        return gamepadAxis(index, static_cast<tour::GamepadAxis>(axis));
    }
    // Radial stick pair with rescaling: inside the deadzone reads (0,0);
    // the ring just outside maps near 0 and full deflection stays 1.
    // left = true: LeftX/LeftY, else RightX/RightY.
    void gamepadStick(int index, bool left, float& outX, float& outY) const {
        outX = 0.0f;
        outY = 0.0f;
        const GamepadState* gp = gamepad(index);
        if (!gp)
            return;
        const tour::GamepadAxis ax = left ? tour::GamepadAxis::LeftX : tour::GamepadAxis::RightX;
        const tour::GamepadAxis ay = left ? tour::GamepadAxis::LeftY : tour::GamepadAxis::RightY;
        const float dz = left ? stickDeadzone_ : lookDeadzone_;
        const float x = gp->axes[static_cast<int>(ax)];
        const float y = gp->axes[static_cast<int>(ay)];
        const float mag = std::sqrt(x * x + y * y);
        if (mag <= dz || mag <= 1e-6f)
            return;
        const float s = (mag - dz) / ((1.0f - dz) * mag);
        outX = x * s;
        outY = y * s;
    }
    // Trigger 0..1 with deadzone cut + rescale (triggers only).
    float gamepadTrigger(int index, tour::GamepadAxis axis) const {
        const GamepadState* gp = gamepad(index);
        if (!gp ||
            (axis != tour::GamepadAxis::LeftTrigger && axis != tour::GamepadAxis::RightTrigger))
            return 0.0f;
        float v = std::fmin(1.0f, std::fmax(0.0f, gp->axes[static_cast<int>(axis)]));
        if (v <= triggerDeadzone_)
            return 0.0f;
        return (v - triggerDeadzone_) / (1.0f - triggerDeadzone_);
    }
    // Per-control deadzones (radial for sticks, cut+rescale for triggers).
    void setDeadzone(float dz) {
        stickDeadzone_ = lookDeadzone_ = dz;
    } // legacy: both sticks
    void setStickDeadzone(float dz) {
        stickDeadzone_ = dz;
    }
    void setLookDeadzone(float dz) {
        lookDeadzone_ = dz;
    }
    void setTriggerDeadzone(float dz) {
        triggerDeadzone_ = dz;
    }
    float stickDeadzone() const {
        return stickDeadzone_;
    }
    float lookDeadzone() const {
        return lookDeadzone_;
    }
    float triggerDeadzone() const {
        return triggerDeadzone_;
    }
    bool gamepadButtonHeld(int index, tour::GamepadButton b) const {
        const GamepadState* gp = gamepad(index);
        return gp && b >= tour::GamepadButton::South && b < tour::GamepadButton::Count &&
               gp->btnDown[static_cast<int>(b)];
    }
    bool gamepadButtonPressed(int index, tour::GamepadButton b) const {
        const GamepadState* gp = gamepad(index);
        return gp && b >= tour::GamepadButton::South && b < tour::GamepadButton::Count &&
               gp->btnPressed[static_cast<int>(b)];
    }
    // Legacy numeric overloads (SDL_GamepadButton ordering, see above).
    bool gamepadButtonHeld(int index, int b) const {
        return gamepadButtonHeld(index, static_cast<tour::GamepadButton>(b));
    }
    bool gamepadButtonPressed(int index, int b) const {
        return gamepadButtonPressed(index, static_cast<tour::GamepadButton>(b));
    }

    // Combined keyboard + left-stick move vector (x = strafe right+, y = forward+).
    void moveVector(float& outX, float& outY) const {
        outX = (isKeyHeld(tour::Key::D) ? 1.0f : 0.0f) - (isKeyHeld(tour::Key::A) ? 1.0f : 0.0f);
        outY = (isKeyHeld(tour::Key::W) ? 1.0f : 0.0f) - (isKeyHeld(tour::Key::S) ? 1.0f : 0.0f);
        if (hasGamepad()) {
            outX += gamepadAxis(0, tour::GamepadAxis::LeftX);
            outY -= gamepadAxis(0, tour::GamepadAxis::LeftY);
        }
    }
    // Combined mouse + right-stick look deltas (pixels + stick*sensitivity).
    void lookDelta(float& outDX, float& outDY, float stickSensitivity = 600.0f) const {
        outDX = static_cast<float>(mouseDeltaX);
        outDY = static_cast<float>(mouseDeltaY);
        if (hasGamepad()) {
            outDX += gamepadAxis(0, tour::GamepadAxis::RightX) * stickSensitivity / 60.0f;
            outDY += gamepadAxis(0, tour::GamepadAxis::RightY) * stickSensitivity / 60.0f;
        }
    }

    // --- Actions ---
    void BindAction(Action a, int scancode) {
        actionKeys_[static_cast<size_t>(a)].push_back({scancode, UINT16_MAX});
    }
    void BindAction(Action a, KeyChord chord) {
        actionKeys_[static_cast<size_t>(a)].push_back(
            {static_cast<int>(chord.key), ChordBit(chord.modifiers)});
    }
    void BindAction(Action a, tour::Key key) {
        BindAction(a, static_cast<int>(key));
    }
    void ClearAction(Action a) {
        actionKeys_[static_cast<size_t>(a)].clear();
    }
    bool IsActionHeld(Action a) const {
        for (const auto& binding : actionKeys_[static_cast<size_t>(a)])
            if (Matches(keysDown, binding.key, binding.chords))
                return true;
        return false;
    }
    bool IsActionPressed(Action a) const {
        for (const auto& binding : actionKeys_[static_cast<size_t>(a)])
            if (Matches(keysPressed, binding.key, binding.chords))
                return true;
        return false;
    }
    bool IsActionReleased(Action a) const {
        for (const auto& binding : actionKeys_[static_cast<size_t>(a)])
            if (Matches(keysReleased, binding.key, binding.chords))
                return true;
        return false;
    }

    void SetDefaultBindings() {
        for (auto& v : actionKeys_)
            v.clear();
        BindAction(Action::MoveForward, tour::Key::W);
        BindAction(Action::MoveBack, tour::Key::S);
        BindAction(Action::MoveLeft, tour::Key::A);
        BindAction(Action::MoveRight, tour::Key::D);
        BindAction(Action::MoveUp, tour::Key::E);
        BindAction(Action::MoveUp, tour::Key::Space);
        BindAction(Action::MoveDown, tour::Key::Q);
        BindAction(Action::Sprint, tour::Key::LeftShift);
        BindAction(Action::Sprint, tour::Key::RightShift);
        BindAction(Action::Crouch, tour::Key::LeftControl);
        BindAction(Action::UiCancel, tour::Key::Escape);
        BindAction(Action::UiConfirm, tour::Key::Enter);
    }

  private:
    // Four shortcut modifiers give 16 combinations. One bit per combination
    // preserves multiple distinct presses/releases in a single frame.
    using KeyState = std::array<uint16_t, KeyCount>;
    struct ActionBinding {
        int key;
        uint16_t chords;
    };
    static constexpr uint16_t ChordBit(uint16_t mods) {
        constexpr uint16_t mask = ModifierShift | ModifierCtrl | ModifierAlt | ModifierSuper;
        static_assert(mask == 15);
        return static_cast<uint16_t>(1u << (mods & mask));
    }
    static bool Matches(const KeyState& state, int key, uint16_t chords) {
        return validKey(key) && (state[key] & chords) != 0;
    }
    static bool validKey(int key) {
        return key >= 0 && key < KeyCount;
    }
    static bool validMouseButton(int b) {
        return b >= 0 && b < MouseButtonCount;
    }

    void addGamepad(tour::GamepadId id, const std::string& name) {
        for (const auto& g : gamepads_)
            if (g.id == id)
                return;
        GamepadState st;
        st.id = id;
        st.name = name;
        gamepads_.push_back(std::move(st));
    }
    void removeGamepad(tour::GamepadId id) {
        for (auto it = gamepads_.begin(); it != gamepads_.end(); ++it) {
            if (it->id == id) {
                gamepads_.erase(it);
                return;
            }
        }
    }
    void onGamepadAxis(tour::GamepadId id, tour::GamepadAxis axis, float value) {
        for (auto& g : gamepads_) {
            if (g.id == id && axis >= tour::GamepadAxis::LeftX && axis < tour::GamepadAxis::Count) {
                g.axes[static_cast<int>(axis)] = value;
                return;
            }
        }
    }
    void onGamepadButton(tour::GamepadId id, tour::GamepadButton button, bool down) {
        for (auto& g : gamepads_) {
            if (g.id == id && button >= tour::GamepadButton::South &&
                button < tour::GamepadButton::Count) {
                const int b = static_cast<int>(button);
                if (down) {
                    if (!g.btnDown[b])
                        g.btnPressed[b] = true;
                    g.btnDown[b] = true;
                } else {
                    if (g.btnDown[b])
                        g.btnReleased[b] = true;
                    g.btnDown[b] = false;
                }
                return;
            }
        }
    }

    KeyState keysDown{};
    KeyState keysPressed{};
    KeyState keysReleased{};

    std::array<bool, MouseButtonCount> mouseDown{};
    std::array<bool, MouseButtonCount> mousePressed{};
    std::array<bool, MouseButtonCount> mouseReleased{};

    double mouseX = 0.0, mouseY = 0.0;
    double lastMouseX = 0.0, lastMouseY = 0.0;
    double mouseDeltaX = 0.0, mouseDeltaY = 0.0;
    float relMouseDeltaX = 0.0f, relMouseDeltaY = 0.0f;
    double scrollDeltaX = 0.0, scrollDeltaY = 0.0;
    bool hasMousePosition = false;
    int keyMods = 0;
    std::string textInput;
    bool quitRequested = false;

    PenState pen_{};
    bool penPressed_ = false, penReleased_ = false;
    std::vector<GamepadState> gamepads_;
    float stickDeadzone_ = 0.12f;   // left stick (radial)
    float lookDeadzone_ = 0.20f;    // right stick (radial; drifty pads need it big)
    float triggerDeadzone_ = 0.05f; // triggers (0..1 cut + rescale)
    std::array<std::vector<ActionBinding>, static_cast<size_t>(Action::Count)> actionKeys_;
};

} // namespace tour

// GLOBAL compat alias (the migration bridge - retire with the call
// sites; the boundary scanner guards against NEW globals).
using tour::Input;
