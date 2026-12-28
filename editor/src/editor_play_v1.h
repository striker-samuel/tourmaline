// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <TourmalineEditorEntry.h>
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <tour_play_v1.h>
#include <vector>

namespace editor {
using CPlayEntry = decltype(&tourmaline_play_v1);
using CppGameEntry = decltype(&TourmalineEditorEntry);

struct PlayTarget {
    uint64_t document{}, instance{}; // instance 1 = document, 2 + ordinal = reference
    uint32_t anchor = UINT32_MAX;    // detects ordinal reuse before a document reload
    bool operator==(const PlayTarget&) const = default;
};

struct PlayRequest {
    PlayTarget target;
    uint32_t mode = TOUR_PLAY;
    std::vector<uint8_t> recording;
};

// Pending data belongs to the editor. A user Stop supersedes any queued
// start. Restart always starts ordinary Play with an empty recording.
struct PlayQueue {
    static constexpr size_t maxBytes = 64u * 1024u * 1024u;
    std::optional<PlayRequest> pending;
    bool stop = false;

    bool Start(PlayRequest request, const GameSessionRunner& runner, bool restart = false);
    bool Replay(PlayTarget target,
                const std::filesystem::path& path,
                const GameSessionRunner& runner,
                std::string& error);
    void Stop();
    std::optional<PlayRequest> Take(GameSessionRunner& runner,
                                    uint64_t generation,
                                    std::string& error);
};

// Only borrowed while entry executes. The view owner may discard all
// traversal indices immediately afterwards. No engine types cross the ABI.
struct PlayView {
    uint64_t count{};
    std::function<bool(uint64_t, tour_node_v1&)> node;
    std::function<int32_t(uint64_t, uint64_t, uint64_t&)> asset;
};

struct PlayMetrics {
    uint64_t nodes{}, recordingBytes{}, indexBytes{};
    double prepareMs{}, entryMs{}, firstTickMs{};
    bool ticked{};
};

// One per editor. Callbacks borrow this object's stable host table through
// stop. The opaque scene token grants read access only during entry.
class PlayBridge {
  public:
    PlayBridge();
    PlayBridge(const PlayBridge&) = delete;
    PlayBridge& operator=(const PlayBridge&) = delete;

    bool Start(CPlayEntry game,
               const PlayRequest& request,
               uint64_t revision,
               const PlayView& view,
               GameSessionRunner& runner);
    bool Disabled() const {
        return disabled_;
    }

    std::function<void(std::string_view)> logger;
    PlayMetrics metrics;
    std::string status;

  private:
    static int32_t TOUR_CALL Count(void*, const tour_scene_view*, uint64_t*);
    static int32_t TOUR_CALL Node(void*, const tour_scene_view*, uint64_t, tour_node_v1*);
    static int32_t TOUR_CALL Asset(void*, const tour_scene_view*, uint64_t, uint64_t, uint64_t*);
    static void TOUR_CALL Log(void*, const char*, uint64_t);
    const PlayView* Resolve(const tour_scene_view* token) const;
    void Finish(tour_play_session_v1 session);

    tour_host_v1 host_;
    std::thread::id thread_;
    const PlayView* view_ = nullptr;
    const tour_scene_view* token_ = nullptr;
    bool live_ = false, disabled_ = false;
};
} // namespace editor
