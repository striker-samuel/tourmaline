// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include "GameModule.h"

typedef struct FixtureState {
    uint32_t starts, ticks, total, stops;
} FixtureState;
typedef struct FixtureServices {
    void* host;
    void(TOUR_GAME_CALL* visit)(void*, void*);
} FixtureServices;
