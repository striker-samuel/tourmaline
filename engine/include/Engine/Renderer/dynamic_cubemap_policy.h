// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace smvk::dynamic_cubemap {

// CPU-only policy; no device or ray-query dependency.
enum class Quality { Low, Medium, High, Ultra };

struct Settings {
    bool enabled = false;
    uint32_t resolution = 128;
    uint32_t maxProbes = 16;
    uint32_t facesPerFrame = 6;
    uint32_t filterSamples = 32;
    uint32_t lodBias = 2;
    float captureDistance = 64.0f;
    float historyWeight = 0.8f;
    float bounceDamping = 0.85f;

    static Settings Preset(Quality quality) {
        Settings s;
        switch (quality) {
        case Quality::Low:
            s.resolution = 64; s.maxProbes = 8; s.facesPerFrame = 2;
            s.filterSamples = 16; s.lodBias = 3; s.captureDistance = 32;
            break;
        case Quality::Medium: break;
        case Quality::High:
            s.resolution = 256; s.maxProbes = 32; s.facesPerFrame = 12;
            s.filterSamples = 64; s.lodBias = 1; s.captureDistance = 128;
            break;
        case Quality::Ultra:
            s.resolution = 512; s.maxProbes = 48; s.facesPerFrame = 12;
            s.filterSamples = 128; s.lodBias = 1; s.captureDistance = 256;
            break;
        }
        return s;
    }

    bool Valid() const {
        return resolution >= 32 && resolution <= 512 &&
               (resolution & (resolution - 1)) == 0 &&
               maxProbes > 0 && maxProbes <= 96 &&
               facesPerFrame > 0 && facesPerFrame <= 24 &&
               filterSamples > 0 && filterSamples <= 128 && lodBias <= 16 &&
               std::isfinite(captureDistance) && captureDistance > 0 &&
               std::isfinite(historyWeight) && historyWeight >= 0 && historyWeight < 1 &&
               std::isfinite(bounceDamping) && bounceDamping >= 0 && bounceDamping < 1;
    }
};

// Two complete RGBA16F radiance histories, full mip chains. Excludes
// capture/depth scratch, diffuse irradiance and visibility resources.
inline uint64_t RadianceHistoryBytes(const Settings& s) {
    if (!s.Valid()) return 0;
    uint64_t texels = 0;
    for (uint32_t n = s.resolution; n; n >>= 1)
        texels += uint64_t(n) * n;
    return texels * 6 * 8 * 2 * s.maxProbes;
}

struct Face {
    uint32_t probe, layer;
};
struct Batch {
    uint64_t revision = 0;
    uint64_t serial = 0;
    uint32_t first = 0, count = 0;
    uint32_t readSlot = 0, writeSlot = 1;
    bool historyValid = false;
    Face At(uint32_t i) const {
        const uint32_t index = first + i;
        return {index / 6, index % 6};
    }
};

// One immutable read epoch and one write epoch. A complete sweep over
// ALL probes must finish before publication: no half-cube or mixed-epoch
// feedback. The owner must call Complete only after the batch's GPU work
// (including final filtering) succeeds, and retire all in-flight GPU
// readers before reusing their physical slot. Reset invalidates tickets;
// it does NOT synchronize or clear GPU resources by itself.
class Sweep {
public:
    bool Reset(const Settings& s, uint32_t residentProbes) {
        ++revision_;
        active_ = {};
        cursor_ = 0;
        readSlot_ = 0;
        valid_ = false;
        total_ = 0;
        budget_ = 0;
        if (!s.Valid() || residentProbes > s.maxProbes) return false;
        if (s.enabled) {
            total_ = residentProbes * 6;
            budget_ = s.facesPerFrame;
        }
        return true;
    }

    Batch Acquire() {
        if (active_.count || !total_) return {};
        active_ = {revision_, ++serial_, cursor_,
                   std::min(budget_, total_ - cursor_), readSlot_, readSlot_ ^ 1u, valid_};
        return active_;
    }

    // Failure retries the same faces, never publishes partial results.
    // Return true only when a new full history becomes available.
    bool Complete(const Batch& ticket, bool success) {
        if (!active_.count || ticket.revision != active_.revision ||
            ticket.serial != active_.serial) return false;
        const uint32_t count = active_.count;
        active_ = {};
        if (!success) return false;
        cursor_ += count;
        if (cursor_ != total_) return false;
        cursor_ = 0;
        readSlot_ ^= 1u;
        valid_ = true;
        return true;
    }

    uint32_t ReadSlot() const { return readSlot_; }
    bool HistoryValid() const { return valid_; }

private:
    uint64_t revision_ = 0, serial_ = 0;
    uint32_t total_ = 0, budget_ = 0, cursor_ = 0, readSlot_ = 0;
    bool valid_ = false;
    Batch active_{};
};

// Scalar reference for the Lambertian feedback kernel. Irradiance is E,
// direct and emissive are outgoing radiance (never exposed/tonemapped).
inline float Feedback(float direct, float emissive, float irradiance,
                      float albedo, float metallic, float damping) {
    constexpr float invPi = 0.3183098861837907f;
    return direct + emissive + std::clamp(albedo, 0.0f, 1.0f) *
           (1.0f - std::clamp(metallic, 0.0f, 1.0f)) *
           std::max(irradiance, 0.0f) * invPi * damping;
}

inline float Accumulate(float old, float fresh, float historyWeight, bool valid) {
    return valid ? old * historyWeight + fresh * (1.0f - historyWeight) : fresh;
}

// Push layout shared by accumulation and filtering. For accumulation,
// source is the fresh raster cube (base mip), history is the read epoch;
// for filtering source is the accumulated base and history is unused.
// Destination is a separate storage view: no read/write image alias.
struct alignas(16) Push {
    uint32_t source, history, destination, sampler;
    uint32_t size, firstFace, faceCount, historyValid;
    float historyWeight, roughness;
    uint32_t samples, diffuse;
};
static_assert(sizeof(Push) == 48);

} // namespace smvk::dynamic_cubemap
