// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Unrelated C++20 consumer of the C contract. It owns a private pose list.
#include <memory>
#include <tour_play_v1.h>
#include <vector>

namespace {
struct State {
    std::vector<tour_node_v1> pose;
};
void TOUR_CALL Stop(void* state) {
    delete static_cast<State*>(state);
}
} // namespace

extern "C" int32_t TOUR_CALL PlayCpp(const tour_play_context_v1* in, tour_play_session_v1* out) {
    if (!tour_play_valid_v1(in, out))
        return TOUR_BAD_REQUEST;
    if (in->mode == TOUR_REPLAY)
        return TOUR_UNSUPPORTED;
    try {
        auto state = std::make_unique<State>();
        const auto* host = in->host;
        uint64_t count = 0;
        if (host->node_count(host->user, in->scene, &count) != TOUR_OK ||
            count > state->pose.max_size())
            return TOUR_GAME_ERROR;
        state->pose.resize(static_cast<size_t>(count));
        for (size_t i = 0; i < state->pose.size(); ++i)
            if (host->node_at(host->user, in->scene, i, &state->pose[i]) != TOUR_OK)
                return TOUR_GAME_ERROR;
        out->game_state = state.release();
        out->stop = Stop;
        return TOUR_OK;
    } catch (...) {
        return TOUR_GAME_ERROR;
    }
}
