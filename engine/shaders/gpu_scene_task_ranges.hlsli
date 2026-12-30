// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Class ranges are (first, count), shared by every consumer in a flight.
// Each block covers 256 work rows. Block sums become absolute bases.
struct GsTaskOffsets {
    uint2 ranges[4];
    uint4 blocks[4096];
};
