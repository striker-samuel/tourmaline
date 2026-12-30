// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Compiled independently in each language.
#pragma once
#include <tour_play_v1.h>

static const size_t play_layout[] = {sizeof(tour_node_v1),
                                     offsetof(tour_node_v1, id),
                                     offsetof(tour_node_v1, parent_id),
                                     offsetof(tour_node_v1, local),
                                     sizeof(tour_host_v1),
                                     offsetof(tour_host_v1, version),
                                     offsetof(tour_host_v1, size),
                                     offsetof(tour_host_v1, user),
                                     offsetof(tour_host_v1, node_count),
                                     offsetof(tour_host_v1, node_at),
                                     offsetof(tour_host_v1, asset_at),
                                     offsetof(tour_host_v1, log_utf8),
                                     sizeof(tour_play_context_v1),
                                     offsetof(tour_play_context_v1, version),
                                     offsetof(tour_play_context_v1, size),
                                     offsetof(tour_play_context_v1, mode),
                                     offsetof(tour_play_context_v1, reserved),
                                     offsetof(tour_play_context_v1, host),
                                     offsetof(tour_play_context_v1, world),
                                     offsetof(tour_play_context_v1, scene),
                                     offsetof(tour_play_context_v1, world_revision),
                                     offsetof(tour_play_context_v1, instance_id),
                                     offsetof(tour_play_context_v1, replay_data),
                                     offsetof(tour_play_context_v1, replay_size),
                                     sizeof(tour_play_session_v1),
                                     offsetof(tour_play_session_v1, version),
                                     offsetof(tour_play_session_v1, size),
                                     offsetof(tour_play_session_v1, game_state),
                                     offsetof(tour_play_session_v1, tick),
                                     offsetof(tour_play_session_v1, stop)};
