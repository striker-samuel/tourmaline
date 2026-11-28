// SPDX-License-Identifier: MIT
#pragma once

// Global admission, budget and publication for representation work (RFC phase
// 3/4, "global scheduling and budget contract" + "immutable publication").
// A provider adapter submits a request (key + desired revision + priority +
// deadline + estimated cost + dependencies); the arbiter dedupes compatible
// demand, gates on published dependencies, grants under a hard byte budget and
// an estimated time budget, and records fence-safe publication/retirement.
//
// Lean: header-only, CPU-only, runs when demand exists (not per hot frame).
// Hard byte capacity is real; costMs is an ESTIMATE (a time budget, not a
// guaranteed GPU ceiling). No allocation, IO or GPU dispatch happens here.

#include <algorithm>
#include <cstdint>
#include <map>
#include <vector>

#include <Engine/WorldPartition/RepresentationWorkLedger.h>

namespace engine::worldpartition {

// A provider's request to build/publish a representation unit.
struct ProviderRequest {
    RepresentationResourceKey key;
    uint64_t revision = 0;                               // desired input revision
    uint32_t priority = 0;                               // higher = more urgent
    uint64_t deadlineFrame = 0;                          // 0 = none
    uint64_t bytes = 0;                                  // estimated resident bytes
    uint64_t costMs = 0;                                 // estimated GPU/CPU ms
    std::vector<RepresentationResourceKey> dependencies; // must be published first
};

class RepresentationArbiter {
  public:
    explicit RepresentationArbiter(uint64_t capacityBytes) : capacity_(capacityBytes) {}
    RepresentationArbiter(const RepresentationArbiter&) = delete;
    RepresentationArbiter& operator=(const RepresentationArbiter&) = delete;

    // Submit or update a request. Merges compatible demand (same key); stale
    // (lower-revision) submissions are ignored. A request with missing
    // dependencies or over the hard byte budget is retained but not granted
    // until the constraint clears. Returns false for an invalid key.
    bool Submit(const ProviderRequest& request) {
        if (!Valid(request.key))
            return false;
        auto [it, inserted] = entries_.try_emplace(request.key);
        Entry& e = it->second;
        if (!inserted && request.revision < e.revision)
            return true; // stale demand
        e.revision = request.revision;
        e.priority = request.priority;
        e.deadlineFrame = request.deadlineFrame;
        e.bytes = request.bytes;
        e.costMs = request.costMs;
        e.dependencies = request.dependencies;
        e.pending = true;
        if (inserted)
            e.age = nextAge_++;
        return true;
    }

    // Grant admitted, dependency-ready, budget-fitting work, priority + age
    // ordered. Marks the granted keys in-flight and reserves their bytes.
    // `budgetMs` is a per-frame estimated time budget (0 = no time cap).
    std::vector<RepresentationResourceKey> Grant(uint64_t budgetMs, uint64_t frame) {
        struct Candidate {
            const RepresentationResourceKey* key;
            uint32_t priority;
            uint64_t age;
        };
        std::vector<Candidate> candidates;
        for (const auto& [key, e] : entries_) {
            if (!e.pending || e.inFlight || e.published || frame < e.retryAfter)
                continue;
            bool depsReady = true;
            for (const auto& d : e.dependencies) {
                const auto dit = entries_.find(d);
                if (dit == entries_.end() || !dit->second.published) {
                    depsReady = false;
                    break;
                }
            }
            if (depsReady)
                candidates.push_back({&key, e.priority, e.age});
        }
        std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
            if (a.priority != b.priority)
                return a.priority > b.priority;
            return a.age < b.age;
        });

        std::vector<RepresentationResourceKey> granted;
        uint64_t grantedMs = 0;
        for (const auto& c : candidates) {
            Entry& e = entries_.find(*c.key)->second;
            if (reserved_ + e.bytes > capacity_)
                continue; // hard byte budget exhausted
            if (budgetMs > 0 && grantedMs + e.costMs > budgetMs)
                continue; // estimated time budget exhausted
            grantedMs += e.costMs;
            reserved_ += e.bytes;
            e.inFlight = true;
            granted.push_back(*c.key);
        }
        return granted;
    }

    // Publish an in-flight grant: commit its reservation and mark it ready for
    // consumers. Returns false when not in-flight.
    bool Publish(const RepresentationResourceKey& key) {
        const auto it = entries_.find(key);
        if (it == entries_.end() || !it->second.inFlight)
            return false;
        it->second.inFlight = false;
        it->second.published = true;
        it->second.pending = false;
        return true;
    }

    // Retire a published unit: release its reservation. Returns false when it
    // was not published.
    bool Retire(const RepresentationResourceKey& key) {
        const auto it = entries_.find(key);
        if (it == entries_.end() || !it->second.published)
            return false;
        reserved_ -= it->second.bytes;
        it->second.published = false;
        return true;
    }

    // Fail an in-flight grant: release its provisional reservation and set a
    // retry cooldown.
    bool Fail(const RepresentationResourceKey& key, uint64_t frame, uint64_t retryDelayFrames) {
        const auto it = entries_.find(key);
        if (it == entries_.end() || !it->second.inFlight)
            return false;
        reserved_ -= it->second.bytes;
        it->second.inFlight = false;
        it->second.retryAfter = frame + retryDelayFrames;
        return true;
    }

    bool Published(const RepresentationResourceKey& key) const {
        const auto it = entries_.find(key);
        return it != entries_.end() && it->second.published;
    }
    uint64_t ReservedBytes() const {
        return reserved_;
    }
    uint64_t CapacityBytes() const {
        return capacity_;
    }
    size_t PendingCount() const {
        size_t n = 0;
        for (const auto& [key, e] : entries_)
            if (e.pending && !e.published)
                ++n;
        return n;
    }

  private:
    struct Entry {
        uint64_t revision = 0;
        uint32_t priority = 0;
        uint64_t deadlineFrame = 0;
        uint64_t bytes = 0;
        uint64_t costMs = 0;
        std::vector<RepresentationResourceKey> dependencies;
        bool pending = false;
        bool inFlight = false;
        bool published = false;
        uint64_t retryAfter = 0;
        uint64_t age = 0;
    };
    uint64_t capacity_ = 0;
    uint64_t reserved_ = 0;
    uint64_t nextAge_ = 0;
    std::map<RepresentationResourceKey, Entry> entries_;
};

} // namespace engine::worldpartition
