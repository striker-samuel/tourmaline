// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// placement_instanced.vert supplies UVs and world normals at the same
// locations as direct meshes. The untextured variant also needs vertex tint.
#define PLACEMENT_GBUFFER 1
#include "gbuffer.frag.hlsl"
