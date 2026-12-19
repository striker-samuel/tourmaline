// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace smvk {

// Vulkan does not expose its internal TLAS node quality. Bound the amount
// of observed motion between fresh builds; no authored mobility flag.
using TlasGeometryIdentity = std::array<uint64_t, 12>;
using TlasTransform = std::array<float, 12>;

struct TlasLayout {
    // Unique BLAS in first-use order and the BLAS slot for each instance.
    // Identity: surface/opacity key, live allocation tokens, device addresses.
    // Zero allocation tokens mean identity is unknown.
    std::vector<TlasGeometryIdentity> geometry;
    std::vector<uint32_t> blasForInstance;
    std::vector<TlasTransform> transforms;
    // In instance order. A changed hit table requires publication even if
    // the acceleration structures themselves remain compatible.
    std::vector<std::array<float, 8>> hitMaterials;
    uint64_t textureRevision = 0;
    bool hasMasked = false;
};

enum class TlasMaintenanceReason {
    Initial,
    Invalidated,
    LayoutChanged,
    TextureChanged,
    Rebalance,
    Refit
};

inline const char* TlasMaintenanceReasonName(TlasMaintenanceReason reason) {
    switch (reason) {
    case TlasMaintenanceReason::Initial:
        return "initial";
    case TlasMaintenanceReason::Invalidated:
        return "invalidated";
    case TlasMaintenanceReason::LayoutChanged:
        return "layout";
    case TlasMaintenanceReason::TextureChanged:
        return "texture";
    case TlasMaintenanceReason::Rebalance:
        return "rebalance";
    case TlasMaintenanceReason::Refit:
        return "refit";
    }
    return "unknown";
}

struct TlasMaintenanceDecision {
    TlasMaintenanceReason reason = TlasMaintenanceReason::Initial;
    uint64_t moved = 0;
    bool Refit() const {
        return reason == TlasMaintenanceReason::Refit;
    }
    bool CanReuseStorage(const TlasLayout& previous, const TlasLayout& next) const {
        return (Refit() || reason == TlasMaintenanceReason::Rebalance) &&
               previous.hitMaterials == next.hitMaterials;
    }
};

struct TlasMaintenanceState {
    static constexpr uint32_t kMaxMotionRefits = 32;
    static constexpr uint64_t kMaxPopulationSweeps = 8;
    uint32_t motionRefits = 0;
    uint64_t movedSinceBuild = 0;

    TlasMaintenanceDecision Plan(const TlasLayout& previous,
                                 const TlasLayout& next,
                                 bool ready,
                                 bool allowRefit) const {
        if (!ready)
            return {TlasMaintenanceReason::Initial};
        if (!allowRefit)
            return {TlasMaintenanceReason::Invalidated};
        if (previous.geometry != next.geometry ||
            previous.blasForInstance != next.blasForInstance ||
            previous.transforms.size() != next.transforms.size() ||
            next.transforms.size() != next.blasForInstance.size() ||
            previous.hasMasked != next.hasMasked || next.transforms.empty())
            return {TlasMaintenanceReason::LayoutChanged};
        for (const auto& g : next.geometry)
            if (!g[8] || !g[9])
                return {TlasMaintenanceReason::LayoutChanged};
        for (uint32_t slot : next.blasForInstance)
            if (slot >= next.geometry.size())
                return {TlasMaintenanceReason::LayoutChanged};
        if (next.hasMasked && previous.textureRevision != next.textureRevision)
            return {TlasMaintenanceReason::TextureChanged};

        uint64_t moved = 0;
        for (std::size_t i = 0; i < next.transforms.size(); ++i)
            if (previous.transforms[i] != next.transforms[i])
                ++moved;
        const uint64_t population = next.transforms.size();
        // UPDATE preserves tree topology. Moving many instances exhausts
        // the budget faster; one mover cannot refit forever either.
        if (moved && (motionRefits >= kMaxMotionRefits ||
                      movedSinceBuild + moved > population * kMaxPopulationSweeps))
            return {TlasMaintenanceReason::Rebalance, moved};
        return {TlasMaintenanceReason::Refit, moved};
    }

    // Only commit after a successful GPU operation.
    void Commit(TlasMaintenanceDecision decision) {
        if (!decision.Refit()) {
            *this = {};
        } else if (decision.moved) {
            ++motionRefits;
            movedSinceBuild += decision.moved;
        }
    }
};

} // namespace smvk
