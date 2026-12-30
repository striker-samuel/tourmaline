// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>

namespace tour {
// Streaming form of the existing bake fingerprint. Finishing a digest
// leaves its state intact so the same source can serve many pages.
struct BakeInputDigest {
    uint64_t h = 1469598103934665603ull;
    size_t bytes = 0;
    void feed(const void* data, size_t size) {
        const auto* p = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < size; ++i) {
            h ^= p[i];
            h *= 1099511628211ull;
        }
        bytes += size;
    }
    void feed(const std::string& s) {
        feed(s.data(), s.size());
    }
    template <typename T> void feedPod(const T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        feed(&v, sizeof(v));
    }
    std::string str() const {
        uint64_t f = h;
        f ^= uint64_t(bytes) * 0x9E3779B97F4A7C15ull;
        f *= 0xFF51AFD7ED558CCDull;
        f ^= f >> 32;
        std::string out;
        out.reserve(16);
        static constexpr char hex[] = "0123456789abcdef";
        for (int i = 15; i >= 0; --i)
            out.push_back(hex[(f >> (4 * i)) & 0xF]);
        return out;
    }
};

// Yield at the byte limit without retaining a raw span across frames.
// The owner discards the cursor with its input revision.
struct BakeByteCursor {
    BakeInputDigest digest;
    bool append(std::string& out, const void* data, size_t size, size_t& budget) {
        if (digest.bytes > size)
            digest = {};
        const size_t remaining = size - digest.bytes;
        const size_t take = remaining < budget ? remaining : budget;
        if (take) {
            digest.feed(static_cast<const uint8_t*>(data) + digest.bytes, take);
            budget -= take;
        }
        if (take < remaining)
            return false;
        out += digest.str();
        return true;
    }
};
} // namespace tour
