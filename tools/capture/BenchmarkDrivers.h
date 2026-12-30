// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include "Host.h"
#include "ProbeSweep.h"
#include <Engine/App/world.h>
#include <cstdlib>

namespace app::capture {
inline constexpr const char* Pins[] = {"TOURMALINE_PROBE_SWEEP", "TOURMALINE_SSR_WAX"};

// Capture drivers are installed only by hosts that support offline tools.
inline void Configure(PakAppConfig& cfg) {
    if (const auto* plan = std::getenv("TOURMALINE_PROBE_SWEEP"); plan && *plan) {
        cfg.run.probeCapture = true;
        cfg.createDriver = [path = std::string(plan)](tour::WorldRenderer& renderer, auto) {
            return std::make_shared<ProbeSweep>(renderer, path);
        };
    }
    // Mirror stress test for opaque dielectric materials.
    if (const auto* wax = std::getenv("TOURMALINE_SSR_WAX"); wax && *wax && *wax != '0') {
        cfg.prepareWorld = [](tour::World& world, tour::WorldRenderer&) {
            uint32_t waxed = 0, total = 0;
            for (uint32_t mi = 0;; ++mi) {
                tour::Material* m = world.GetMaterial(mi);
                if (!m)
                    break;
                ++total;
                if (m->shadingModel != tour::ShadingModel::DefaultLit ||
                    m->alphaMode != tour::AlphaMode::Opaque)
                    continue;
                m->values.params.z = 0.04f; // roughness -> the clamp floor
                ++waxed;
            }
            std::cerr << "[Scene] SSR wax: " << waxed << "/" << total
                      << " opaque lit materials -> roughness 0.04 (mirror)\n";
        };
    }
}
} // namespace app::capture
