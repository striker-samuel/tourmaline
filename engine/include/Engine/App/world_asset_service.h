// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Asset/lut_handle.h>
#include <Engine/Asset/mesh_handle.h>

#include <cstdint>
#include <string>

namespace tour {
// The operations consumed by World and its game nodes. A host may install
// a catalog-backed service, supply a test double, or leave World detached.
// Service destruction releases retained pages while the world is alive.
class WorldAssetService {
  public:
    virtual ~WorldAssetService() = default;
    virtual app::MeshHandle LoadMesh(uint64_t key, std::string& error) = 0;
    virtual bool MeshValid(app::MeshHandle mesh) const = 0;
    virtual uint32_t MeshWorldIndex(app::MeshHandle mesh) const = 0;
    virtual bool UnloadMesh(app::MeshHandle mesh) = 0;
    virtual app::LutHandle LoadLut(uint64_t key, std::string& error) = 0;
    virtual bool SetLut(app::LutHandle lut) = 0;
    virtual bool UnloadLut(app::LutHandle lut) = 0;
};
} // namespace tour
