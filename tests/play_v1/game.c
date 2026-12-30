// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Minimal C11 consumer with no engine linkage. For this fixture only,
// a recording is "R", a zero byte and a one-byte instance number.
#include "layout.h"
#include <stdlib.h>
#include <tour_play_v1.h>

const size_t* PlayCLayout(size_t* bytes) {
    *bytes = sizeof(play_layout);
    return play_layout;
}

typedef struct {
    const tour_host_v1* host;
    uint64_t count;
    unsigned ticks;
} game;

static void TOUR_CALL destroy(void* opaque) {
    game* g = (game*)opaque;
    if (g->host->log_utf8)
        g->host->log_utf8(g->host->user, "C game stopped", 14);
    free(g);
}

static int32_t TOUR_CALL step(void* opaque, double dt) {
    game* g = (game*)opaque;
    if (dt < 0)
        return TOUR_GAME_ERROR;
    return ++g->ticks == 240 ? TOUR_FINISHED : TOUR_OK;
}

int32_t TOUR_CALL tourmaline_play_v1(const tour_play_context_v1* in, tour_play_session_v1* out) {
    if (!tour_play_valid_v1(in, out))
        return TOUR_BAD_REQUEST;
    if (in->mode == TOUR_REPLAY && (in->replay_size != 3 || in->replay_data[0] != 'R' ||
                                    in->replay_data[1] || in->replay_data[2] != in->instance_id))
        return TOUR_BAD_REQUEST;
    const tour_host_v1* host = in->host;
    uint64_t count = 0;
    if (host->node_count(host->user, in->scene, &count) != TOUR_OK)
        return TOUR_GAME_ERROR;
    if (count) {
        tour_node_v1 node;
        if (host->node_at(host->user, in->scene, 0, &node) != TOUR_OK || !node.id || node.parent_id)
            return TOUR_GAME_ERROR;
    }
    game* g = (game*)calloc(1, sizeof(*g));
    if (!g)
        return TOUR_GAME_ERROR;
    g->count = count;
    g->host = host;
    out->game_state = g;
    out->tick = step;
    out->stop = destroy;
    return TOUR_OK;
}
