// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "surface_vertex.hlsli"

VSOut mainVS(uint vertex : SV_VertexID) {
    uint stride = surface.side + 2u;
    return SurfaceVertex(uint2(vertex % stride, vertex / stride));
}
