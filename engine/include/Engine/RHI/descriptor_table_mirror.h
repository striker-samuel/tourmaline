// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/RHI/raw_table.h>
#include <Engine/RHI/table_mirror.h>

namespace smvk::table {
// The descriptor adapter still allocates ordinary storage buffers. Only
// buffer ownership, page growth and publication are shared with BDA.
template <typename T, uint32_t FrameCount, typename Buffer, Layout Kind = Layout::Packed>
using DescriptorTableMirror = TableMirror<Table<T, FrameCount, Kind>, Buffer>;
} // namespace smvk::table
