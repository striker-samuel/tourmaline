// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/RHI/DescriptorLimits.h>
#include <Engine/RHI/resource_manager.h>
#include <bitset>

namespace smvk::detail {

// Descriptor slots consumed by the published instance and micromap data.
// A new world texture association is a separate registry revision. Creating
// unrelated textures (e.g. on a viewport resize) must leave this cache valid.
struct RayTextureDependencies {
    std::bitset<limits::MaxTextures> opacity, shading;

    void include(const RayTracingInstance& instance) {
        if (instance.opacityMode == 1 && instance.opacityTextureIndex < opacity.size())
            opacity.set(instance.opacityTextureIndex);
        // Hit records encode slot + 1. The metallic map also carries two
        // channel bits. Validate before casting floating-point inputs.
        const float base = instance.pbr[2], metallic = instance.pbr[3];
        if (base >= 1 && base <= float(limits::MaxTextures))
            shading.set(uint32_t(base) - 1);
        if (metallic >= 4 && metallic < float((limits::MaxTextures + 1) << 2))
            shading.set((uint32_t(metallic) >> 2) - 1);
    }

    bool invalidates(uint32_t slot, bool stableMip) const {
        // Shading reads a stable slot directly, but opacity is baked.
        return slot >= opacity.size() || opacity[slot] || (!stableMip && shading[slot]);
    }
};

} // namespace smvk::detail
