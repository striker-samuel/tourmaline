// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Scene/scene_tables.h>
#include <array>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <string>

namespace app::bistro {
// Field order and stable IDs are declared in benchmarks/maps.nodeschema.
enum MapSchema : uint32_t {
    Course = 46101,
    CourseSamples,
    DescentCamera,
    DescentShot,
    RollingBody,
    Ecotope,
    TerrainSettings
};

template <size_t N>
std::array<float, N> MapFields(const tour::SchemaAssocRow& row, std::string* text = nullptr) {
    std::array<float, N> fields{};
    const auto& data = row.values;
    const auto bytes = N * sizeof(float);
    if (text) {
        uint32_t length = 0;
        if (data.size() < bytes + sizeof(length))
            throw std::runtime_error("missing map node string");
        std::memcpy(&length, data.data() + bytes, sizeof(length));
        const size_t padded = (size_t(length) + 3) & ~size_t(3);
        if (padded != data.size() - bytes - sizeof(length))
            throw std::runtime_error("invalid map node string length");
        text->assign(reinterpret_cast<const char*>(data.data() + bytes + sizeof(length)), length);
    } else if (data.size() != bytes) {
        throw std::runtime_error("wrong map node layout");
    }
    std::memcpy(fields.data(), data.data(), bytes);
    for (float value : fields)
        if (!std::isfinite(value))
            throw std::runtime_error("nonfinite map node field");
    return fields;
}

inline unsigned MapIndex(float value, unsigned limit) {
    if (!(value >= 0 && value < float(limit)) || std::floor(value) != value)
        throw std::runtime_error("invalid map node index");
    return unsigned(value);
}
} // namespace app::bistro
