// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// placement_instanced.vert supplies UVs and world normals at the same
// locations as direct meshes. Vertex color selects leaf coverage for the
// masked canopy or carries the untextured variant's vertex tint.
#define PLACEMENT_GBUFFER 1
#include "gbuffer.frag.hlsl"
