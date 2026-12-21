// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// G-buffer 2 alpha is a point-sampled UNORM8 key. Crown cards need an
// explicit tag because their shading normal is unrelated to card facing.
// Always map overflowing material IDs to unindexed, including ID 254.
static const uint GB_CROWN = 254u;
static const uint GB_UNINDEXED = 255u;

float GbufferMaterialKey(uint materialId, bool crown)
{
    uint key = crown ? GB_CROWN : (materialId < GB_CROWN ? materialId : GB_UNINDEXED);
    return float(key) / 255.0f;
}

bool GbufferIsCrown(float key)
{
    return uint(round(key * 255.0f)) == GB_CROWN;
}
