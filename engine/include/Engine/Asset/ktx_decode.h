// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// Shared KTX2 -> RGBA8 CPU decode (the one decode the GI bakers and the SDF
// color bake both need). Extracted from GiDecodeKtxTexelData so the two
// consumers share the acceptance + transcode + mip-selection rules instead
// of duplicating the libktx call sequence.

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace tour {

// Decoded RGBA8 texel data (uint8, row-major, 4 channels). RGB is the RAW
// decoded byte stream (post-Basis-transcode; the KTX2 transfer function is
// NOT applied — `srgb` reports it so callers convert themselves). alpha = 255
// for RGB-only sources.
struct DecodedRgba8 {
    uint32_t width = 0;
    uint32_t height = 0;
    bool srgb = false;         // KTX2 transfer function (sRGB = true)
    std::vector<uint8_t> rgba; // width * height * 4, row-major
};

// Fail-closed KTX2 magic gate: every ktxTexture2_CreateFromMemory call MUST
// run this first. libktx's memory stream reads the 12-byte identifier (and
// the rest of the header) before it knows the buffer is short, so a
// truncated or non-KTX2 blob can AV-read past the heap allocation inside
// ktxMemStream_getdata (a real editor crash). The magic is the identity
// (the repo's "magic is the version, fail-closed" data rule): no 12-byte
// identifier, no parse.
inline bool IsKtx2Magic(const uint8_t* data, size_t size) {
    static constexpr uint8_t kKtx2Identifier[12] = {
        0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32, 0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A};
    if (data == nullptr || size < sizeof(kKtx2Identifier))
        return false;
    for (size_t i = 0; i < sizeof(kKtx2Identifier); ++i)
        if (data[i] != kKtx2Identifier[i])
            return false;
    return true;
}

// Decode a KTX2 payload to RGBA8 (mip 0, or the smallest mip whose width
// fits maxDim — never upscale a small texture). Basis-supercompressed
// payloads transcode to RGBA32 first. nullopt on decode failure / < 3
// components (the same acceptance rules as GiAverageKtxTexel).
std::optional<DecodedRgba8> DecodeKtx2ToRgba8(std::span<const uint8_t> ktxBytes, uint32_t maxDim);

} // namespace tour
