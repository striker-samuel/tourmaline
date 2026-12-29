// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Intentionally C: the host and a compiled C module must share this ABI.
#if GAME_FIXTURE != 2
#define TOUR_GAME_MODULE_EXPORT
#endif
#include "GameModule.h"

#if GAME_FIXTURE == 2
#if defined(_WIN32)
__declspec(dllexport)
#else
__attribute__((visibility("default")))
#endif
int missing_query(void) {
    return 1;
}
#else

#include "game_module_fixture.h"
static void TOUR_GAME_CALL Start(void* state, const void* services) {
    (void)services;
    ++((FixtureState*)state)->starts;
}
static void TOUR_GAME_CALL Update(void* state, const void* bindings, float dt) {
    FixtureState* s = (FixtureState*)state;
    const FixtureServices* services = (const FixtureServices*)bindings;
    ++s->ticks;
    s->total += (uint32_t)dt * (GAME_FIXTURE == 1 ? 10u : 1u);
    services->visit(services->host, state);
}
static void TOUR_GAME_CALL Stop(void* state, const void* services) {
    (void)services;
    ++((FixtureState*)state)->stops;
}

TOUR_GAME_EXPORT int32_t TOUR_GAME_CALL tour_game_query_v1(uint32_t abi,
                                                           uint32_t capacity,
                                                           TourGameApiV1* out) {
    TourGameApiV1 api = {{TOUR_GAME_ABI,
                          sizeof(TourGameApiV1),
                          1,
                          sizeof(FixtureServices),
                          1,
                          sizeof(FixtureState),
                          4,
                          0,
                          0x1234,
                          0x5678},
                         Start,
                         Update,
                         Stop};
    if (abi != TOUR_GAME_ABI || capacity < sizeof(api) || !out)
        return 0;
#if GAME_FIXTURE == 3
    api.update = 0;
#elif GAME_FIXTURE == 4
    api.contract.table_bytes--;
#elif GAME_FIXTURE == 5
    api.contract.project_id++;
#elif GAME_FIXTURE == 6
    api.contract.state_alignment *= 2;
#elif GAME_FIXTURE == 7
    api.contract.contract_id++;
#elif GAME_FIXTURE == 8
    api.contract.reserved = 1;
#elif GAME_FIXTURE == 9
    api.contract.services_version++;
#elif GAME_FIXTURE == 10
    api.contract.state_bytes++;
#endif
    *out = api;
    return 1;
}
#endif
