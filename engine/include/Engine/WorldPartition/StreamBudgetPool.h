// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Shared admission accounting for streaming IO and GPU memory. This is a
// resource reservation ledger, not a replacement for the Vulkan allocators.
// All mutations occur at the WorldPartition frame/publication boundary.
//
// LIFECYCLE (the review's Reserved -> Loading -> Ready -> Resident -> Retiring
// -> Freed, collapsed to the observable states that change accounting):
//
//   Reserve      -> Loading   (IO in flight; gpuBytes reserved prospectively)
//   CompleteIo   -> Ready     (IO done; the allocation is now resident)
//   Retire       -> Retiring  (LOGICALLY retired; the GPU fence is pending,
//                              so the allocation STILL consumes memory)
//   Free         -> (erased)  (PHYSICALLY reclaimed after the fence; only this
//                              returns the gpuBytes credit)
//   Release      -> (erased)  (abort: failed load / cancel / teleport — no
//                              GPU resource was ever published, so the credit
//                              returns immediately)
//
// Only Free (physical completion) returns a retired allocation's credits; a
// Retiring entry still blocks admission, because it still occupies memory.
// Priority-ordered admission (the cross-provider arbiter): a Reserve whose
// costs cannot fit displaces the LOWEST-priority displaceable reservation
// (in-flight Loading or resident Ready work) to admit higher-urgency work
// regardless of provider registration order; the displaced key is reported
// to the EvictionSink so the owning subsystem cancels/retires that work.
#include <Engine/WorldPartition/WorldPartition.h>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <tuple>

namespace engine::worldpartition {

struct StreamBudgetLimits {
    uint64_t maxInFlightIoBytes = UINT64_MAX;
    uint64_t maxResidentGpuBytes = UINT64_MAX;
    uint64_t maxInFlightRequests = UINT64_MAX;
};

struct StreamBudgetKey {
    WorldId world = 0;
    StreamLayer layer = StreamLayer::WorldField;
    WorldCellKey cell{};
    WorldSubcellKey subcell{};
    uint64_t pathBits = 0;
    bool operator<(const StreamBudgetKey& b) const {
        return std::tie(world, layer, cell.x, cell.z, subcell.x, subcell.z, pathBits) <
               std::tie(b.world, b.layer, b.cell.x, b.cell.z, b.subcell.x, b.subcell.z, b.pathBits);
    }
    bool operator==(const StreamBudgetKey& b) const {
        return !(*this < b) && !(b < *this);
    }
};

class StreamBudgetPool {
  public:
    enum class ReservationState : uint8_t {
        Loading = 0,  // reserved, IO in flight
        Ready = 1,    // IO complete, GPU-resident
        Retiring = 2, // logically retired, GPU fence pending, memory still held
    };

    // Notified when Reserve displaces a lower-priority in-flight reservation
    // to admit higher-urgency work. The owning subsystem must cancel that
    // load (WorldPartition routes the key to the owning provider).
    using EvictionSink = std::function<void(StreamBudgetKey key, float displacedPriority)>;
    void SetEvictionSink(EvictionSink sink) {
        evictionSink_ = std::move(sink);
    }

    // Do not discard live resource accounting when limits are changed.
    void SetLimits(StreamBudgetLimits limits) {
        limits_ = limits;
    }
    StreamBudgetLimits Limits() const {
        return limits_;
    }

    bool Reserve(StreamBudgetKey key, uint64_t ioBytes, uint64_t gpuBytes) {
        return Reserve(key, ioBytes, gpuBytes, 0.0f);
    }
    // Reserve with an urgency priority (higher wins). When the request cannot
    // fit, displaces the lowest-priority in-flight reservation (notifying the
    // sink) until it fits, or fails when no strictly-lower-priority in-flight
    // reservation remains. Priority 0 (the default) never displaces.
    bool Reserve(StreamBudgetKey key, uint64_t ioBytes, uint64_t gpuBytes, float priority) {
        if (entries_.count(key))
            return false;
        // Never pretend that a byte ceiling is enforceable with unknown costs.
        if ((limits_.maxInFlightIoBytes != UINT64_MAX && !ioBytes) ||
            (limits_.maxResidentGpuBytes != UINT64_MAX && !gpuBytes))
            return false;
        while (!Fits(inFlightIoBytes_, ioBytes, limits_.maxInFlightIoBytes) ||
               !Fits(residentGpuBytes_, gpuBytes, limits_.maxResidentGpuBytes) ||
               !Fits(inFlightRequests_, 1, limits_.maxInFlightRequests)) {
            auto lowest = entries_.end();
            for (auto it = entries_.begin(); it != entries_.end(); ++it) {
                // Displace in-flight (Loading) and resident (Ready) work of a
                // strictly lower priority; never a Retiring entry — its memory
                // is still physically allocated (fence pending) and cannot be
                // reclaimed early, so it must keep blocking admission.
                if (it->second.state == ReservationState::Retiring)
                    continue;
                if (lowest == entries_.end() || it->second.priority < lowest->second.priority)
                    lowest = it;
            }
            if (lowest == entries_.end() || !(lowest->second.priority < priority))
                return false; // nothing lower-priority to displace
            const StreamBudgetKey displacedKey = lowest->first;
            const float displacedPriority = lowest->second.priority;
            Release(displacedKey); // return the displaced credits immediately
            if (evictionSink_)
                evictionSink_(displacedKey, displacedPriority);
        }
        entries_.emplace(key, Entry{ioBytes, gpuBytes, priority, ReservationState::Loading});
        inFlightIoBytes_ += ioBytes;
        residentGpuBytes_ += gpuBytes; // reserve prospective VRAM before IO
        ++inFlightRequests_;
        return true;
    }

    // Loading -> Ready. A completed IO no longer consumes an in-flight IO
    // slot, but its prospective GPU allocation remains reserved.
    bool CompleteIo(StreamBudgetKey key) {
        auto it = entries_.find(key);
        if (it == entries_.end() || it->second.state != ReservationState::Loading)
            return false;
        it->second.state = ReservationState::Ready;
        inFlightIoBytes_ -= it->second.ioBytes;
        --inFlightRequests_;
        return true;
    }

    // Ready -> Retiring. Logical retirement: the GPU fence is still pending,
    // so the gpuBytes credit is NOT returned here (the allocation still
    // consumes memory and blocks admission until Free).
    bool Retire(StreamBudgetKey key) {
        auto it = entries_.find(key);
        if (it == entries_.end() || it->second.state != ReservationState::Ready)
            return false;
        it->second.state = ReservationState::Retiring;
        retiringGpuBytes_ += it->second.gpuBytes;
        ++retiringCount_;
        return true;
    }

    // Retiring -> freed. Physical reclamation after the GPU fence: only this
    // returns the retired allocation's gpuBytes credit.
    bool Free(StreamBudgetKey key) {
        auto it = entries_.find(key);
        if (it == entries_.end() || it->second.state != ReservationState::Retiring)
            return false;
        retiringGpuBytes_ -= it->second.gpuBytes;
        --retiringCount_;
        residentGpuBytes_ -= it->second.gpuBytes;
        entries_.erase(it);
        return true;
    }

    // Immediate full release (abort): failed load, cancellation, or teleport
    // where no GPU resource was ever published. Returns both credits at once.
    bool Release(StreamBudgetKey key) {
        const auto it = entries_.find(key);
        if (it == entries_.end())
            return false;
        if (it->second.state == ReservationState::Loading) {
            inFlightIoBytes_ -= it->second.ioBytes;
            --inFlightRequests_;
        } else if (it->second.state == ReservationState::Retiring) {
            retiringGpuBytes_ -= it->second.gpuBytes;
            --retiringCount_;
        }
        residentGpuBytes_ -= it->second.gpuBytes;
        entries_.erase(it);
        return true;
    }

    bool Contains(StreamBudgetKey key) const {
        return entries_.count(key) != 0;
    }
    ReservationState StateOf(StreamBudgetKey key) const {
        const auto it = entries_.find(key);
        return it == entries_.end() ? ReservationState::Loading : it->second.state;
    }
    float PriorityOf(StreamBudgetKey key) const {
        const auto it = entries_.find(key);
        return it == entries_.end() ? 0.0f : it->second.priority;
    }
    uint64_t InFlightIoBytes() const {
        return inFlightIoBytes_;
    }
    // Total reserved GPU bytes (Loading + Ready + Retiring): the admission
    // number. A Retiring entry still counts — it still occupies memory.
    uint64_t ReservedGpuBytes() const {
        return residentGpuBytes_;
    }
    // The Retiring subset: logically retired, fence pending, not yet freed.
    uint64_t RetiringGpuBytes() const {
        return retiringGpuBytes_;
    }
    uint64_t InFlightRequests() const {
        return inFlightRequests_;
    }
    size_t ReservationCount() const {
        return entries_.size();
    }
    size_t RetiringCount() const {
        return retiringCount_;
    }

  private:
    static bool Fits(uint64_t used, uint64_t amount, uint64_t maximum) {
        return amount <= maximum && used <= maximum - amount;
    }
    struct Entry {
        uint64_t ioBytes;
        uint64_t gpuBytes;
        float priority;
        ReservationState state;
    };
    StreamBudgetLimits limits_{};
    EvictionSink evictionSink_;
    std::map<StreamBudgetKey, Entry> entries_;
    uint64_t inFlightIoBytes_ = 0;
    uint64_t residentGpuBytes_ = 0;
    uint64_t retiringGpuBytes_ = 0;
    uint64_t inFlightRequests_ = 0;
    size_t retiringCount_ = 0;
};

} // namespace engine::worldpartition
