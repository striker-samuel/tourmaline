// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstdint>

namespace tour::worldchannels {
enum class WeatherState : uint8_t { Clear, Storm, HeavyStorm };
inline constexpr std::array<const char*, 3> WeatherNames{"clear", "storm", "heavyStorm"};
} // namespace tour::worldchannels
