// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Rendergraph/ddgi_bake_page.h>
#include <Engine/Rendergraph/ddgi_types.h>
#include <string>

namespace tour::gi {

// The GPU baker, pak assembler and runtime must agree on the grid and
// section strides before any page is uploaded for shader access.
inline constexpr uint32_t kDdgiPageDim = 8;
inline constexpr float kDdgiPageSpacing = 2.f;

inline std::string DdgiPageName(const smvk::ddgi::BakePageHeader& h) {
    return std::to_string(h.keyX) + "_" + std::to_string(h.keyY) + "_" + std::to_string(h.keyZ) +
           ".ddgipage";
}

inline bool DdgiPageLayoutMatches(const smvk::ddgi::BakePageHeader& h) {
    constexpr float side = (kDdgiPageDim - 1) * kDdgiPageSpacing;
    constexpr uint64_t probes = kDdgiPageDim * kDdgiPageDim * kDdgiPageDim;
    return h.dims[0] == kDdgiPageDim && h.dims[1] == kDdgiPageDim && h.dims[2] == kDdgiPageDim &&
           h.spacing == kDdgiPageSpacing && h.probeCount == probes &&
           h.origin[0] == h.keyX * side && h.origin[1] == h.keyY * side &&
           h.origin[2] == h.keyZ * side &&
           h.irradianceBytes == probes * smvk::ddgi::kIrrStride * sizeof(smvk::ddgi::Irradiance) &&
           h.distanceBytes ==
               probes * smvk::ddgi::kDistanceBins * sizeof(smvk::ddgi::DistanceMoments) &&
           (h.offsetBytes == 0 || h.offsetBytes == probes * 4 * sizeof(float));
}

} // namespace tour::gi
