// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/RHI/table.h>

namespace smvk::table {
template <typename T, uint32_t FrameCount>
using RawTable = Table<T, FrameCount, Layout::Packed>;
} // namespace smvk::table
