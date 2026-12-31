// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Core/Memory/alloc_config.h>
#include <cstdint>
#include <string_view>

namespace editor {

// Use capacity, never transient free memory. Allow up to 512 MiB of
// driver reservations on a nominal 16 GiB device. Unknown stays small.
constexpr tour::config::GpuMemoryProfile EditorGpuProfile(uint64_t capacity,
                                                          std::string_view pin) {
    using namespace tour::config;
    if (pin == "editor" || pin == "16gb")
        return GpuMemoryProfile::Editor;
    if (pin.empty() || pin == "auto")
        return capacity >= 15872ull * kMiB ? GpuMemoryProfile::Editor : GpuMemoryProfile::Runtime;
    return GpuMemoryProfile::Runtime;
}

} // namespace editor
