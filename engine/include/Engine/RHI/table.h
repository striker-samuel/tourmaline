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
#include <bit>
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
        } else if (indices.size() >= 256 && indices.size() >= rows_.size() / 8) {
            // Dense moves can invalidate most of a flight at once. Its dirty
            // mask already encodes the exact sorted runs. Never upload clean
            // gaps, and keep the complete journal until every write succeeds.
            const uint32_t bit = uint32_t(1) << flight;
            size_t i = 0;
            while (i < rows_.size()) {
                if (!(pendingMasks_[i] & bit)) {
                    ++i;
                    continue;
                }
                const size_t first = i++;
                while (i < rows_.size() && (pendingMasks_[i] & bit))
                    ++i;
                if (!write(first, Data() + first, i - first))
                    return false;
            }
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

// A leaf rebuild can return and request thousands of variable-sized ranges
// in the same frame. Keep a bit per reusable slot and a tree of run lengths
// so a first-fit search visits one path, even when no range fits. Unused
// capacity and slots retired on generation wrap never have their bit set.
class FreeRanges {
    static constexpr uint32_t Bits = 64;
    struct Runs {
        uint32_t prefix{}, suffix{}, longest{};
        bool operator==(const Runs&) const = default;
    };
    std::vector<uint64_t> words_;
    std::vector<Runs> tree_;
    // Contiguous rows are often retired one at a time. Accumulate their
    // bits in the last word and update its ancestors once, before the
    // first allocation that can observe the change.
    size_t pending_ = SIZE_MAX;

    void FlushPending() {
        if (pending_ != SIZE_MAX) {
            Update(pending_);
            pending_ = SIZE_MAX;
        }
    }

    static Runs Join(Runs a, Runs b, uint32_t width) {
        return {a.prefix == width ? width + b.prefix : a.prefix,
                b.suffix == width ? width + a.suffix : b.suffix,
                std::max({a.longest, b.longest, a.suffix + b.prefix})};
    }

    static Runs Describe(uint64_t bits) {
        const auto prefix = uint32_t(std::countr_one(bits));
        const auto suffix = uint32_t(std::countl_one(bits));
        uint32_t longest = std::max(prefix, suffix);
        while (bits) {
            bits >>= std::countr_zero(bits);
            const auto run = uint32_t(std::countr_one(bits));
            longest = std::max(longest, run);
            if (run == Bits)
                break;
            bits >>= run;
        }
        return {prefix, suffix, longest};
    }

    void Update(size_t word) {
        size_t node = words_.size() + word;
        auto next = Describe(words_[word]);
        uint32_t width = Bits;
        while (tree_[node] != next) {
            tree_[node] = next;
            if (node == 1)
                break;
            node /= 2;
            next = Join(tree_[2 * node], tree_[2 * node + 1], width);
            width *= 2;
        }
    }

    void Grow(size_t size) {
        const auto n = std::bit_ceil(size);
        words_.resize(n);
        tree_.assign(2 * n, {});
        pending_ = SIZE_MAX; // Rebuilding from words includes pending releases.
        for (size_t i = 0; i < n; ++i)
            tree_[n + i] = Describe(words_[i]);
        uint32_t width = Bits;
        for (size_t level = n / 2; level; level /= 2, width *= 2)
            for (size_t node = level; node < level * 2; ++node)
                tree_[node] = Join(tree_[node * 2], tree_[node * 2 + 1], width);
    }

    uint32_t Find(uint32_t count) const {
        size_t node = 1;
        for (size_t half = words_.size() / 2; half; half /= 2) {
            node *= 2;
            const auto& left = tree_[node];
            if (left.longest >= count)
                continue;
            if (left.suffix + tree_[node + 1].prefix >= count)
                return uint32_t(((node + 1) * half - words_.size()) * Bits) - left.suffix;
            ++node;
        }
        const auto word = node - words_.size();
        auto bits = words_[word];
        uint32_t first = uint32_t(word * Bits);
        while (bits) {
            const auto gap = std::countr_zero(bits);
            bits >>= gap;
            first += gap;
            const auto run = uint32_t(std::countr_one(bits));
            if (run >= count)
                return first;
            bits >>= run;
            first += run;
        }
        return InvalidIndex;
    }

  public:
    bool Active() const {
        return !words_.empty();
    }

    void Release(uint32_t slot) {
        const size_t word = slot / Bits;
        if (word >= words_.size())
            Grow(word + 1);
        if (pending_ != word) {
            FlushPending();
            pending_ = word;
        }
        words_[word] |= uint64_t(1) << (slot % Bits);
    }

    uint32_t Take(uint32_t count) {
        if (!Active())
            return InvalidIndex;
        FlushPending();
        if (tree_[1].longest < count)
            return InvalidIndex;
        const auto first = Find(count);
        assert(first != InvalidIndex);
        for (uint32_t slot = first; count;) {
            const auto offset = slot % Bits;
            const auto chunk = std::min(count, Bits - offset);
            const auto mask = UINT64_MAX >> (Bits - chunk);
            words_[slot / Bits] &= ~(mask << offset);
            Update(slot / Bits);
            slot += chunk;
            count -= chunk;
        }
        return first;
    }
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
        uint32_t slot = ranges_.Take(1);
        if (!free_.empty()) {
            slot = free_.back();
            free_.pop_back();
        }
        if (slot == InvalidIndex) {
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
        // Ordinary single-slot tables keep the inexpensive free stack.
        // On the first range reuse attempt, switch to lowest-slot first
        // fit for both APIs so they cannot issue the same slot twice.
        if (free_.size() >= count) {
            for (auto slot : free_)
                ranges_.Release(slot);
            std::vector<uint32_t>().swap(free_);
        }
        uint32_t first = ranges_.Take(static_cast<uint32_t>(count));
        if (first == InvalidIndex) {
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
            if (ranges_.Active())
                ranges_.Release(id.slot);
            else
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
    detail::FreeRanges ranges_;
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
