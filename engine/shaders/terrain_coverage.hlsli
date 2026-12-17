// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// Interpolate the authored hole mask across triangles at every LOD.
void ClipTerrain(float4 attributes) {
    clip(attributes.a - 0.5f);
}
