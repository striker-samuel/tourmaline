// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// --terrain cook: terrain_src dir (terrain.meta + h_XX_ZZ.png + m_XX_ZZ.png)
// -> TRM3 metadata, native R16_UNORM ground/shadow tiles and packed
// linear mask textures. Height source B/A remain in the authoring PNGs.

#include <string>
#include <vector>

namespace tour {
struct WorldPage;
}

#include <Engine/Asset/pak.h>

namespace terraincook {

// Cooks every terrain blob into writer (compression follows the writer's
// mode). Returns false with err set on any validation/IO failure.
bool CookTerrainBlobs(const std::string& terrainDir,
                      tour::PakWriter& writer,
                      std::string& err,
                      const std::vector<const tour::WorldPage*>& scenes = {},
                      bool shuffleHeight = false,
                      int acceleration = 1);

} // namespace terraincook
