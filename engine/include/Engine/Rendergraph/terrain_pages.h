// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace tour {

// A terrain page is already a verified pak record. The loader owns its
// backing image and uses uncached reads so decompressing one page cannot
// silently pin it in the reader as well. In-use leases survive eviction.
class TerrainTileCache {
  public:
    using Bytes = std::vector<uint8_t>;
    using Lease = std::shared_ptr<const Bytes>;
    using Loader = std::function<Bytes(size_t)>;

    TerrainTileCache(size_t count, size_t tileBytes, size_t budget, Loader loader)
        : count_(count), bytes_(tileBytes), loader_(std::move(loader)) {
        if (!count || !tileBytes || tileBytes > budget)
            throw std::invalid_argument("terrain page exceeds cache budget");
        entries_.resize(std::min(count, budget / tileBytes));
    }

    bool Matches(size_t count, size_t bytes) const {
        return count == count_ && bytes == bytes_;
    }
    // Distinguish immutable sources even if a later cache reuses this address.
    uint64_t Identity() const {
        return id_;
    }
    size_t Capacity() const {
        return entries_.size();
    }

    Lease Read(size_t page) const {
        if (page >= count_)
            throw std::out_of_range("terrain tile index");
        std::unique_lock lock(mutex_);
        if (auto lease = Hit(page))
            return lease;
        // Never block a placement query behind a different page's decode.
        lock.unlock();
        auto data = std::make_shared<const Bytes>(loader_(page));
        if (data->size() != bytes_)
            throw std::runtime_error("invalid terrain page length");
        lock.lock();
        if (auto lease = Hit(page))
            return lease;
        auto& dst =
            *std::min_element(entries_.begin(), entries_.end(), [](const Entry& a, const Entry& b) {
                return a.access < b.access;
            });
        dst = {page, ++clock_, data};
        return data;
    }

    // One lease per sampling lane and thread, consumed immediately by
    // the texel read. Do not retain the reference across another fetch.
    template <unsigned Lane> const Bytes& Sample(size_t page) const {
        struct Cursor {
            uint64_t owner = 0;
            size_t page = 0;
            Lease lease;
        };
        thread_local Cursor cursor;
        if (cursor.owner != id_ || cursor.page != page)
            cursor = {id_, page, Read(page)};
        return *cursor.lease;
    }

  private:
    struct Entry {
        size_t page = 0;
        uint64_t access = 0;
        Lease lease;
    };
    Lease Hit(size_t page) const {
        for (auto& e : entries_)
            if (e.lease && e.page == page) {
                e.access = ++clock_;
                return e.lease;
            }
        return {};
    }
    inline static std::atomic<uint64_t> nextId_{1};
    const uint64_t id_ = nextId_.fetch_add(1, std::memory_order_relaxed);
    const size_t count_, bytes_;
    Loader loader_;
    mutable std::mutex mutex_;
    mutable uint64_t clock_ = 0;
    mutable std::vector<Entry> entries_;
};
} // namespace tour
