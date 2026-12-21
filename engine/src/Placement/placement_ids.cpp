// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/Placement/placement_ids.h>

#include "../../shaders/placement_shared.hlsl.h"

namespace tour {

StableID MakeStableID(uint64_t graphSeed,
                      uint32_t nodeId,
                      TileID tile,
                      uint32_t primitiveId,
                      uint32_t candidateIndex) {
    const auto id = placement_shared::PlacementMakeStableID(uint32_t(graphSeed),
                                                            uint32_t(graphSeed >> 32),
                                                            nodeId,
                                                            {tile.x, tile.y, tile.z},
                                                            primitiveId,
                                                            candidateIndex);
    return StableID{{id.x, id.y, id.z, id.w}};
}

ChannelHash HashChannel(StableID id, RandomChannel channel) {
    const auto h = placement_shared::PlacementHashChannel({id.w[0], id.w[1], id.w[2], id.w[3]},
                                                          uint32_t(channel));
    return {h.x, h.y};
}

} // namespace tour
