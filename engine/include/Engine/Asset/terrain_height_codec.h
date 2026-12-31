// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Asset/compression.h>
#include <array>
#include <cstring>
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace tour::height_codec {
// Typed R16 pages only. SMPA already verifies the CRC of the complete stored record.
// A typed page is always smaller than its raw extent. Old terrain readers reject
// the size mismatch. An ordinary interleaved page never needs magic sniffing.
inline constexpr uint32_t Magic = 0x36314854; // TH16: two byte planes, one LZ4 block
inline constexpr size_t Limit = 16u << 20;
using Header = std::array<uint32_t, 4>; // signature, decoded bytes, plane split, block bytes
static_assert(sizeof(Header) == 16);

inline bool Encode(std::span<const uint8_t> pixels, std::vector<uint8_t>& page, int accel = 1) {
    const size_t n = pixels.size();
    if (n < smvk::kCompressMinBytes || n > Limit || n % 2)
        return false;
    std::vector<uint8_t> planes(n);
    for (size_t i = 0; i < n / 2; ++i) {
        planes[i] = pixels[2 * i];
        planes[n / 2 + i] = pixels[2 * i + 1];
    }
    std::vector<uint8_t> block;
    if (!smvk::Lz4Compress(planes, block, accel) || block.size() + sizeof(Header) >= n)
        return false;
    const Header header{Magic, uint32_t(n), uint32_t(n / 2), uint32_t(block.size())};
    page.resize(sizeof(header) + block.size());
    std::memcpy(page.data(), &header, sizeof(header));
    std::memcpy(page.data() + sizeof(header), block.data(), block.size());
    return true;
}

inline bool Decode(std::span<const uint8_t> stored, size_t expected, std::vector<uint8_t>& pixels) {
    if (!expected || expected > Limit || expected % 2 || stored.size() <= sizeof(Header) ||
        stored.size() >= expected)
        return false;
    Header h{};
    std::memcpy(&h, stored.data(), sizeof(h));
    if (h[0] != Magic || h[1] != expected || h[2] != expected / 2 ||
        h[3] != stored.size() - sizeof(h))
        return false;
    std::vector<uint8_t> planes;
    if (!smvk::Lz4Decompress(stored.subspan(sizeof(h)), expected, planes))
        return false;
    pixels.resize(expected);
    size_t i = 0;
#if defined(__SSE2__) || defined(_M_X64)
    // Each R16 sample is little endian. Interleave only complete packets
    // inside both planes. No padding or alignment contract on input tiles.
    for (; i + 16 <= expected / 2; i += 16) {
        const auto lo = _mm_loadu_si128(reinterpret_cast<const __m128i*>(planes.data() + i));
        const auto hi =
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(planes.data() + expected / 2 + i));
        auto* dst = reinterpret_cast<__m128i*>(pixels.data() + 2 * i);
        _mm_storeu_si128(dst, _mm_unpacklo_epi8(lo, hi));
        _mm_storeu_si128(dst + 1, _mm_unpackhi_epi8(lo, hi));
    }
#endif
    for (; i < expected / 2; ++i) {
        pixels[2 * i] = planes[i];
        pixels[2 * i + 1] = planes[expected / 2 + i];
    }
    return true;
}
} // namespace tour::height_codec
