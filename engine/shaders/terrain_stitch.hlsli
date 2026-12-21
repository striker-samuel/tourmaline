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
