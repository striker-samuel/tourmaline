// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// Sole binary boundary for trusted synchronous gameplay. The host owns the
// state and services. Borrow them only for this call. No exceptions, retained
// callbacks, worker threads, destructors at unload or ownership across the ABI.
#include <stdint.h>

#if defined(_WIN32)
#define TOUR_GAME_CALL __cdecl
#else
#define TOUR_GAME_CALL
#endif
#if defined(TOUR_GAME_MODULE_EXPORT) && defined(_WIN32)
#define TOUR_GAME_EXPORT __declspec(dllexport)
#elif defined(TOUR_GAME_MODULE_EXPORT)
#define TOUR_GAME_EXPORT __attribute__((visibility("default")))
#else
#define TOUR_GAME_EXPORT
#endif

#ifdef __cplusplus
extern "C" {
#endif

enum { TOUR_GAME_ABI = 1 };

typedef struct TourGameContractV1 {
    uint32_t abi;
    uint32_t table_bytes;
    uint32_t services_version;
    uint32_t services_bytes;
    uint32_t state_version;
    uint32_t state_bytes;
    uint32_t state_alignment;
    uint32_t reserved;
    uint64_t project_id;
    uint64_t contract_id;
} TourGameContractV1;

typedef struct TourGameApiV1 {
    TourGameContractV1 contract;
    void(TOUR_GAME_CALL* start)(void* state, const void* services);
    void(TOUR_GAME_CALL* update)(void* state, const void* services, float dt);
    void(TOUR_GAME_CALL* stop)(void* state, const void* services);
} TourGameApiV1;

typedef int32_t(TOUR_GAME_CALL* TourGameQueryV1)(uint32_t abi,
                                                 uint32_t capacity,
                                                 TourGameApiV1* out);
// On failure the query leaves the output untouched. It has no access to the game.
TOUR_GAME_EXPORT int32_t TOUR_GAME_CALL tour_game_query_v1(uint32_t abi,
                                                           uint32_t capacity,
                                                           TourGameApiV1* out);

#ifdef __cplusplus
}
static_assert(sizeof(TourGameContractV1) == 48);
static_assert(sizeof(TourGameApiV1) == 48 + 3 * sizeof(void*));
#endif
