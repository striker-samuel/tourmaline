// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Backend enumeration + selection. The frame composer (WorldRenderer) selects
// a geometry backend through this registry and fails loudly when a requested
// backend is unavailable (device feature / shader / not-yet-ported). It keeps
// the backend enum a pure data value while the registry owns the
// capability-to-instance mapping.
#include <Engine/Renderer/GeometryBackend.h>
#include <memory>

namespace tour {

class GeometryBackendRegistry {
  public:
    // Whether the backend has an integrated host path. Task/mesh still
    // needs an adapter. ComputeFilter has shaders but lacks dispatch.
    // Initialize checks the device-specific resources.
    static bool IsAvailable(GeometryBackendKind kind) noexcept;

    // Returns a caller-owned adapter where one exists. ComputeFilter is
    // constructible for inspection even though Initialize returns false.
    static std::unique_ptr<IGeometryBackend> Create(GeometryBackendKind kind);
};

} // namespace tour
