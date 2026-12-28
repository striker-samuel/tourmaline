// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_play_v1.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <stdexcept>

// CHECK must evaluate its operand in optimized builds (unlike assert).
#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            std::fprintf(stderr, "CHECK failed: %s at line %d\n", #expr, __LINE__);                \
            std::abort();                                                                          \
        }                                                                                          \
    } while (false)

namespace {
using namespace editor;
struct Events {
    std::string order;
    GameSessionRunner runner;
    const tour_host_v1* host{};
    const tour_scene_view* token{};
    int32_t response{}, tick{};
    bool invalid = false, finishInEntry = false, finishInTick = false, worker = false;
    bool entryOnly = false;
    uint64_t expectedRevision = 3;
    std::atomic<bool> workerGone{false};
    std::jthread thread;
};

int32_t TOUR_CALL Tick(void* ptr, double dt) {
    auto& e = *static_cast<Events*>(ptr);
    CHECK(dt > 0);
    uint64_t count = 111;
    CHECK(e.host->node_count(e.host->user, e.token, &count) == TOUR_BAD_REQUEST && count == 111);
    e.order += "T";
    if (e.finishInTick) {
        e.runner.Stop();
        e.runner.Tick(1);
        CHECK(e.runner.Active());
        e.order += "t";
    }
    return e.tick;
}

void TOUR_CALL Stop(void* ptr) {
    auto& e = *static_cast<Events*>(ptr);
    CHECK(!e.runner.Active() && !e.runner.Start({}));
    if (e.thread.joinable()) {
        e.thread.request_stop();
        e.thread.join();
        CHECK(e.workerGone);
    }
    e.order += "S";
    e.host->log_utf8(e.host->user, "a\0b", 3);
    e.runner.Stop();
}

Events* events;
int32_t TOUR_CALL Start(const tour_play_context_v1* ctx, tour_play_session_v1* out) {
    CHECK(tour_play_valid_v1(ctx, out));
    auto& e = *events;
    CHECK(!e.runner.Start({}) && !out->tick && !out->stop && !out->game_state);
    e.order += "E";
    CHECK(ctx->instance_id == 3 && ctx->world_revision == e.expectedRevision);
    const auto& api = *ctx->host;
    e.host = &api;
    e.token = ctx->scene;
    uint64_t count = 0;
    CHECK(api.node_count(api.user, ctx->scene, &count) == TOUR_OK && count == 1);
    CHECK(api.node_count(api.user, nullptr, &count) == TOUR_BAD_REQUEST && count == 1);
    tour_node_v1 node{};
    CHECK(api.node_at(api.user, ctx->scene, 0, &node) == TOUR_OK && node.id == 1);
    CHECK(api.node_at(api.user, ctx->scene, 1, &node) == TOUR_BAD_REQUEST && node.id == 1);
    CHECK(api.asset_at(api.user, ctx->scene, 1, 0, &count) == TOUR_OK && count == 42);
    CHECK(api.asset_at(api.user, ctx->scene, 1, 1, &count) == TOUR_FINISHED && count == 42);
    CHECK(api.asset_at(api.user, ctx->scene, 2, 0, &count) == TOUR_BAD_REQUEST && count == 42);
    if (ctx->mode == TOUR_REPLAY) {
        CHECK(ctx->replay_size == 3 && ctx->replay_data[0] == 3 && !ctx->replay_data[1] &&
              ctx->replay_data[2] == 255);
        e.order += "R";
    }
    if (e.finishInEntry) {
        e.runner.Stop();
        e.order += "e";
    }
    if (!e.entryOnly) {
        out->game_state = &e;
        out->tick = e.worker ? nullptr : Tick;
        out->stop = Stop;
    }
    if (e.invalid)
        out->size = 8;
    if (e.worker) {
        // A game-owned worker never needs host access. Verify that even
        // an attempted call during entry cannot inspect the scene.
        std::thread bad([&] {
            uint64_t n = 111;
            CHECK(api.node_count(api.user, ctx->scene, &n) == TOUR_BAD_REQUEST && n == 111);
        });
        bad.join();
        e.thread = std::jthread([&](std::stop_token stop) {
            while (!stop.stop_requested())
                std::this_thread::yield();
            e.workerGone = true;
        });
    }
    return e.response;
}

void TestBoundary() {
    PlayBridge bridge;
    Events e;
    events = &e;
    bridge.logger = [&](std::string_view text) {
        CHECK(text == std::string_view("a\0b", 3));
        e.order += "L";
    };
    PlayQueue q;
    const PlayTarget target{22, 3};
    auto& r = e.runner;
    const PlayRequest start{target};
    const PlayView view{1,
                        [](uint64_t, tour_node_v1& n) {
                            n.id = 1;
                            return true;
                        },
                        [](uint64_t, uint64_t i, uint64_t& id) {
                            id = 42;
                            return i ? TOUR_FINISHED : TOUR_OK;
                        }};
    std::string reason;
    CHECK(!q.Start({target, 98}, r) && !q.Start({target, TOUR_REPLAY}, r));
    CHECK(!q.Start({target, TOUR_PLAY, {1}}, r));
    CHECK(q.Start(start, r) && !q.Start(start, r));
    q.Stop();
    CHECK(!q.Take(r, 22, reason) && e.order.empty());
    CHECK(q.Start(start, r));
    CHECK(!q.Take(r, 23, reason) && !reason.empty() && e.order.empty());

    const auto file = std::filesystem::temp_directory_path() /
                      ("tour-play-" +
                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    CHECK(!q.Replay(target, file, r, reason));
    std::ofstream(file, std::ios::binary).close();
    CHECK(!q.Replay(target, file, r, reason));
    std::filesystem::resize_file(file, PlayQueue::maxBytes + 1);
    CHECK(!q.Replay(target, file, r, reason));
    std::ofstream(file, std::ios::binary).write("\x03\0\xff", 3);
    CHECK(q.Replay(target, file, r, reason));
    std::filesystem::remove(file);
    auto replay = q.Take(r, 22, reason);
    CHECK(replay && bridge.Start(Start, *replay, 3, view, r));
    CHECK(bridge.metrics.recordingBytes == 3 && !q.Start(start, r));
    CHECK(q.Start(start, r, true));
    auto restart = q.Take(r, 22, reason);
    CHECK(e.order == "ERSL" && restart && restart->recording.empty());
    e.tick = TOUR_FINISHED;
    CHECK(bridge.Start(Start, *restart, 3, view, r));
    r.Tick(1);
    r.Tick(1);
    r.Stop();
    CHECK(!r.Active() && e.order == "ERSLETSL" && bridge.status == "Finished" &&
          bridge.metrics.ticked);

    for (auto status : {TOUR_UNSUPPORTED, TOUR_GAME_ERROR, TOUR_BAD_REQUEST, TOUR_FINISHED}) {
        e.order.clear();
        e.response = status;
        CHECK(!bridge.Start(Start, *replay, 3, view, r));
        r.Stop();
        CHECK(e.order == "ER" && !r.Active());
    }
    e.response = TOUR_OK;
    e.order.clear();
    e.finishInEntry = true;
    CHECK(!bridge.Start(Start, start, 3, view, r) && e.order == "EeSL");
    e.finishInEntry = false;
    e.finishInTick = true;
    e.tick = TOUR_OK;
    e.order.clear();
    CHECK(bridge.Start(Start, start, 3, view, r));
    r.Tick(.1f);
    CHECK(e.order == "ETtSL" && !r.Active());
    e.finishInTick = false;
    e.entryOnly = true;
    e.order.clear();
    CHECK(bridge.Start(Start, start, 3, view, r));
    r.Tick(1);
    r.Stop();
    CHECK(e.order == "E" && !r.Active());
    e.entryOnly = false;
    e.worker = true;
    e.order.clear();
    CHECK(bridge.Start(Start, start, 3, view, r));
    r.Tick(1);
    r.Stop();
    CHECK(e.order == "ESL" && e.workerGone);
    e.worker = false;
    e.invalid = true;
    e.order.clear();
    CHECK(!bridge.Start(Start, start, 3, view, r) && bridge.Disabled());
    CHECK(!bridge.Start(Start, start, 3, view, r) && e.order == "E");
    events = nullptr;
}
} // namespace

int main() {
    TestBoundary();
    editor::GameSessionRunner runner;
    int updates = 0, stops = 0;
    float total = 0.0f;
    runner.Stop();
    runner.Tick(1.0f);
    CHECK(!runner.Active());
    auto state = std::make_shared<int>(42);
    CHECK(runner.Start({.onUpdate =
                            [&, state](float dt) {
                                ++updates;
                                total += dt;
                                CHECK(*state == 42);
                            },
                        .onStop =
                            [&, state] {
                                ++stops;
                                CHECK(*state == 42);
                            }}));
    CHECK(!runner.Start({})); // cannot replace a running game
    runner.Tick(0.25f);
    runner.Tick(0.75f);
    CHECK(updates == 2 && total == 1.0f);
    runner.Stop();
    runner.Stop();
    runner.Tick(1.0f);
    CHECK(stops == 1 && updates == 2 && !runner.Active());
    CHECK(runner.Start({})); // entry-only game without callbacks
    runner.Stop();
    return 0;
}
