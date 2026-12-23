// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <fstream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>

namespace app::bistro {

// One strict MessagePack document, shared with tools/level_zones.py.
inline nlohmann::json ReadLevelZones(const std::string& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("cannot open level zones " + path);
    auto zones = nlohmann::json::from_msgpack(input, true, false);
    if (!zones.is_object())
        throw std::runtime_error("invalid MessagePack level zones " + path);
    return zones;
}

} // namespace app::bistro
