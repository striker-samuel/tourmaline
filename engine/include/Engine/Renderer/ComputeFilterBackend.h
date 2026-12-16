// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// The compute batch-cull and Hi-Z filter shaders are back in engine/shaders.
// Initialize and the registry keep this backend unavailable until its
// resources, dispatch and filtered draws are wired and validated together.
#include <Engine/Renderer/GeometryBackendTypes.h>

namespace tour {

class ComputeFilterBackend final : public IGeometryBackend {
  public:
    GeometryBackendKind Kind() const noexcept override {
        return GeometryBackendKind::ComputeFilter;
    }
    bool Initialize(GeometryBackendResources& resources) override;
    void Shutdown(GeometryBackendResources& resources) noexcept override;
    void Generate(const GeometryFrameInputs& inputs) override;
    void RecordDepth(GeometryPassRecorder& recorder, const GeometryFrameInputs& inputs) override;
    void RecordOpaque(GeometryPassRecorder& recorder, const GeometryFrameInputs& inputs) override;
    void RecordMasked(GeometryPassRecorder& recorder, const GeometryFrameInputs& inputs) override;
};

} // namespace tour
