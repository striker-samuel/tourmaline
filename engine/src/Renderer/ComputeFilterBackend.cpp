// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Renderer/ComputeFilterBackend.h>

#include <cstdio>

namespace tour {

bool ComputeFilterBackend::Initialize(GeometryBackendResources& resources) {
    // Shader sources are restored. The host dispatch and draw-record
    // bindings still need to be adapted to this backend.
    (void)resources;
    std::fprintf(stderr, "[ComputeFilterBackend] unavailable: filter dispatch is not integrated\n");
    return false;
}

void ComputeFilterBackend::Shutdown(GeometryBackendResources&) noexcept {}

void ComputeFilterBackend::Generate(const GeometryFrameInputs&) {}

void ComputeFilterBackend::RecordDepth(GeometryPassRecorder&, const GeometryFrameInputs&) {}

void ComputeFilterBackend::RecordOpaque(GeometryPassRecorder&, const GeometryFrameInputs&) {}

void ComputeFilterBackend::RecordMasked(GeometryPassRecorder&, const GeometryFrameInputs&) {}

} // namespace tour
