// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_play_v1.h"
#include <fstream>
#include <utility>

// Non-dereferenceable identities in the public C API.
struct tour_world_view {};
struct tour_scene_view {};

namespace editor {
namespace {
using Clock = std::chrono::steady_clock;
double Elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

bool Valid(const PlayRequest& request) {
    return request.target.document && request.target.instance &&
           ((request.mode == TOUR_PLAY && request.recording.empty()) ||
            (request.mode == TOUR_REPLAY && !request.recording.empty() &&
             request.recording.size() <= PlayQueue::maxBytes));
}

std::string Failure(int32_t result) {
    switch (result) {
    case TOUR_UNSUPPORTED:
        return "Unsupported by this game";
    case TOUR_BAD_REQUEST:
        return "Game rejected the request or recording";
    case TOUR_GAME_ERROR:
        return "Game reported an error";
    default:
        return "Invalid game response " + std::to_string(result);
    }
}
} // namespace

bool PlayQueue::Start(PlayRequest request, const GameSessionRunner& runner, bool restart) {
    if (pending || stop || !Valid(request))
        return false;
    if (restart) {
        if (!runner.Active() || request.mode != TOUR_PLAY)
            return false;
        stop = true;
    } else if (runner.Busy()) {
        return false;
    }
    pending = std::move(request);
    return true;
}

bool PlayQueue::Replay(PlayTarget target,
                       const std::filesystem::path& path,
                       const GameSessionRunner& runner,
                       std::string& error) {
    error.clear();
    if (pending || stop || runner.Busy()) {
        error = "Stop the current game before replaying a recording";
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        error = "Select a recording file";
        return false;
    }
    const auto bytes = std::filesystem::file_size(path, ec);
    if (ec || !bytes || bytes > maxBytes) {
        error = "Recording must contain 1 byte to 64 MiB";
        return false;
    }
    std::ifstream input(path, std::ios::binary);
    PlayRequest request{target, TOUR_REPLAY, std::vector<uint8_t>(size_t(bytes))};
    if (!input.read(reinterpret_cast<char*>(request.recording.data()), std::streamsize(bytes)) ||
        input.peek() != std::char_traits<char>::eof() || input.bad()) {
        error = "Recording changed or could not be read";
        return false;
    }
    if (Start(std::move(request), runner))
        return true;
    error = "No valid scene selected";
    return false;
}

void PlayQueue::Stop() {
    pending.reset();
    stop = true;
}

std::optional<PlayRequest> PlayQueue::Take(GameSessionRunner& runner,
                                           uint64_t generation,
                                           std::string& error) {
    error.clear();
    auto request = std::exchange(pending, std::nullopt);
    if (std::exchange(stop, false))
        runner.Stop();
    if (request && request->target.document != generation) {
        error = "Play canceled because the document changed";
        return {};
    }
    return request;
}

PlayBridge::PlayBridge()
    : host_{TOUR_PLAY_ABI_V1, sizeof(host_), this, Count, Node, Asset, Log},
      thread_(std::this_thread::get_id()) {}

const PlayView* PlayBridge::Resolve(const tour_scene_view* token) const {
    // Check thread identity first. Workers never touch entry-scoped state.
    if (std::this_thread::get_id() != thread_ || !token || token != token_)
        return nullptr;
    return view_;
}

int32_t TOUR_CALL PlayBridge::Count(void* user, const tour_scene_view* token, uint64_t* out) {
    if (!user || !out)
        return TOUR_BAD_REQUEST;
    const auto* view = static_cast<PlayBridge*>(user)->Resolve(token);
    if (!view)
        return TOUR_BAD_REQUEST;
    *out = view->count;
    return TOUR_OK;
}

int32_t TOUR_CALL PlayBridge::Node(void* user,
                                   const tour_scene_view* token,
                                   uint64_t i,
                                   tour_node_v1* out) {
    if (!user || !out)
        return TOUR_BAD_REQUEST;
    const auto* view = static_cast<PlayBridge*>(user)->Resolve(token);
    if (!view || i >= view->count)
        return TOUR_BAD_REQUEST;
    try {
        tour_node_v1 value{};
        if (!view->node(i, value) || value.id != i + 1 || value.parent_id >= value.id)
            return TOUR_GAME_ERROR;
        *out = value;
        return TOUR_OK;
    } catch (...) {
        return TOUR_GAME_ERROR;
    }
}

int32_t TOUR_CALL PlayBridge::Asset(void* user,
                                    const tour_scene_view* token,
                                    uint64_t node,
                                    uint64_t i,
                                    uint64_t* out) {
    if (!user || !out)
        return TOUR_BAD_REQUEST;
    const auto* view = static_cast<PlayBridge*>(user)->Resolve(token);
    if (!view || !node || node > view->count)
        return TOUR_BAD_REQUEST;
    if (!view->asset)
        return TOUR_UNSUPPORTED;
    try {
        uint64_t value = 0;
        const auto result = view->asset(node - 1, i, value);
        if (result != TOUR_OK)
            return result;
        if (!value)
            return TOUR_UNSUPPORTED;
        *out = value;
        return TOUR_OK;
    } catch (...) {
        return TOUR_GAME_ERROR;
    }
}

void TOUR_CALL PlayBridge::Log(void* user, const char* text, uint64_t length) {
    if (!user || !text || length > 65536)
        return;
    const auto& bridge = *static_cast<PlayBridge*>(user);
    if (std::this_thread::get_id() != bridge.thread_ || !bridge.live_ || !bridge.logger)
        return;
    try {
        bridge.logger(std::string_view(text, size_t(length)));
    } catch (...) {
        // Never propagate an editor exception into the game.
    }
}

void PlayBridge::Finish(tour_play_session_v1 session) {
    try {
        if (session.stop)
            session.stop(session.game_state);
        if (status == "Playing" || status == "Replaying")
            status = "Stopped";
    } catch (...) {
        disabled_ = true;
        status = "Game stop threw an exception. Integration disabled";
    }
    live_ = false;
}

bool PlayBridge::Start(CPlayEntry game,
                       const PlayRequest& request,
                       uint64_t revision,
                       const PlayView& view,
                       GameSessionRunner& runner) {
    if (std::this_thread::get_id() != thread_ || !game || !Valid(request) || !view.node ||
        disabled_ || live_ || runner.Busy())
        return false;
    return runner.StartWith([&]() -> std::optional<GameSession> {
        tour_world_view world;
        tour_scene_view scene;
        tour_play_context_v1 context{TOUR_PLAY_ABI_V1,
                                     sizeof(context),
                                     request.mode,
                                     0,
                                     &host_,
                                     &world,
                                     &scene,
                                     revision,
                                     request.target.instance,
                                     request.recording.empty() ? nullptr : request.recording.data(),
                                     request.recording.size()};
        tour_play_session_v1 out{TOUR_PLAY_ABI_V1, sizeof(out), nullptr, nullptr, nullptr};
        metrics.nodes = view.count;
        metrics.recordingBytes = request.recording.size();
        metrics.firstTickMs = 0;
        metrics.ticked = false;
        live_ = true;
        view_ = &view;
        token_ = &scene;
        int32_t result = TOUR_GAME_ERROR;
        const auto start = Clock::now();
        try {
            result = game(&context, &out);
        } catch (...) {
            disabled_ = true;
        }
        metrics.entryMs = Elapsed(start);
        view_ = nullptr;
        token_ = nullptr;
        if (result != TOUR_OK) {
            live_ = false;
            status =
                disabled_ ? "Game entry threw an exception. Integration disabled" : Failure(result);
            return {};
        }
        if (out.version != TOUR_PLAY_ABI_V1 || out.size < TOUR_SESSION_SIZE_V1 ||
            (out.game_state && !out.stop)) {
            disabled_ = true;
            live_ = false;
            status = "Invalid game session. Integration disabled";
            return {};
        }
        status = request.mode == TOUR_REPLAY ? "Replaying" : "Playing";
        GameSession session;
        try {
            session.onStop = [this, out] { Finish(out); };
            if (out.tick)
                session.onUpdate = [this, out, &runner](float dt) {
                    const auto first = metrics.ticked ? Clock::time_point{} : Clock::now();
                    int32_t code = TOUR_GAME_ERROR;
                    try {
                        code = out.tick(out.game_state, dt);
                    } catch (...) {
                        disabled_ = true;
                    }
                    if (!metrics.ticked) {
                        metrics.firstTickMs = Elapsed(first);
                        metrics.ticked = true;
                    }
                    if (code != TOUR_OK) {
                        status = disabled_ ? "Game tick threw an exception. Integration disabled"
                                 : code == TOUR_FINISHED ? "Finished"
                                                         : Failure(code);
                        runner.Stop();
                    }
                };
        } catch (...) {
            Finish(out);
            throw;
        }
        return session;
    });
}
} // namespace editor
