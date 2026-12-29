// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <Engine/smvk.h>

namespace smvk {

// RHI data only. The same records feed descriptor layout creation and
// CPU-side shader admission. Distinct slots may have the same kind.
enum class BindingKind : uint8_t {
    Sampled,
    Sampler,
    StorageImage,
    StorageBuffer,
    Acceleration,
    Unknown
};
enum class ImageShape : uint8_t { None, D2, D2Array, D3, Cube, D2MS, Unknown };

struct ShaderResource {
    uint32_t set = 0, binding = 0, count = 0;
    BindingKind kind = BindingKind::Unknown;
    ImageShape shape = ImageShape::None;
    bool runtimeArray = false, writable = false;
    bool operator==(const ShaderResource&) const = default;
};

struct BindingSlot {
    Bindings binding;
    BindingKind kind;
    uint32_t capacity;
    ImageShape shape = ImageShape::None;
    bool writable = false;
};

inline constexpr ShaderStage BindlessStages =
    ShaderStage::Vertex | ShaderStage::Fragment | ShaderStage::Compute;

// Procedural task and mesh shaders sample the same 2D surface maps as the
// vertex path. Other slots keep their original visibility. Never advertise
// extension stages in a device layout without task and mesh support.
inline constexpr ShaderStage BindingStages(Bindings slot, bool meshShaders) {
    if (meshShaders && (slot == kBinding_Textures || slot == kBinding_Samplers))
        return BindlessStages | ShaderStage::Task | ShaderStage::Mesh;
    return BindlessStages;
}

inline constexpr std::array<BindingSlot, kBinding_NumBindings> EngineBindingSlots(bool rayQueries) {
    using K = BindingKind;
    using S = ImageShape;
    return {{
        {kBinding_Textures, K::Sampled, limits::MaxTextures, S::D2},
        {kBinding_Samplers, K::Sampler, limits::MaxSamplers},
        {kBinding_StorageImages, K::StorageImage, limits::MaxTextures, S::D2, true},
        {kBinding_EngineGlobals, K::StorageBuffer, 1},
        {kBinding_VolumeTextures, K::Sampled, limits::MaxVolumeTextures, S::D3},
        {kBinding_Cubemaps, K::Sampled, limits::MaxTextures, S::Cube},
        {kBinding_MsaaTextures, K::Sampled, limits::MaxTextures, S::D2MS},
        {kBinding_VertexLightmap, K::StorageBuffer, 1},
        {kBinding_RayTracingScene, rayQueries ? K::Acceleration : K::StorageBuffer, 1},
    }};
}

static_assert([] {
    const auto slots = EngineBindingSlots(true);
    for (size_t i = 0; i < slots.size(); ++i)
        if (slots[i].binding != i || slots[i].capacity == 0)
            return false;
    return true;
}());

} // namespace smvk
