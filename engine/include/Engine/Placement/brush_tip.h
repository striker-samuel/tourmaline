// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>

namespace tour::brush {

// A snapshot, shared across dabs and their undo records. No file or GPU
// dependency during terrain replay, including on another machine.
struct Alpha {
    static constexpr int side = 64;
    std::array<uint8_t, side * side> pixels{};

    float sample(float x, float z) const {
        const float u = std::clamp(x * .5f + .5f, 0.f, 1.f) * (side - 1);
        const float v = std::clamp(z * .5f + .5f, 0.f, 1.f) * (side - 1);
        const int i = std::min(int(u), side - 2), j = std::min(int(v), side - 2);
        const auto row = [&](int y) {
            return std::lerp(float(pixels[y * side + i]), float(pixels[y * side + i + 1]), u - i);
        };
        return std::lerp(row(j), row(j + 1), v - j) / 255.f;
    }

    // World textures repeat across dabs and tile seams. Address texel
    // centres and wrap all four taps, also for negative coordinates.
    float repeat(float u, float v) const {
        const float x = (u - std::floor(u)) * side - .5f;
        const float y = (v - std::floor(v)) * side - .5f;
        const int i = int(std::floor(x)), j = int(std::floor(y));
        const auto row = [&](int r) {
            const auto* p = pixels.data() + ((r + side) % side) * side;
            return std::lerp(float(p[(i + side) % side]), float(p[(i + 1) % side]), x - i);
        };
        return std::lerp(row(j), row(j + 1), y - j) / 255.f;
    }
};

// Serialized ordinals. Profile controls the radial force, stencil clips
// in the rotating brush frame and texture modulates in world XZ.
enum class Profile : uint8_t { Smooth, Bell, Plateau, Crease, Linear };
enum class Stencil : uint8_t { None, Square, Chisel };

struct Tip {
    std::shared_ptr<const Alpha> alpha;
    float angle = 0; // degrees from world +X towards +Z
    int teeth = 5;
    float width = .55f; // fraction of one tooth pitch
    bool invert = false;
    bool follow = true;
    Profile profile = Profile::Smooth;
    float focus = 0; // -1 concentrates the force, +1 spreads it
    Stencil stencil = Stencil::None;
    std::shared_ptr<const Alpha> texture;
    float textureMeters = 64, textureMix = .5f;
    // Optional height band relative to the surface under a sculpt dab.
    float depth = 0, imbed = 0; // half-width and downward offset, metres

    bool operator==(const Tip&) const = default;
    bool valid() const {
        return angle >= -360 && angle <= 360 && teeth >= 2 && teeth <= 24 && width >= .05f &&
               width <= 1 && profile <= Profile::Linear && stencil <= Stencil::Chisel &&
               focus >= -.95f && focus <= .95f && textureMeters >= .1f && textureMeters <= 40000 &&
               textureMix >= 0 && textureMix <= 1 && depth >= 0 && depth <= 4096 &&
               imbed >= -4096 && imbed <= 4096 && !(alpha && stencil != Stencil::None);
    }
    // Rotating a circular dab has no visual effect. Keep long scatter
    // strokes compact by omitting the angle on otherwise plain tips.
    bool patterned() const {
        return alpha || texture || stencil != Stencil::None || profile != Profile::Smooth ||
               focus != 0 || depth != 0;
    }
    Tip oriented(float dx, float dz) const {
        Tip tip = *this;
        if (follow && (dx != 0 || dz != 0))
            tip.angle = std::remainder(angle + std::atan2(dz, dx) * 57.29577951f, 360.f);
        return tip;
    }
};

// Construct once per dab. Local X runs along the stroke and local Z
// crosses the teeth. Only additive sculpt operations can apply signed force.
struct TipSampler {
    const Tip& tip;
    float c, s;
    explicit TipSampler(const Tip& t)
        : tip(t), c(std::cos(t.angle * .01745329252f)), s(std::sin(t.angle * .01745329252f)) {}
    static float smooth(float t) {
        t = std::clamp(t, 0.f, 1.f);
        return t * t * (3.f - 2.f * t);
    }
    float falloff(float distance, bool signedForce = false) const {
        if (distance >= 1)
            return 0;
        float d = std::max(distance, 0.f);
        if (tip.focus != 0)
            d = d * (1 - tip.focus) / (1 + tip.focus * (1 - 2 * d));
        const float t = 1 - d;
        switch (tip.profile) {
        case Profile::Bell: {
            const float a = 1 - d * d;
            return a * a * a;
        }
        case Profile::Plateau:
            return smooth(t / .46f);
        case Profile::Crease: {
            // A narrow cut displaces material to a pair of softer banks.
            // Never subtract coverage or run a smoothing kernel backwards.
            const float q = std::max(0.f, 1 - d / .52f);
            const float bank = signedForce ? .21f * smooth(1 - std::abs(d - .58f) / .42f) : 0;
            return q * q - bank;
        }
        case Profile::Linear:
            return t;
        default:
            return smooth(t);
        }
    }
    float depthMask(float relativeHeight) const {
        if (tip.depth <= 0)
            return 1;
        return smooth((1 - std::abs(relativeHeight + tip.imbed) / tip.depth) * 4);
    }
    float textureMask(float worldX, float worldZ) const {
        if (!tip.texture || tip.textureMix == 0)
            return 1;
        const float grey =
            tip.texture->repeat(worldX / tip.textureMeters, worldZ / tip.textureMeters);
        return std::lerp(1.f, grey, tip.textureMix);
    }
    float weight(float dx, float dz, bool rake = false) const {
        if (!rake && !tip.alpha && tip.stencil == Stencil::None)
            return 1;
        const float x = dx * c + dz * s, z = dz * c - dx * s;
        float w = 1;
        if (tip.alpha)
            w = tip.alpha->sample(x, z);
        else if (tip.stencil != Stencil::None) {
            const float extent = tip.stencil == Stencil::Chisel ? .31f : .76f;
            w = smooth((.8f - std::abs(x)) / .14f) * smooth((extent - std::abs(z)) / .12f);
        }
        if (tip.invert && (tip.alpha || tip.stencil != Stencil::None))
            w = 1 - w;
        if (rake) {
            const float pitch = (z + 1) * .5f * tip.teeth;
            const float d = std::abs(pitch - std::floor(pitch) - .5f) * 2;
            const float t = std::clamp(1 - d / tip.width, 0.f, 1.f);
            w *= t * t * (3 - 2 * t);
        }
        return w;
    }
    float influence(float distance,
                    float dx,
                    float dz,
                    float worldX,
                    float worldZ,
                    bool rake = false,
                    bool signedForce = false) const {
        const float force = falloff(distance, signedForce);
        if (force == 0)
            return 0;
        return force * weight(dx, dz, rake) * textureMask(worldX, worldZ);
    }
};

} // namespace tour::brush
