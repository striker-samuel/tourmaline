// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

uint2 TerrainStitch(uint2 grid, uint edges)
{
    // Collapse odd boundary vertices, including their skirts, onto the
    // shared even sample on a 2:1 interface. Parent morph is interior-only.
    if ((grid.x == 0 && (edges & 1u)) || (grid.x == 16 && (edges & 2u)))
        grid.y &= ~1u;
    if ((grid.y == 0 && (edges & 4u)) || (grid.y == 16 && (edges & 8u)))
        grid.x &= ~1u;
    return grid;
}

// RootPaint in terrain_quadtree.h. Keep the 129-wide virtual grid
// separate from ordinary 17-wide patches with a nonzero step.
static const uint TERRAIN_ROOT_PAINT = 1u << 29u;

uint2 TerrainRootPaintCoord(uint first, uint2 fine, uint row)
{
    return ((uint2(first % 129u, first / 129u) + fine) * (row - 1u) + 64u) / 128u;
}
