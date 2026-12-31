// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Core/Memory/alloc_config.h>

namespace tour::config {

// CPU arenas are frozen before device discovery. GPU pools are created
// later, so a host can promote once before the first residency consumer.
struct GpuResidencyConfig {
    GpuMemoryProfile profile;
    RuntimeConfig sizes;
};

const GpuResidencyConfig& GpuResidency(GpuMemoryProfile minimum = GpuMemoryProfile::Runtime);

} // namespace tour::config
