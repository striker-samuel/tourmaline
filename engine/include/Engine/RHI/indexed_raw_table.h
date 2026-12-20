// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/RHI/raw_table.h>

namespace smvk::table {
template <typename T, uint32_t FrameCount>
using IndexedRawTable = Table<T, FrameCount, Layout::Indexed>;
} // namespace smvk::table
