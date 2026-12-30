// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/GI/solar_probe.h>
#include <Engine/Rendergraph/ddgi_bake_page.h>
#include <Engine/Rendergraph/ddgi_bake_pages.h>
#include <Engine/Rendergraph/ddgi_types.h>
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace tour::gi {

// The GPU baker, pak assembler and runtime must agree on the grid and
// section strides before any page is uploaded for shader access.
inline constexpr uint32_t kDdgiPageDim = 8;
inline constexpr float kDdgiPageSpacing = 2.f;

// Surface climate is a function of XZ. Evaluate each lattice column once.
// Address it from integer world cells so adjacent pages (including those
// on the negative side of zero) agree exactly at their shared endpoints.
template <class Visit>
inline void DdgiPageColumns(smvk::ddgi::BakePageKey key, float spacing, Visit visit) {
    constexpr int64_t side = kDdgiPageDim - 1;
    for (uint32_t z = 0; z < kDdgiPageDim; ++z)
        for (uint32_t x = 0; x < kDdgiPageDim; ++x)
            visit(x + z * kDdgiPageDim,
                  float(side * key.x + x) * spacing,
                  float(side * key.z + z) * spacing);
}

// The existing header already stores exact spacing. Preserve base filenames
// and wire versions, including solar pages, while disambiguating equal XYZ.
inline constexpr float DdgiPageSpacing(uint32_t cascade) {
    return cascade < smvk::ddgi::kBakeScale.size()
               ? kDdgiPageSpacing * smvk::ddgi::kBakeScale[cascade]
               : 0.f;
}
inline constexpr uint64_t DdgiPageBytes(bool solar) {
    constexpr uint64_t probes = kDdgiPageDim * kDdgiPageDim * kDdgiPageDim;
    return probes *
           ((solar ? SolarKeyCount : 1u) * smvk::ddgi::kIrrStride * sizeof(smvk::ddgi::Irradiance) +
            smvk::ddgi::kDistanceBins * sizeof(smvk::ddgi::DistanceMoments));
}

// Model the allocator exactly, including the tail of the final 64 MiB block.
inline constexpr size_t DdgiPoolChunk(size_t first, size_t pages, bool solar) {
    constexpr size_t probes = kDdgiPageDim * kDdgiPageDim * kDdgiPageDim;
    constexpr size_t distance =
        probes * smvk::ddgi::kDistanceBins * sizeof(smvk::ddgi::DistanceMoments);
    const size_t largest = std::max<size_t>(distance, DdgiPageBytes(solar) - distance);
    const size_t perBuffer = (64u << 20) / largest;
    const size_t wanted = std::max(first + 1, pages) - first;
    return std::min<size_t>(smvk::ddgi::kDdgiMaxBakedPages - first,
                            std::clamp<size_t>(wanted, solar ? 1u : 8u, perBuffer));
}

inline uint32_t DdgiPageCascade(const smvk::ddgi::BakePageHeader& h) {
    for (uint32_t i = 1; i < smvk::ddgi::kBakeScale.size(); ++i)
        if (h.spacing == DdgiPageSpacing(i))
            return i;
    return 0u;
}

inline std::string DdgiPageName(const smvk::ddgi::BakePageHeader& h) {
    const auto level = DdgiPageCascade(h);
    return (level ? "c" + std::to_string(level) + "_" : "") + std::to_string(h.keyX) + "_" +
           std::to_string(h.keyY) + "_" + std::to_string(h.keyZ) + ".ddgipage";
}

inline bool DdgiPageLayoutMatches(const smvk::ddgi::BakePageHeader& h) {
    const float side = (kDdgiPageDim - 1) * h.spacing;
    constexpr uint64_t probes = kDdgiPageDim * kDdgiPageDim * kDdgiPageDim;
    if (h.version != smvk::ddgi::BakePageHeader::kVersion && !h.Solar())
        return false;
    return h.dims[0] == kDdgiPageDim && h.dims[1] == kDdgiPageDim && h.dims[2] == kDdgiPageDim &&
           h.spacing == DdgiPageSpacing(DdgiPageCascade(h)) && h.probeCount == probes &&
           h.origin[0] == h.keyX * side && h.origin[1] == h.keyY * side &&
           h.origin[2] == h.keyZ * side &&
           h.irradianceBytes == (h.Solar() ? SolarKeyCount : 1u) * probes * smvk::ddgi::kIrrStride *
                                    sizeof(smvk::ddgi::Irradiance) &&
           h.distanceBytes ==
               probes * smvk::ddgi::kDistanceBins * sizeof(smvk::ddgi::DistanceMoments) &&
           (h.offsetBytes == 0 || (!h.Solar() && h.offsetBytes == probes * 4 * sizeof(float)));
}

// Every solar iteration sequence starts at ray zero on the same static
// page. Only irradiance depends on the sun. Never share geometry across
// keys if the trace, validity mask or probe relocation changed.
struct SolarDdgiBake {
    uint8_t key = 0;
    std::vector<uint8_t> irradiance;
    std::vector<uint8_t> distance;

    bool Append(std::span<const uint8_t> irr, std::span<const uint8_t> dist) {
        constexpr size_t probes = kDdgiPageDim * kDdgiPageDim * kDdgiPageDim;
        constexpr size_t stride = smvk::ddgi::kIrrStride * sizeof(smvk::ddgi::Irradiance);
        if (key >= SolarKeyCount || irr.size() != probes * stride ||
            dist.size() != probes * smvk::ddgi::kDistanceBins * sizeof(smvk::ddgi::DistanceMoments))
            return false;
        if (!key) {
            irradiance.clear();
            irradiance.reserve(SolarKeyCount * irr.size());
            distance.assign(dist.begin(), dist.end());
        } else {
            if (distance.size() != dist.size() || irradiance.size() != key * irr.size() ||
                std::memcmp(distance.data(), dist.data(), dist.size()) != 0)
                return false;
            for (size_t i = 0; i < probes; ++i) {
                const size_t offset = (i + 1) * stride - sizeof(smvk::ddgi::Irradiance);
                if (std::memcmp(irradiance.data() + offset,
                                irr.data() + offset,
                                sizeof(smvk::ddgi::Irradiance)) != 0)
                    return false;
                // The blend shader writes the same validity to all bins.
                const size_t valid = i * stride + offsetof(smvk::ddgi::Irradiance, valid);
                if (std::memcmp(irradiance.data() + valid, irr.data() + valid, sizeof(float)) != 0)
                    return false;
            }
        }
        irradiance.insert(irradiance.end(), irr.begin(), irr.end());
        ++key;
        return true;
    }
};

} // namespace tour::gi
