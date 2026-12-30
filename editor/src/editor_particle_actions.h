// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace editor::particles {

enum class Kind { Anchor, Painted, Terrain, Placement, Height, Emitter, Custom };
inline constexpr std::array<std::string_view, 7>
    kinds{"anchor", "painted", "terrain", "placement", "height", "emitter", "custom"};
enum class Property { Rate, Lifetime, Speed, Radius, Size, Color, Height, Selector, Mesh };
inline constexpr std::array<std::string_view, 9> properties{"rate",
                                                            "lifetime",
                                                            "speed",
                                                            "radius",
                                                            "size",
                                                            "color",
                                                            "height",
                                                            "selector",
                                                            "mesh"};
constexpr unsigned components(Property p) {
    return p == Property::Color ? 3 : p == Property::Size || p == Property::Height ? 2 : 1;
}

enum class FileOp { Status, New, Save, Copy, Reload, Discard };
inline constexpr std::array<std::string_view, 6> fileOps{"status",
                                                         "new",
                                                         "save",
                                                         "copy",
                                                         "reload",
                                                         "discard"};
struct FileInfo {
    std::array<char, 33> guid{};
    bool dirty{}, external{};
    uint64_t version{};
};
enum class PreviewMode { Off, Solo, Graph };
inline constexpr std::array<std::string_view, 3> modes{"off", "solo", "graph"};
enum class Transport { Status, Pixels, Off, Solo, Graph, Play, Pause, Step, Restart, Camera };
inline constexpr std::array<std::string_view, 10> controls{"status",
                                                           "pixels",
                                                           "off",
                                                           "solo",
                                                           "graph",
                                                           "play",
                                                           "pause",
                                                           "step",
                                                           "restart",
                                                           "camera"};
struct Playback {
    PreviewMode mode = PreviewMode::Off;
    uint32_t solo{};
    bool playing = true;
    bool step{};
    float seconds{};
    // Azimuth, elevation (degrees) and distance (metres).
    std::array<float, 3> camera{0.f, 12.f, 5.f};
    bool orthographic = false;
    uint32_t tick{};
};
enum class Motion {
    Inspect,
    Continuous,
    Wall,
    Surface,
    Fracture,
    Skinned,
    Count,
    Seed,
    Life,
    Radius,
    Delay,
    Settle,
    Offset,
    Release,
    Limit,
    Strength
};
inline constexpr std::array<std::string_view, 16> motionNames{"inspect",
                                                              "continuous",
                                                              "wall",
                                                              "surface",
                                                              "fracture",
                                                              "skinned",
                                                              "count",
                                                              "seed",
                                                              "life",
                                                              "radius",
                                                              "delay",
                                                              "settle",
                                                              "offset",
                                                              "release",
                                                              "limit",
                                                              "strength"};
struct MotionInfo {
    Motion kind = Motion::Continuous;
    uint64_t key{};
    uint32_t count{}, seed{};
    float life{}, radius{}, delay{}, settle{}, offset{}, release{}, limit{}, strength{};
};
enum class Op {
    Stage,
    MotionProgram,
    Status,
    Node,
    Link,
    Read,
    Select,
    Add,
    Insert,
    Remove,
    Connect,
    Disconnect,
    Move,
    Set,
    Undo,
    Redo
};
struct Command {
    Op op = Op::Status;
    uint32_t id{}, to{};
    Kind kind = Kind::Anchor;
    Property property = Property::Rate;
    std::array<float, 3> value{};
    Transport control{};
    Motion motion{};
    bool writes() const {
        if (op == Op::MotionProgram)
            return motion != Motion::Inspect;
        return op == Op::Stage ? control > Transport::Pixels : op >= Op::Select;
    }
};
struct Info {
    Command request;
    Playback playback;
    bool stageReady{};
    MotionInfo motion;
    struct Measurement {
        bool ready{};
        uint32_t requested{}, granted{}, dropped{}, expired{};
        uint64_t tick{}, age{}, bytes{};
        uint32_t capture{};
    } gpu;
    uint32_t nodes{}, links{}, selected{}, undo{}, redo{}, next{}, from{};
    bool changed{};
    float x{}, y{};
    uint32_t billboards{}, meshes{};
    enum class Preview { Idle, Ready, Empty, Limited, Failed } preview{};
};
} // namespace editor::particles
