// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Same lighting equations, without reserving registers for ground
// parallax, wet sand reflections and terrain inspection branches.
#define TERRAIN_SCATTER_ONLY
#include "terrain.frag.hlsl"
