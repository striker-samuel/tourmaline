// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Marker consumed by tools/check_gpu_struct_layout.py; deliberately has no
// effect on C++ declarations or their ABI.
#ifndef GPU_STRUCT_NAME
#define GPU_STRUCT_NAME(shader_name)
#endif

// Also check the table's complete Row<T> against ShaderNameRow.
#ifndef GPU_TABLE_PAYLOAD
#define GPU_TABLE_PAYLOAD(shader_name) GPU_STRUCT_NAME(shader_name)
#endif
