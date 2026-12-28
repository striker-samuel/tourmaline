// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "play_v1/layout.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

extern "C" const size_t* PlayCLayout(size_t*);
extern "C" int32_t TOUR_CALL PlayCpp(const tour_play_context_v1*, tour_play_session_v1*);

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #x);                                   \
            std::abort();                                                                          \
        }                                                                                          \
    } while (false)

struct tour_scene_view {};
struct tour_world_view {};

namespace {
int32_t TOUR_CALL Count(void*, const tour_scene_view*, uint64_t* out) {
    *out = 2;
    return TOUR_OK;
}

int32_t TOUR_CALL Node(void*, const tour_scene_view*, uint64_t i, tour_node_v1* out) {
    if (i >= 2)
        return TOUR_FINISHED;
    *out = {i + 1, i, {}};
    return TOUR_OK;
}

constexpr uint64_t guard = 0x1122334455667788ULL;
template <class T> struct Extended {
    T value{TOUR_PLAY_ABI_V1, sizeof(Extended<T>)};
    uint64_t sentinel = guard;
};
} // namespace

int main() {
    size_t bytes = 0;
    const auto* c = PlayCLayout(&bytes);
    CHECK(bytes == sizeof(play_layout) && std::memcmp(play_layout, c, bytes) == 0);
    std::printf("C11 / C++20: %zu sizes and offsets match. Host %zu, context %zu, session %zu.\n",
                bytes / sizeof(size_t),
                sizeof(tour_host_v1),
                sizeof(tour_play_context_v1),
                sizeof(tour_play_session_v1));
    tour_scene_view scene;
    tour_world_view world;
    for (auto entry : {tourmaline_play_v1, PlayCpp}) {
        Extended<tour_host_v1> host;
        host.value.node_count = Count;
        host.value.node_at = Node;
        Extended<tour_play_context_v1> context;
        auto& in = context.value;
        in.world = &world;
        in.scene = &scene;
        in.instance_id = 1;
        in.host = &host.value;
        in.mode = TOUR_PLAY;
        Extended<tour_play_session_v1> session;
        auto& out = session.value;
        auto bad = [&] {
            CHECK(entry(&in, &out) == TOUR_BAD_REQUEST);
            CHECK(!out.tick && !out.stop && !out.game_state);
        };
        CHECK(entry(nullptr, &out) == TOUR_BAD_REQUEST && entry(&in, nullptr) == TOUR_BAD_REQUEST);
        for (auto* ver : {&in.version, &host.value.version, &out.version}) {
            *ver = 2;
            bad();
            *ver = 1;
        }
        in.size = TOUR_CONTEXT_SIZE_V1 - 1;
        bad();
        in.size = sizeof(context);
        out.size = TOUR_SESSION_SIZE_V1 - 1;
        bad();
        out.size = sizeof(session);
        host.value.size = TOUR_HOST_SIZE_V1 - 1;
        bad();
        host.value.size = sizeof(host);
        host.value.node_count = nullptr;
        bad();
        host.value.node_count = Count;
        host.value.node_at = nullptr;
        bad();
        host.value.node_at = Node;
        in.mode = TOUR_REPLAY;
        bad();
        const uint8_t bytes[] = {'R', 0, 1};
        in.replay_data = bytes;
        bad();
        in.replay_size = 3;
        in.mode = TOUR_PLAY;
        bad();
        in.mode = TOUR_REPLAY;
        CHECK(entry(&in, &out) == (entry == PlayCpp ? TOUR_UNSUPPORTED : TOUR_OK));
        if (out.stop)
            out.stop(out.game_state);
        session = {};
        in.replay_data = nullptr;
        in.replay_size = 0;
        in.mode = TOUR_PLAY;
        CHECK(entry(&in, &out) == TOUR_OK);
        CHECK(out.game_state && out.stop);
        if (out.tick)
            CHECK(out.tick(out.game_state, 0.01) == TOUR_OK);
        out.stop(out.game_state);
        CHECK(host.sentinel == guard && context.sentinel == guard && session.sentinel == guard);
    }
}
