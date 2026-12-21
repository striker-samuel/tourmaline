// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/RHI/table.h>
#include <optional>
#include <utility>

namespace smvk::table {

// One owning buffer per fenced flight. Buffer creation and the write path
// stay with the caller, so the same publication works for BDA, descriptor
// and device-free mirrors. One mirror is the sole journal consumer for its
// source table. A returned binding borrows storage until the next Publish
// for that flight. It describes the last accepted snapshot, even if the
// CPU has queued further edits for a later frame.
template <typename Source, typename Buffer> class TableMirror {
    using Pages = PageLayout<typename Source::Entry>;
    struct Flight {
        std::optional<Buffer> buffer;
        size_t capacityBytes = 0;
        uint64_t revision = 0;
        const Source* source = nullptr; // identity only, never dereferenced
        uint32_t published = 0;
    };
    std::array<Flight, Source::Flights> flights_{};

  public:
    struct Binding {
        const Buffer* buffer = nullptr;
        size_t capacityBytes = 0;
        uint32_t rowCount = 0; // includes tombstones
        uint64_t allocationRevision = 0;
        explicit operator bool() const noexcept {
            return buffer && rowCount;
        }
    };

    // Create: optional<Buffer>(capacityBytes). Write: bool(const Buffer&,
    // offsetBytes, const Entry*, byteCount). Both must finish using source
    // memory before returning. A partial failure hides the binding and
    // forces full replay, even when the dirty journal was initially empty.
    template <typename Create, typename Write>
    [[nodiscard]] bool Publish(Source& table, uint32_t flight, Create&& create, Write&& write) {
        if (flight >= Source::Flights)
            return false;
        auto& f = flights_[flight];
        const uint32_t rows = table.Size();
        bool full = !f.published || f.source != &table || rows < f.published;
        f.published = 0;
        if (!rows)
            return true;
        if (rows > f.capacityBytes / Pages::EntryBytes) {
            size_t bytes = 0;
            if (!Pages::Bytes(rows, bytes))
                return false;
            std::optional<Buffer> fresh = create(bytes);
            if (!fresh)
                return false;
            f.buffer.emplace(std::move(*fresh));
            f.capacityBytes = bytes;
            ++f.revision;
            full = true;
        }
        if (!table.Publish(flight, full, [&](size_t offset, const auto* data, size_t bytes) {
                return write(*f.buffer, offset, data, bytes);
            }))
            return false;
        f.source = &table;
        f.published = rows;
        return true;
    }

    [[nodiscard]] Binding GetBinding(uint32_t flight) const noexcept {
        if (flight >= Source::Flights)
            return {};
        const auto& f = flights_[flight];
        if (!f.published)
            return {};
        return {&*f.buffer, f.capacityBytes, f.published, f.revision};
    }

    [[nodiscard]] Binding GetBinding(const Source& table, uint32_t flight) const noexcept {
        const auto binding = GetBinding(flight);
        if (!binding || flights_[flight].source != &table || table.Size() < binding.rowCount ||
            table.Size() > binding.capacityBytes / Pages::EntryBytes)
            return {};
        return binding;
    }
};
} // namespace smvk::table
