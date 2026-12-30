// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include "GameModule.h"
#include <cstddef>
#include <type_traits>

// Keep this header self-contained. Changes here, including reordered fields,
// change the build contract. Bump versions on semantic changes such as units.
namespace game {
struct State {
    float pulse_seconds;
    float audio_seconds;
    uint32_t storm_requested;
};

struct Services {
    void* host;
    void(TOUR_GAME_CALL* set_material_data)(void*, uint32_t);
    int32_t(TOUR_GAME_CALL* request_storm)(void*, float);
};

static_assert(std::is_standard_layout_v<State> && std::is_trivially_copyable_v<State>);
static_assert(sizeof(State) == 12 && alignof(State) == 4 && offsetof(State, pulse_seconds) == 0 &&
              offsetof(State, audio_seconds) == 4 && offsetof(State, storm_requested) == 8);
static_assert(std::is_standard_layout_v<Services> && std::is_trivially_copyable_v<Services>);
static_assert(sizeof(Services) == 3 * sizeof(void*) && alignof(Services) == alignof(void*) &&
              offsetof(Services, host) == 0 &&
              offsetof(Services, set_material_data) == sizeof(void*) &&
              offsetof(Services, request_storm) == 2 * sizeof(void*));

// This is the sample's persistent project identity. The executable verifies
// it against the generated catalog without putting catalog code in GameCode.
inline constexpr TourGameContractV1 contract{TOUR_GAME_ABI,
                                             sizeof(TourGameApiV1),
                                             1,
                                             sizeof(Services),
                                             1,
                                             sizeof(State),
                                             alignof(State),
                                             0,
                                             0xa100902eULL,
                                             GAME_CONTRACT_ID};
} // namespace game
