// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "GameContract.h"
#include <cmath>

namespace {
void TOUR_GAME_CALL Start(void*, const void*) {}
void TOUR_GAME_CALL Stop(void*, const void*) {}

uint32_t Quantize(float value) {
    if (!(value > 0.f))
        return 0u;
    return value >= 1.f ? 255u : uint32_t(value * 255.f);
}

void TOUR_GAME_CALL Update(void* memory, const void* bindings, float dt) {
    auto& state = *static_cast<game::State*>(memory);
    const auto& services = *static_cast<const game::Services*>(bindings);
    state.pulse_seconds += dt;
    const float damage = 0.5f + 0.5f * std::sin(state.pulse_seconds * 1.7f);
    const float wet = 0.5f + 0.5f * std::sin(state.pulse_seconds * 0.6f + 2.1f);
    services.set_material_data(services.host, Quantize(damage) | (Quantize(wet) << 8));

    state.audio_seconds += dt;
    if (state.storm_requested == 0 && state.audio_seconds >= 10.f) {
        // A missing audio graph is an optional deployment, not a per-tick retry.
        state.storm_requested = services.request_storm(services.host, 2.f) ? 1u : 2u;
    }
}
} // namespace

extern "C" TOUR_GAME_EXPORT int32_t TOUR_GAME_CALL tour_game_query_v1(uint32_t abi,
                                                                      uint32_t capacity,
                                                                      TourGameApiV1* out) {
    if (!out || abi != TOUR_GAME_ABI || capacity < sizeof(*out))
        return 0;
    *out = {game::contract, Start, Update, Stop};
    return 1;
}
