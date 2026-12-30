// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Renderer/ray_ground_asset.h>
#include <Engine/Rendergraph/terrain_blocks.h>
#include <algorithm>

namespace tour::ray_hulls {
// Match the finest uniform raster blocks everywhere, without oversampling
// the cooked height channel. Probe edits must never change this lattice.
inline uint32_t GroundQuads(const smvk::terrain::TerrainMeta& meta) {
    return std::min({smvk::terrain::BlocksPerAxis(meta) * smvk::terrain::kBlockLods[0],
                     smvk::terrain::TilesPerAxis(meta) * meta.hRes,
                     GroundHeader::Limit});
}
} // namespace tour::ray_hulls
