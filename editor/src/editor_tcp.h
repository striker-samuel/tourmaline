// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace editor::tcp {
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
struct Config {
    std::optional<uint16_t> port;
    std::string token; // empty is read-only, never log or persist
    bool parsePort(std::string_view value);
    bool setToken(std::string_view value);
};

struct Status {
    bool tourDirty = false;
    size_t selected = 0;
};

enum class Verb { State, Select, Toggle, Range, Clear, Tool, Stroke, Paint, Undo, Redo };
enum class Tool { Select, Sculpt, Scatter, Channels, Other };
struct Action {
    Verb verb = Verb::State;
    uint64_t scene = 0;
    uint32_t node = UINT32_MAX;
    Tool tool = Tool::Select;
    std::array<float, 4> points{};
};

struct Result {
    const char* error = nullptr; // static protocol codes only
    uint64_t scene = 0;
    uint32_t primary = UINT32_MAX;
    Tool tool = Tool::Other;
    size_t selected = 0, undo = 0, redo = 0;
    size_t heights = 0, stamps = 0, masks = 0;
    bool tourDirty = false;
};

// One worker, one bounded action slot. Only the editor thread calls this
// interface. The worker has no route to an EditorApp or its documents.
class Endpoint {
  public:
    Endpoint();
    ~Endpoint();
    Endpoint(const Endpoint&) = delete;
    Endpoint& operator=(const Endpoint&) = delete;
    bool start(const Config& config, std::string& error);
    uint16_t port() const;
    void stop();
    bool failed() const;
    std::optional<Action> take();
    void publish(Status status, std::optional<Result> result = {});

  private:
    struct Server;
    std::unique_ptr<Server> server;
};
} // namespace editor::tcp
