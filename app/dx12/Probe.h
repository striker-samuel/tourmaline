// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <Engine/Rendergraph/static_graph_compiler.h>

namespace smvk::dx12 {
namespace rg = smvk::rg;

// Descriptor indices are relative to the table for the access type.
// Slot zero is reserved for null. A ref never owns the allocation.
struct alignas(8) Ref {
    uint32_t slot = 0;
    uint32_t offset = 0;
};
struct Push {
    Ref frame, arguments, reserved[2];
};
static_assert(sizeof(Ref) == 8 && offsetof(Ref, offset) == 4);
static_assert(sizeof(Push) == 32 && offsetof(Push, arguments) == 8);

constexpr Ref CheckedRef(uint32_t slot, uint32_t tableSize, uint32_t offset,
                         uint32_t bytes, uint32_t capacity) {
    if (!slot || slot >= tableSize || !bytes || ((offset | bytes) & 3u) ||
        offset > capacity || bytes > capacity - offset)
        throw std::invalid_argument("invalid raw buffer range");
    return {slot, offset};
}

// Match the raw loads in Probe.hlsl. Nonzero offsets make a missing
// offset addition observable even when the descriptor index is correct.
struct Frame {
    uint32_t padding[2]{};
    Ref material;
};
struct Material {
    uint32_t padding = 0;
    uint32_t vertexCount = 3;
    float color[3]{0.25f, 0.5f, 1.f};
};
static_assert(sizeof(Frame) == 16 && offsetof(Frame, material) == 8);
static_assert(sizeof(Material) == 20 && offsetof(Material, vertexCount) == 4 &&
              offsetof(Material, color) == 8);
inline constexpr uint32_t SrvCount = 3, UavCount = 2;
inline constexpr uint32_t ArgumentBytes = 32;
inline constexpr Frame Scene{{}, CheckedRef(2, SrvCount, offsetof(Material, vertexCount),
                                             16, sizeof(Material))};
inline constexpr Push Constants{
    CheckedRef(1, SrvCount, offsetof(Frame, material), sizeof(Ref), sizeof(Frame)),
    CheckedRef(1, UavCount, 16, 16, ArgumentBytes), {}};

// Private layout tokens. These are never passed to the Vulkan executor.
enum Resource : uint32_t { FrameData, MaterialData, Arguments, Target, Readback, Count };
enum class State : uint32_t { GenericRead, Unordered, Indirect, Render, CopySource, CopyDest };
using States = std::array<State, Count>;
inline constexpr States Initial{State::GenericRead, State::GenericRead, State::Unordered,
                                State::Render, State::CopyDest};
enum Pass : uint32_t { Generate, Draw, Copy };

inline rg::Access Use(Resource id, State state, rg::Mode mode) {
    const auto token = static_cast<uint32_t>(state);
    return {id, mode, 1, uint64_t{1} << token, token};
}

inline rg::Plan CompileProbe() {
    using enum rg::Mode;
    // A compute dispatch on the DIRECT queue stays on the graphics stream.
    const auto frame = Use(FrameData, State::GenericRead, Read);
    const auto material = Use(MaterialData, State::GenericRead, Read);
    return rg::Compile({
        {0, rg::Queue::Graphics, {frame, material, Use(Arguments, State::Unordered, Write)}},
        {0, rg::Queue::Graphics, {frame, material, Use(Arguments, State::Indirect, Read),
                                 Use(Target, State::Render, Write)}},
        {0, rg::Queue::Graphics, {Use(Target, State::CopySource, Read),
                                 Use(Readback, State::CopyDest, Write)}}}, Count, 1);
}

// Consume beforePass in declaration order. An import has no previous
// in-graph writer. Consecutive UAV groups require explicit ordering.
template<class Barrier, class Record>
States Execute(const rg::Plan& plan, States states, Barrier barrier, Record record) {
    if (plan.sections.size() != 1 || !plan.sections.front().compute.empty() ||
        plan.timelines.size() != Count)
        throw std::invalid_argument("expected one direct queue section");
    auto change = [&](rg::Id id, const rg::Access& access, bool imported) {
        auto& current = states.at(id);
        const auto next = static_cast<State>(access.layout);
        if (access.layout > static_cast<uint32_t>(State::CopyDest))
            throw std::invalid_argument("unknown resource state");
        if (current != next || (!imported && next == State::Unordered))
            barrier(id, current, next);
        current = next;
    };
    for (rg::Id p = 0; p < plan.beforePass.size(); ++p) {
        const auto& before = plan.beforePass[p];
        for (auto id : before.imports)
            change(id, plan.timelines.at(id).at(0).access, true);
        for (auto index : before.barriers) {
            const auto& edge = plan.barriers.at(index);
            change(edge.resource, edge.after, false);
        }
        record(p);
    }
    return states;
}
} // namespace smvk::dx12
