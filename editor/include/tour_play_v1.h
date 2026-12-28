// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Candidate static Play interface. Use the same target ABI and packing as
// the host. Include from C11 or C++20. No runtime or engine dependencies.
// The editor owns requests and query data. Copy anything needed after entry.
// The game owns its state and joins its workers in stop. Never throw across
// this boundary. See docs/editor_game_entry.md for the lifecycle.
#ifndef TOUR_PLAY_V1_H
#define TOUR_PLAY_V1_H
#include <stddef.h>
#include <stdint.h>
#if defined(_WIN32)
#define TOUR_CALL __cdecl
#else
#define TOUR_CALL
#endif
#ifdef __cplusplus
extern "C" {
#endif

#define TOUR_PLAY_ABI_V1 1u
#define TOUR_PLAY 1u
#define TOUR_REPLAY 2u
#define TOUR_OK 0
#define TOUR_UNSUPPORTED 1
#define TOUR_BAD_REQUEST 2
#define TOUR_GAME_ERROR 3
#define TOUR_FINISHED 4

typedef struct tour_world_view tour_world_view;
typedef struct tour_scene_view tour_scene_view;

// IDs are local to the selected instance view. Parent zero denotes a
// root in world space. Other transforms are parent-local and column-major.
typedef struct tour_node_v1 {
    uint64_t id, parent_id;
    double local[16];
} tour_node_v1;

// Editor thread only. node_count and node_at are required and valid only
// during entry. asset_at is optional, indexed by node ID then asset ordinal.
// FINISHED ends iteration. UNSUPPORTED means no catalog mapping is available.
// The optional length-delimited UTF-8 logger stays valid through stop.
typedef struct tour_host_v1 {
    uint32_t version, size;
    void* user;
    int32_t(TOUR_CALL* node_count)(void*, const tour_scene_view*, uint64_t*);
    int32_t(TOUR_CALL* node_at)(void*, const tour_scene_view*, uint64_t, tour_node_v1*);
    int32_t(TOUR_CALL* asset_at)(void*, const tour_scene_view*, uint64_t, uint64_t, uint64_t*);
    void(TOUR_CALL* log_utf8)(void*, const char*, uint64_t);
} tour_host_v1;

typedef struct tour_play_context_v1 {
    uint32_t version, size, mode, reserved;
    const tour_host_v1* host;
    const tour_world_view* world;
    const tour_scene_view* scene;
    uint64_t world_revision, instance_id;
    const uint8_t* replay_data;
    uint64_t replay_size;
} tour_play_context_v1;

// Return OK with all slots empty for entry-only sessions. A state pointer
// requires stop. Tick receives elapsed seconds and may return FINISHED.
// On rejection, clean up locally. No output callbacks will be invoked.
typedef struct tour_play_session_v1 {
    uint32_t version, size;
    void* game_state;
    int32_t(TOUR_CALL* tick)(void*, double);
    void(TOUR_CALL* stop)(void*);
} tour_play_session_v1;

// Keep these v1 field boundaries even if a future header appends new slots.
// Larger buffers may contain private tails. Only touch recognized fields.
#define TOUR_PLAY_PREFIX_V1(type, last) (offsetof(type, last) + sizeof(((type*)0)->last))
#define TOUR_HOST_SIZE_V1 TOUR_PLAY_PREFIX_V1(tour_host_v1, log_utf8)
#define TOUR_CONTEXT_SIZE_V1 TOUR_PLAY_PREFIX_V1(tour_play_context_v1, replay_size)
#define TOUR_SESSION_SIZE_V1 TOUR_PLAY_PREFIX_V1(tour_play_session_v1, stop)

static inline int tour_play_valid_v1(const tour_play_context_v1* in,
                                     const tour_play_session_v1* out) {
    if (!in || !out || in->version != TOUR_PLAY_ABI_V1 || in->size < TOUR_CONTEXT_SIZE_V1 ||
        out->version != TOUR_PLAY_ABI_V1 || out->size < TOUR_SESSION_SIZE_V1)
        return 0;
    const tour_host_v1* host = in->host;
    if (in->reserved || !in->world || !in->scene || !in->instance_id || !host ||
        host->version != TOUR_PLAY_ABI_V1 || host->size < TOUR_HOST_SIZE_V1 || !host->node_count ||
        !host->node_at)
        return 0;
    if (in->mode == TOUR_PLAY)
        return !in->replay_data && !in->replay_size;
    return in->mode == TOUR_REPLAY && in->replay_data && in->replay_size;
}

int32_t TOUR_CALL tourmaline_play_v1(const tour_play_context_v1* request,
                                     tour_play_session_v1* out);
#ifdef __cplusplus
}
#endif
#endif
