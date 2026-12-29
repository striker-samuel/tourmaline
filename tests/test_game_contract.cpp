// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "GameBindings.h"
#include "GameContract.h"
#include <cassert>
#include <cmath>

namespace {
struct Trace {
    uint32_t packed = 0;
    int writes = 0;
    int storms = 0;
    bool audio = false;
};
void TOUR_GAME_CALL Material(void* host, uint32_t packed) {
    auto& t = *static_cast<Trace*>(host);
    t.packed = packed;
    ++t.writes;
}
int32_t TOUR_GAME_CALL Storm(void* host, float seconds) {
    auto& t = *static_cast<Trace*>(host);
    assert(seconds == 2.f);
    ++t.storms;
    return t.audio ? 1 : 0;
}

void CheckPlayback(bool audio) {
    game::State state{};
    Trace trace{};
    trace.audio = audio;
    const game::Services services{&trace, Material, Storm};
    app::StaticGame code;
    std::string error;
    assert(code.Preflight(game::contract, error));
    code.Start(&state, &services);
    float elapsed = 0;
    // Freeze the original sample's two pulse functions and 10 s cue boundary.
    for (int i = 0; i < 1200; ++i) {
        const float delta = i % 2 == 0 ? 1.f / 32.f : 1.f / 64.f;
        elapsed += delta;
        code.Update(delta);
        auto quant = [](float x) {
            return x <= 0.f ? 0u : (x >= 1.f ? 255u : uint32_t(x * 255.f));
        };
        const auto damage = quant(.5f + .5f * std::sin(elapsed * 1.7f));
        const auto wet = quant(.5f + .5f * std::sin(elapsed * .6f + 2.1f));
        assert(trace.writes == i + 1 && trace.packed == (damage | (wet << 8)));
        assert(trace.storms == (elapsed >= 10.f ? 1 : 0));
        assert(state.pulse_seconds == elapsed && state.audio_seconds == elapsed);
    }
    assert(state.storm_requested == (audio ? 1u : 2u));
    code.Stop();
}
} // namespace

int main() {
    TourGameApiV1 table{};
    table.contract.reserved = 73;
    assert(tour_game_query_v1(TOUR_GAME_ABI + 1, sizeof(table), &table) == 0);
    assert(tour_game_query_v1(TOUR_GAME_ABI, sizeof(table) - 1, &table) == 0);
    assert(tour_game_query_v1(TOUR_GAME_ABI, sizeof(table), nullptr) == 0);
    assert(table.contract.reserved == 73);
    auto stale = game::contract;
    ++stale.contract_id;
    std::string error;
    assert(!app::QueryGame(tour_game_query_v1, stale, table, error));
    assert(table.contract.reserved == 73 && error.find("contract_id") != std::string::npos);
    CheckPlayback(true);
    CheckPlayback(false);
}
