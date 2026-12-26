// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// GPU-facing storage, single CPU producer. Mutate outside Publish, which
// only writes an acquired/fenced flight. Each slot appears at most once in
// each flight's journal. The buffer owner controls allocation and fencing.
#include <Engine/Memory/arena.h>
#include <Engine/RHI/gpu_data.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <glm/glm.hpp>
#include <span>
#include <vector>

namespace smvk::table {

enum class Layout {
    WithIdentity, // Row<T>[] including GPU generation and liveness
    Packed,       // T[] with generations and liveness kept on the CPU
    Indexed,      // T[] with indices assigned by the external owner
};

inline constexpr uint32_t InvalidIndex = UINT32_MAX;

template <typename Payload> struct alignas(16) Row {
    Payload value{};
    glm::uvec4 identity{0u}; // x = generation, y = alive (0/1), z/w reserved
};

template <typename Payload> struct Handle {
    uint32_t slot = InvalidIndex;
    uint32_t generation = 0;
    [[nodiscard]] explicit operator bool() const noexcept {
        return slot != InvalidIndex && generation != 0;
    }
    [[nodiscard]] bool operator==(const Handle&) const = default;
};

namespace detail {

// The canonical array is already laid out for the GPU. Keep dirty tracking
// independent of which records carry generation metadata or who owns IDs.
template <GpuRecord Wire, uint32_t FrameCount> class TableStorage {
    static_assert(FrameCount > 0 && FrameCount <= 32);

  public:
    using Entry = Wire;
    using DataLayout = GpuData<Entry>;
    static constexpr uint32_t Flights = FrameCount;

    [[nodiscard]] const Entry* Data() const noexcept {
        return rows_.data();
    }
    [[nodiscard]] uint32_t Size() const noexcept {
        return static_cast<uint32_t>(rows_.size()); // includes tombstones
    }
    // Independent of the per-flight dirty logs. Publishing drains a log,
    // while CPU mirrors can still detect edits to an already pending slot.
    [[nodiscard]] uint64_t Revision() const noexcept {
        return revision_;
    }

    // Typed writer: bool(firstRow, const Entry* records, rowCount).
    // If any run fails, retry ALL runs, even those already accepted.
    // A replacement buffer always needs a full snapshot, even if clean.
    template <typename Writer>
    [[nodiscard]] bool PublishRows(uint32_t flight, bool forceFull, Writer&& write) {
        if (flight >= FrameCount)
            return false;
        auto& indices = pending_[flight];
        if (forceFull) {
            if (!rows_.empty() && !write(0, Data(), rows_.size()))
                return false;
        } else if (!indices.empty()) {
            std::sort(indices.begin(), indices.end());
            size_t first = indices[0];
            size_t end = first + 1;
            const auto flush = [&](size_t lo, size_t hi) {
                return write(lo, Data() + lo, hi - lo);
            };
            for (size_t k = 1; k < indices.size(); ++k) {
                if (indices[k] == end) {
                    ++end;
                } else {
                    if (!flush(first, end))
                        return false;
                    first = indices[k];
                    end = first + 1;
                }
            }
            if (!flush(first, end))
                return false;
        }
        for (uint32_t index : indices)
            pendingMasks_[index] &= ~(uint32_t(1) << flight);
        indices.clear();
        return true;
    }

    // Existing byte writers, including the RHI upload path.
    template <typename Writer>
    [[nodiscard]] bool Publish(uint32_t flight, bool forceFull, Writer&& write) {
        return PublishRows(flight, forceFull, [&](size_t first, const Entry* data, size_t count) {
            return DataLayout::Write(Size(), first, data, count, write);
        });
    }

    // Read-only until the next edit or publication. CPU mirrors can share
    // the journal without draining it or tracking a second list of edits.
    [[nodiscard]] std::span<const uint32_t> PendingIndices(uint32_t flight) const noexcept {
        return flight < FrameCount ? std::span<const uint32_t>(pending_[flight])
                                   : std::span<const uint32_t>();
    }

    [[nodiscard]] size_t PendingRows(uint32_t flight) const noexcept {
        return flight < FrameCount ? pending_[flight].size() : 0;
    }

  protected:
    void Resize(size_t size) {
        rows_.resize(size);
        pendingMasks_.resize(size, 0);
    }

    void Touch(uint32_t slot) {
        ++revision_;
        for (uint32_t f = 0; f < FrameCount; ++f) {
            const uint32_t bit = uint32_t(1) << f;
            if (!(pendingMasks_[slot] & bit)) {
                pendingMasks_[slot] |= bit;
                pending_[f].push_back(slot);
            }
        }
    }

    std::vector<Entry> rows_;

  private:
    std::vector<uint32_t> pendingMasks_;
    std::array<std::vector<uint32_t>, FrameCount> pending_{};
    uint64_t revision_ = 0;
};

template <typename T, Layout Kind>
using WireRow = std::conditional_t<Kind == Layout::WithIdentity, Row<T>, T>;
} // namespace detail

// Preserve the original handle tag for raw tables. No RawStorage objects
// are allocated and a packed handle cannot address a WithIdentity table.
template <typename T> struct alignas(16) RawStorage {
    T payload{};
};

template <GpuRecord Payload, uint32_t FrameCount, Layout Kind = Layout::WithIdentity>
class Table : public detail::TableStorage<detail::WireRow<Payload, Kind>, FrameCount> {
    static constexpr bool Packed = Kind == Layout::Packed;
    static_assert(Packed || Kind == Layout::WithIdentity);
    static_assert(Packed || (alignof(Payload) == 16 && sizeof(Payload) % 16 == 0));
    using Base = detail::TableStorage<detail::WireRow<Payload, Kind>, FrameCount>;
    using Base::rows_;
    using Base::Touch;

  public:
    using Value = Payload;
    using Id = Handle<std::conditional_t<Packed, RawStorage<Payload>, Payload>>;
    using typename Base::Entry;
    static constexpr Layout Format = Kind;

    [[nodiscard]] uint32_t LiveCount() const noexcept {
        return liveCount_;
    }
    [[nodiscard]] const std::vector<Entry>& Rows() const noexcept {
        return rows_;
    }

    [[nodiscard]] Id Insert(const Payload& value) {
        uint32_t slot;
        if (!free_.empty()) {
            slot = free_.back();
            free_.pop_back();
        } else {
            if (rows_.size() >= InvalidIndex)
                return {};
            slot = static_cast<uint32_t>(rows_.size());
            // Insert(*Get(id)) may borrow from this very array. Save the
            // source only on growth that can invalidate its address.
            if (rows_.size() == rows_.capacity()) {
                const Payload saved = value;
                Grow(1);
                return Activate(slot, saved);
            }
            Grow(1);
        }
        return Activate(slot, value);
    }

    // Ranges must remain adjacent even when the free list is fragmented.
    // The caller supplies an independent input array and space for count
    // IDs. Unlike Insert, this batch API cannot borrow from a growing table.
    [[nodiscard]] bool InsertContiguous(const Payload* payloads, size_t count, Id* ids) {
        if (!payloads || !ids || count == 0 || count > InvalidIndex)
            return false;
        uint32_t first = InvalidIndex;
        if (free_.size() >= count) {
            // Scratch belongs to FrameArena; no malloc-backed temporary sort.
            auto* ordered = static_cast<uint32_t*>(
                smvk::FrameArena().Allocate(free_.size() * sizeof(uint32_t), 16));
            std::copy(free_.begin(), free_.end(), ordered);
            std::sort(ordered, ordered + free_.size());
            for (size_t i = 0; i + count <= free_.size(); ++i) {
                if (ordered[i + count - 1] - ordered[i] == count - 1) {
                    first = ordered[i];
                    break;
                }
            }
        }
        if (first != InvalidIndex) {
            const uint64_t end = uint64_t(first) + count;
            free_.erase(std::remove_if(free_.begin(),
                                       free_.end(),
                                       [&](uint32_t slot) { return slot >= first && slot < end; }),
                        free_.end());
        } else {
            if (count > size_t(InvalidIndex) - rows_.size())
                return false;
            first = static_cast<uint32_t>(rows_.size());
            Grow(count);
        }
        for (size_t i = 0; i < count; ++i)
            ids[i] = Activate(first + static_cast<uint32_t>(i), payloads[i]);
        return true;
    }

    [[nodiscard]] bool InsertContiguous(std::span<const Payload> payloads, std::span<Id> ids) {
        return ids.size() >= payloads.size() &&
               InsertContiguous(payloads.data(), payloads.size(), ids.data());
    }

    // Backward compatibility for CPU-only tooling/tests; production scene
    // publication uses the caller-buffer overload above.
    [[nodiscard]] std::vector<Id> InsertContiguous(std::span<const Payload> payloads) {
        if (payloads.empty() || payloads.size() > InvalidIndex)
            return {};
        std::vector<Id> ids(payloads.size());
        if (!InsertContiguous(payloads, std::span<Id>(ids)))
            return {};
        return ids;
    }

    [[nodiscard]] bool Contains(Id id) const noexcept {
        return id && id.slot < rows_.size() && Identity(id.slot).x == id.generation &&
               Identity(id.slot).y == 1;
    }

    [[nodiscard]] const Payload* Get(Id id) const noexcept {
        return Contains(id) ? &PayloadOf(rows_[id.slot]) : nullptr;
    }

    [[nodiscard]] bool Update(Id id, const Payload& value) {
        if (!Contains(id))
            return false;
        PayloadOf(rows_[id.slot]) = value;
        Touch(id.slot);
        return true;
    }

    [[nodiscard]] bool Erase(Id id) {
        if (!Contains(id))
            return false;
        auto& identity = Identity(id.slot);
        PayloadOf(rows_[id.slot]) = {}; // tombstone must be GPU-visible
        identity.y = 0;
        --liveCount_;
        // Avoid ABA on uint32 generation wrap; permanently retire the slot
        // instead of allowing a decades-old handle to become valid again.
        if (identity.x != UINT32_MAX) {
            ++identity.x;
            free_.push_back(id.slot);
        }
        Touch(id.slot);
        return true;
    }

  private:
    // Only packed generational tables need a CPU sidecar. The shader never
    // sees these words, including when sizeof(Payload) is just eight bytes.
    struct NoSidecar {};
    std::conditional_t<Packed, std::vector<glm::uvec2>, NoSidecar> identities_;
    std::vector<uint32_t> free_;
    uint32_t liveCount_ = 0;

    static auto& PayloadOf(auto& entry) noexcept {
        if constexpr (Packed)
            return entry;
        else
            return entry.value;
    }

    [[nodiscard]] auto& Identity(uint32_t slot) noexcept {
        if constexpr (Packed)
            return identities_[slot];
        else
            return rows_[slot].identity;
    }
    [[nodiscard]] const auto& Identity(uint32_t slot) const noexcept {
        if constexpr (Packed)
            return identities_[slot];
        else
            return rows_[slot].identity;
    }

    void Grow(size_t count) {
        const size_t first = rows_.size();
        Base::Resize(first + count);
        if constexpr (Packed)
            identities_.resize(rows_.size(), glm::uvec2(1u, 0u));
        else
            for (size_t i = first; i < rows_.size(); ++i)
                rows_[i].identity.x = 1;
    }

    [[nodiscard]] Id Activate(uint32_t slot, const Payload& value) {
        auto& identity = Identity(slot);
        assert(identity.x != 0 && identity.y == 0);
        PayloadOf(rows_[slot]) = value;
        identity.y = 1;
        ++liveCount_;
        Touch(slot);
        return Id{slot, identity.x};
    }
};

// Fixed external IDs never recycle through a free list. A shorter snapshot
// writes T{} to its old tail on every flight. Equality is bytewise: the
// producer must initialize the complete representation, including padding.
template <GpuRecord T, uint32_t FrameCount>
class Table<T, FrameCount, Layout::Indexed> : public detail::TableStorage<T, FrameCount> {
    using Base = detail::TableStorage<T, FrameCount>;
    using Base::rows_;
    using Base::Touch;

  public:
    using Value = T;
    using Id = Handle<RawStorage<T>>;
    static constexpr Layout Format = Layout::Indexed;

    [[nodiscard]] const T* Get(uint32_t index) const noexcept {
        return index < rows_.size() ? &rows_[index] : nullptr;
    }
    [[nodiscard]] bool Set(uint32_t index, const T& value) {
        if (index >= rows_.size())
            return false;
        if (std::memcmp(&rows_[index], &value, sizeof(T)) != 0) {
            rows_[index] = value;
            Touch(index);
        }
        return true;
    }
    [[nodiscard]] bool EnsureSize(uint32_t count) {
        if (count == InvalidIndex)
            return false;
        const uint32_t first = Base::Size();
        if (count > first) {
            Base::Resize(count);
            for (uint32_t i = first; i < count; ++i)
                Touch(i);
        }
        return true;
    }
    [[nodiscard]] bool ClearTail(uint32_t logicalCount) {
        if (logicalCount > rows_.size())
            return false;
        for (uint32_t i = logicalCount; i < rows_.size(); ++i)
            if (!Set(i, T{}))
                return false;
        return true;
    }
    [[nodiscard]] bool Sync(const T* resolved, size_t count) {
        if ((!resolved && count) || count >= InvalidIndex ||
            !EnsureSize(static_cast<uint32_t>(count)))
            return false;
        for (uint32_t i = 0; i < count; ++i)
            if (!Set(i, resolved[i]))
                return false;
        return ClearTail(static_cast<uint32_t>(count));
    }
    [[nodiscard]] bool Sync(std::span<const T> resolved) {
        return Sync(resolved.data(), resolved.size());
    }
    void Reset() {
        *this = {};
    }
};

} // namespace smvk::table
