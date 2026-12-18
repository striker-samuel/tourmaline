// SPDX-License-Identifier: MIT
#pragma once

// Immutable, world-space payload for ONE baked DDGI page.
//
// Lifecycle (docs/ddgi_interactive_baking.md "interactive page baking"):
//   1. The bake service runs fixed-grid iterations on a bounded working
//      Volume (ddgi_bake_service.h) until a page converges.
//   2. After the iteration graph retires, the renderer synchronously downloads
//      the finished page's history (a background bake may block at publication).
//   3. PackBakePage() serializes a fixed POD header and the raw sections.
//      The renderer publishes the blob to the world and optionally to disk.
//   4. The reader uploads irradiance and moments into separate page pools.
//      Sampling uses the offsets already embedded in the irradiance records.
//
// The three data sections are raw GPU bytes (per-key irradiance = probeCount *
// kIrrStride * sizeof(Irradiance), distance moments = probeCount *
// kDistanceBins * sizeof(DistanceMoments), relocation offsets = probeCount *
// 4 * sizeof(float)), so a loaded page uploads without re-layout.

#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>
#include <vector>

namespace smvk::ddgi {

struct BakePageHeader {
    static constexpr uint32_t kMagic = 0x44444750u; // "DDGP"
    static constexpr uint32_t kVersion = 1u;
    static constexpr uint32_t kSolarVersion = 2u; // key-major irradiance, shared distances

    bool Solar() const noexcept {
        return version == kSolarVersion;
    }

    uint32_t magic = kMagic;
    uint32_t version = kVersion;
    int32_t keyX = 0, keyY = 0, keyZ = 0; // BakePageKey (page cell, world units)
    float origin[3] = {};                 // page grid min corner (world space)
    float spacing = 0.0f;                 // probe spacing (m)
    uint32_t dims[3] = {};                // probes per axis
    uint32_t probeCount = 0;              // dims[0] * dims[1] * dims[2]
    uint64_t revision = 0;                // bake revision (dirty-page queue)
    uint64_t sceneHash = 0;               // scene fingerprint
    uint64_t envHash = 0;                 // environment fingerprint (sun/sky)
    uint64_t lightsHash = 0;              // light fingerprint
    uint64_t irradianceBytes = 0;         // total for all keys (one for fixed light)
    uint64_t distanceBytes = 0;           // probeCount * kDistanceBins * sizeof(DistanceMoments)
    uint64_t offsetBytes = 0;             // probeCount * 4 * sizeof(float)
    uint64_t configHash = 0;              // formerly reserved, zero requires a rebake
};

// Fixed POD so the header is portable and mmap/read-friendly.
static_assert(sizeof(BakePageHeader) == 120, "BakePageHeader must stay a fixed 120-byte POD");

// FNV-1a 64: compact digest from the (string-form) region/env hashes so a page
// carries a self-describing fingerprint without variable-length digests.
inline uint64_t BakePageHash64(std::string_view s) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (const unsigned char c : s)
        h = (h ^ c) * 0x100000001b3ull;
    return h;
}

inline bool ValidBakePageSizes(const BakePageHeader& h) {
    uint32_t probes = 1;
    for (const auto dim : h.dims) {
        if (!dim || probes > UINT32_MAX / dim)
            return false;
        probes *= dim;
    }
    const uint64_t room = std::numeric_limits<size_t>::max() - sizeof(BakePageHeader);
    return h.probeCount == probes && h.irradianceBytes <= room &&
           h.distanceBytes <= room - h.irradianceBytes &&
           h.offsetBytes <= room - h.irradianceBytes - h.distanceBytes;
}

inline uint64_t BakePagePayloadBytes(const BakePageHeader& h) {
    return h.irradianceBytes + h.distanceBytes + h.offsetBytes;
}

// Serialize header + the three sections into one byte blob. A null section
// pointer with a nonzero byte count is a contract error (caller bug).
inline bool PackBakePage(const BakePageHeader& h,
                         const void* irradiance,
                         const void* distance,
                         const void* offsets,
                         std::vector<uint8_t>& out) {
    if (h.magic != BakePageHeader::kMagic ||
        (h.version != BakePageHeader::kVersion && !h.Solar()) || !ValidBakePageSizes(h))
        return false;
    const uint64_t total = BakePagePayloadBytes(h);
    if ((h.irradianceBytes && !irradiance) || (h.distanceBytes && !distance) ||
        (h.offsetBytes && !offsets))
        return false;
    out.resize(sizeof(BakePageHeader) + static_cast<size_t>(total));
    std::memcpy(out.data(), &h, sizeof(BakePageHeader));
    uint8_t* dst = out.data() + sizeof(BakePageHeader);
    if (h.irradianceBytes)
        std::memcpy(dst, irradiance, static_cast<size_t>(h.irradianceBytes));
    dst += static_cast<size_t>(h.irradianceBytes);
    if (h.distanceBytes)
        std::memcpy(dst, distance, static_cast<size_t>(h.distanceBytes));
    dst += static_cast<size_t>(h.distanceBytes);
    if (h.offsetBytes)
        std::memcpy(dst, offsets, static_cast<size_t>(h.offsetBytes));
    return true;
}

// Parse a page blob back into header + three section spans. Validates the
// magic/version, that the payload size matches exactly, and that probeCount is
// the dims product. The returned spans point into `data` (no copy).
inline bool UnpackBakePage(const uint8_t* data,
                           size_t size,
                           BakePageHeader& h,
                           const uint8_t*& irradiance,
                           const uint8_t*& distance,
                           const uint8_t*& offsets) {
    if (!data || size < sizeof(BakePageHeader))
        return false;
    std::memcpy(&h, data, sizeof(BakePageHeader));
    if (h.magic != BakePageHeader::kMagic ||
        (h.version != BakePageHeader::kVersion && !h.Solar()) || !ValidBakePageSizes(h))
        return false;
    const uint64_t total = BakePagePayloadBytes(h);
    if (total != size - sizeof(BakePageHeader))
        return false;
    const uint8_t* p = data + sizeof(BakePageHeader);
    irradiance = p;
    p += static_cast<size_t>(h.irradianceBytes);
    distance = p;
    p += static_cast<size_t>(h.distanceBytes);
    offsets = p;
    return true;
}

} // namespace smvk::ddgi
