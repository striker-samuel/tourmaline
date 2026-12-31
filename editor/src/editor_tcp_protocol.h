// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "editor_tcp.h"
#include <atomic>
#include <functional>
#include <mutex>

namespace editor::tcp {
inline constexpr size_t maxLine = 128, maxBrushLine = 4096, maxReply = 256;
struct Sample {
    uint64_t number = 0;
    Time time{};
    Status status{};
};
struct Request {
    std::string reply;
    std::optional<Action> action;
    std::optional<uint64_t> affinity{};
};
Request decode(std::string_view line,
               const Sample& sample,
               Time now,
               std::string_view token,
               bool& authorized);
std::string format(const Result& result);

// Try-lock at frame boundaries. If publication contends, retain the
// completed action on the main thread and retry with the next sample.
class Bridge {
  public:
    Sample read();
    void publish(Status status,
                 std::optional<Result> result,
                 Time now,
                 std::optional<Result> clipResult = {});
    uint64_t submit(const Action& action, Time now);
    void cancel(uint64_t id);
    std::optional<Action> take(Time now, bool interrupt = false);
    uint64_t owner() const {
        return active.load();
    }
    bool clipCurrent() {
        std::lock_guard lock(mutex);
        return clip.executing && clip.executing == clip.ticket;
    }
    void disconnect(uint64_t session, uint64_t id);
    std::optional<Result> receive(uint64_t id, Time now);

  private:
    std::mutex mutex;
    Sample sample{};
    uint64_t next = 0;
    Time idleUntil{};
    std::atomic<uint64_t> active{};
    static constexpr auto workIdle = std::chrono::seconds(15);
    struct Slot {
        uint64_t ticket{}, executing{};
        Time deadline{};
        Action pending{};
        std::optional<Result> reply, completed;
        bool ready(Time now) const {
            return ticket && !executing && !reply && now < deadline;
        }
    };
    Slot live, clip;
    void cancelLocked(uint64_t id);
};

// The receive scratch may span many frames and contain several commands.
// Offsets also let tests exercise a one-byte send without real sockets.
struct Client {
    std::array<char, maxBrushLine + 1> input{}; // plus the terminating LF
    std::array<char, 4096> output{};
    size_t used = 0, offset = 0, end = 0;
    bool authorized = false;
    // Once only, on the first successful login and before any work can start.
    std::function<uint64_t(uint64_t)> preferName;
    uint64_t session{}, project{};
    WorkMode mode{};
    const char* prepare(Action& a, uint64_t owner) const;
    uint64_t ticket = 0;
    Time activity{}, progress{};
    std::optional<Time> partial, paused;
    bool expired(Time now) const;
    bool canRead() const;
    bool ready() const;
    bool parse(Bridge& bridge, std::string_view token, Time now, unsigned& lines);
    void sent(size_t bytes, Time now);
    void append(std::string_view line, Time now);
};
} // namespace editor::tcp
