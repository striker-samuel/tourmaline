// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Rendergraph/ddgi_types.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace tour::gi {

// The fixed indirect component of an authored lamp. The raster pass owns
// direct light, animation, light links and cookies. Energy is linear RGB
// times intensity. A point has outerCos = -2. Range zero means infinite.
struct alignas(16) DdgiEmitter {
    float position[3], range;
    float energy[3], outerCos;
    float axis[3], innerCos;
};
static_assert(sizeof(DdgiEmitter) == 48 && offsetof(DdgiEmitter, energy) == 16 &&
              offsetof(DdgiEmitter, axis) == 32);

// All hits on the longest allowed diffuse path, including probe relocation.
// Camera visibility / Forward+ tiles cannot determine this set.
inline bool CanLightGrid(const DdgiEmitter& light, const smvk::ddgi::Grid& grid) {
    if (light.range <= 0.f)
        return true;
    const float reach = light.range + grid.spacing + (1.f + float(grid.bounces)) * grid.maxDistance;
    float d2 = 0.f;
    for (unsigned a = 0; a < 3; ++a) {
        const float local = light.position[a] - grid.origin[a];
        const float delta = local - std::clamp(local, 0.f, (grid.dims[a] - 1) * grid.spacing);
        d2 += delta * delta;
    }
    return d2 <= reach * reach;
}

// A conservative box avoids scanning any lamps when a ray hits a distant
// hill. Keep the compact list behind the per-flight uniform slab, never
// in the fragment shader's parameter struct or the trace push constants.
struct alignas(16) DdgiEmitterSet {
    static constexpr uint32_t Capacity = 64;
    float low[3]{};
    uint32_t count = 0;
    float high[3]{};
    uint32_t unlimited = 0;
    DdgiEmitter lights[Capacity];

    bool Add(const DdgiEmitter& light) {
        if (count == Capacity)
            return false;
        if (light.range <= 0.f)
            unlimited = 1;
        for (unsigned a = 0; a < 3; ++a) {
            const float lo = light.position[a] - light.range;
            const float hi = light.position[a] + light.range;
            low[a] = count ? std::min(low[a], lo) : lo;
            high[a] = count ? std::max(high[a], hi) : hi;
        }
        lights[count++] = light;
        return true;
    }
    size_t Bytes() const {
        return offsetof(DdgiEmitterSet, lights) + count * sizeof(DdgiEmitter);
    }
};
static_assert(offsetof(DdgiEmitterSet, count) == 12 && offsetof(DdgiEmitterSet, high) == 16 &&
              offsetof(DdgiEmitterSet, unlimited) == 28 && offsetof(DdgiEmitterSet, lights) == 32);

} // namespace tour::gi
