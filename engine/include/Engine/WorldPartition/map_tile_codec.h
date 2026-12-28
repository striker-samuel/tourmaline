// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
// Deterministic, bounded little-endian cooked Map tile placement page.
// Each SMPA tile is independently seekable. Geometry and local BVHs stay separate.

#include <Engine/WorldPartition/WorldMap.h>
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <type_traits>
#include <vector>

namespace tour {

inline constexpr uint32_t kTileMagic = 0x324C544D; // "MTL2" LE: world-scoped
inline constexpr uint32_t kMaxPlacementsPerTile = (1u << 20);
inline constexpr size_t kPlacementBytes = 16 + (16 * 8);
inline constexpr size_t kTileHeaderBytes = 4 + 4 + 8 + 8 + 8 + 4;

inline void WriteU32(std::vector<uint8_t>& bytes, uint32_t v) {
    for (int i = 0; i < 4; ++i)
        bytes.push_back(uint8_t(v >> (8 * i)));
}
inline void WriteU64(std::vector<uint8_t>& bytes, uint64_t v) {
    for (int i = 0; i < 8; ++i)
        bytes.push_back(uint8_t(v >> (8 * i)));
}
inline bool ReadU32(std::span<const uint8_t> bytes, size_t& pos, uint32_t& v) {
    if (pos > bytes.size() || bytes.size() - pos < 4)
        return false;
    v = 0;
    for (int i = 0; i < 4; ++i)
        v |= uint32_t(bytes[pos++]) << (i * 8);
    return true;
}
inline bool ReadU64(std::span<const uint8_t> bytes, size_t& pos, uint64_t& v) {
    if (pos > bytes.size() || bytes.size() - pos < 8)
        return false;
    v = 0;
    for (int i = 0; i < 8; ++i)
        v |= uint64_t(bytes[pos++]) << (i * 8);
    return true;
}
inline bool EncodeTile(const tour::worldpartition::WorldTileKey& tile,
                       std::span<const CookedMapPlacement> records,
                       std::vector<uint8_t>& out) {
    if (!tile.world || records.size() > kMaxPlacementsPerTile)
        return false;
    std::vector<uint8_t> result;
    result.reserve(kTileHeaderBytes + kPlacementBytes * records.size());
    WriteU32(result, kTileMagic);
    WriteU32(result, 2); // world-scoped codec version
    WriteU64(result, tile.world);
    WriteU64(result, std::bit_cast<uint64_t>(tile.cell.x));
    WriteU64(result, std::bit_cast<uint64_t>(tile.cell.z));
    WriteU32(result, uint32_t(records.size()));
    uint64_t previousId = 0;
    for (const auto& record : records) {
        if (!record.mapNodeId || record.mapNodeId <= previousId || !record.sceneAssetId)
            return false;
        previousId = record.mapNodeId;
        WriteU64(result, record.mapNodeId);
        WriteU64(result, record.sceneAssetId);
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r) {
                const double v = record.worldTransform[c][r];
                if (!std::isfinite(v))
                    return false;
                WriteU64(result, std::bit_cast<uint64_t>(v));
            }
    }
    out = std::move(result);
    return true;
}
namespace tile_detail {
inline bool FiniteTransform(const CookedMapPlacement& placement) {
#if defined(__SSE2__) || defined(_M_X64)
    // MTL2 uses IEEE binary64. A non-finite value has every exponent bit
    // set. Test two doubles at a time without evaluating signalling NaNs.
    static_assert(std::numeric_limits<double>::is_iec559 && sizeof(double) == 8);
    const auto mask = _mm_set_epi32(0x7ff00000, 0, 0x7ff00000, 0);
    const auto exponent = _mm_set1_epi32(0x7ff00000);
    auto invalid = _mm_setzero_si128();
    for (int col = 0; col < 4; ++col)
        for (int row = 0; row < 4; row += 2) {
            __m128i pair;
            std::memcpy(&pair, &placement.worldTransform[col][row], sizeof pair);
            const auto bits = _mm_and_si128(pair, mask);
            invalid = _mm_or_si128(invalid, _mm_cmpeq_epi32(bits, exponent));
        }
    return !_mm_movemask_epi8(invalid);
#else
    for (int col = 0; col < 4; ++col)
        for (int row = 0; row < 4; ++row)
            if (!std::isfinite(placement.worldTransform[col][row]))
                return false;
    return true;
#endif
}
enum class AppendResult { Ready, Invalid, Full };
inline AppendResult AppendTile(std::span<const uint8_t> bytes,
                               worldpartition::WorldTileKey expected,
                               std::vector<CookedMapPlacement>& out,
                               size_t limit) {
    if (bytes.size() < kTileHeaderBytes)
        return AppendResult::Invalid;
    size_t pos = 0;
    uint32_t magic = 0, version = 0, count = 0;
    uint64_t world = 0, x = 0, z = 0;
    if (!ReadU32(bytes, pos, magic) || magic != kTileMagic || !ReadU32(bytes, pos, version) ||
        version != 2 || !ReadU64(bytes, pos, world) || !ReadU64(bytes, pos, x) ||
        !ReadU64(bytes, pos, z) || !ReadU32(bytes, pos, count) || count > kMaxPlacementsPerTile)
        return AppendResult::Invalid;
    if (!world || world != expected.world || std::bit_cast<int64_t>(x) != expected.cell.x ||
        std::bit_cast<int64_t>(z) != expected.cell.z)
        return AppendResult::Invalid;
    if (size_t(count) > (std::numeric_limits<size_t>::max() - kTileHeaderBytes) / kPlacementBytes ||
        bytes.size() != kTileHeaderBytes + size_t(count) * kPlacementBytes)
        return AppendResult::Invalid;

    const size_t first = out.size();
    if (first > limit || count > limit - first)
        return AppendResult::Full;
    out.resize(first + count);
    // MTL2 has a 36-byte header. The payload is unaligned, so an aliasing
    // span of dmat4 would be UB. Copy directly into aligned caller storage.
    if constexpr (std::endian::native == std::endian::little &&
                  std::is_trivially_copyable_v<CookedMapPlacement> &&
                  sizeof(CookedMapPlacement) == kPlacementBytes &&
                  offsetof(CookedMapPlacement, mapNodeId) == 0 &&
                  offsetof(CookedMapPlacement, sceneAssetId) == 8 &&
                  offsetof(CookedMapPlacement, worldTransform) == 16) {
        if (count)
            std::memcpy(static_cast<void*>(out.data() + first),
                        bytes.data() + pos,
                        count * kPlacementBytes);
    } else {
        // Non-native layout. The exact length check above covers every word.
        for (size_t i = first; i < out.size(); ++i) {
            auto& record = out[i];
            ReadU64(bytes, pos, record.mapNodeId);
            ReadU64(bytes, pos, record.sceneAssetId);
            for (int col = 0; col < 4; ++col)
                for (int row = 0; row < 4; ++row) {
                    uint64_t bits = 0;
                    ReadU64(bytes, pos, bits);
                    record.worldTransform[col][row] = std::bit_cast<double>(bits);
                }
        }
    }
    uint64_t previousId = 0;
    for (size_t i = first; i < out.size(); ++i) {
        const auto& record = out[i];
        if (record.mapNodeId <= previousId || record.sceneAssetId == 0 ||
            !FiniteTransform(record)) {
            out.resize(first);
            return AppendResult::Invalid;
        }
        previousId = record.mapNodeId;
    }
    return AppendResult::Ready;
}
} // namespace tile_detail

inline bool DecodeTile(std::span<const uint8_t> bytes,
                       worldpartition::WorldTileKey expected,
                       std::vector<CookedMapPlacement>& out) {
    std::vector<CookedMapPlacement> records;
    if (tile_detail::AppendTile(bytes, expected, records, kMaxPlacementsPerTile) !=
        tile_detail::AppendResult::Ready)
        return false;
    out = std::move(records);
    return true;
}
} // namespace tour
