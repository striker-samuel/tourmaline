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

enum class Op {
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
    bool writes() const {
        return op >= Op::Select;
    }
};
struct Info {
    Command request;
    uint32_t nodes{}, links{}, selected{}, undo{}, redo{}, next{}, from{};
    bool changed{};
    float x{}, y{};
    uint32_t billboards{}, meshes{};
    enum class Preview { Idle, Ready, Empty, Limited, Failed } preview{};
};
} // namespace editor::particles
