// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>

namespace smvk::table {

// The CPU may copy a record directly into a storage buffer. This is a
// necessary condition, not shader reflection: owners must still pin member
// offsets, initialized padding and the shader's actual array stride.
template <typename T>
concept GpuRecord = std::is_standard_layout_v<T> && std::is_trivially_copyable_v<T> &&
                    std::is_same_v<T, std::remove_cv_t<T>> && !std::is_pointer_v<T> &&
                    !std::is_member_pointer_v<T> && !std::is_array_v<T> && !std::is_union_v<T> &&
                    sizeof(T) % 4 == 0;

// One boundary between record units and byte-oriented RHI writers.
// A writer consumes the borrowed bytes synchronously and returns acceptance.
template <GpuRecord T> struct GpuData {
    using Entry = T;
    static constexpr size_t Stride = sizeof(T);
    static constexpr size_t Alignment = alignof(T);
    static constexpr size_t MaxRows = std::numeric_limits<size_t>::max() / Stride;

    [[nodiscard]] static constexpr bool Bytes(size_t count, size_t& bytes) noexcept {
        if (count > MaxRows)
            return false;
        bytes = count * Stride;
        return true;
    }

    template <typename Writer>
    [[nodiscard]] static bool Write(size_t capacity,
                                    size_t first,
                                    const T* data,
                                    size_t count,
                                    Writer&& writer) {
        if (capacity > MaxRows || first > capacity || count > capacity - first)
            return false;
        return count == 0 || (data && writer(first * Stride, data, count * Stride));
    }
};

// Fixed-stride rings are owned by the renderer. The consumer's BDA and
// producer's upload offset must use the same stride even on a short frame.
template <GpuRecord T, size_t Rows, uint32_t Flights> struct FrameSlice {
    static_assert(Rows > 0 && Flights > 0 && Rows <= GpuData<T>::MaxRows / Flights);
    static constexpr size_t BytesPerFlight = Rows * sizeof(T);

    [[nodiscard]] static constexpr size_t Offset(uint32_t flight) noexcept {
        assert(flight < Flights);
        return size_t(flight) * BytesPerFlight;
    }

    template <typename Writer>
    [[nodiscard]] static bool Write(uint32_t flight,
                                    size_t first,
                                    const T* data,
                                    size_t count,
                                    Writer&& writer) {
        if (flight >= Flights)
            return false;
        return GpuData<T>::Write(
            Rows, first, data, count, [&](size_t offset, const T* records, size_t bytes) {
                return writer(Offset(flight) + offset, records, bytes);
            });
    }
};

inline constexpr size_t PageSize = 64u * 1024u;

// The quantum is a whole number of wire records. A large record gets a
// page of its own. There is still just one contiguous allocation per flight.
template <GpuRecord T> struct PageLayout {
    using Entry = T;
    static constexpr size_t EntryBytes = GpuData<T>::Stride;
    static constexpr size_t RowsPerPage = EntryBytes > PageSize ? 1 : PageSize / EntryBytes;
    static constexpr size_t PageBytes = RowsPerPage * EntryBytes;

    [[nodiscard]] static constexpr bool Capacity(size_t rows, size_t& capacity) noexcept {
        const size_t pages = rows ? 1 + (rows - 1) / RowsPerPage : 0;
        if (pages > UINT32_MAX / RowsPerPage || pages > GpuData<T>::MaxRows / RowsPerPage)
            return false;
        capacity = pages * RowsPerPage;
        return true;
    }

    [[nodiscard]] static constexpr bool Bytes(size_t rows, size_t& bytes) noexcept {
        size_t capacity = 0;
        return Capacity(rows, capacity) && GpuData<T>::Bytes(capacity, bytes);
    }
};
} // namespace smvk::table
