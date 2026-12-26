// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_tcp_protocol.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>

namespace editor::tcp {
using namespace std::chrono_literals;
namespace {
using Text = std::string_view;

template <class T> bool number(Text text, T& out) {
    if (text.empty())
        return false;
    const auto* end = text.data() + text.size();
    auto [p, ec] = std::from_chars(text.data(), end, out);
    return ec == std::errc{} && p == end;
}

bool digit(char c) {
    return c >= '0' && c <= '9';
}
bool letter(char c) {
    return c >= 'a' && c <= 'z';
}
bool matchesToken(Text a, Text b) {
    if (a.size() != 64 || b.size() != 64)
        return false;
    unsigned mismatch = 0;
    for (size_t i = 0; i < 64; ++i)
        mismatch |= unsigned(a[i] ^ b[i]);
    return mismatch == 0;
}
std::string statusLine(const Sample& sample, Time now) {
    if (!sample.number)
        return "v1 error not_ready\n";
    const auto age = std::chrono::duration_cast<std::chrono::milliseconds>(now - sample.time);
    return "v1 ok sample=" + std::to_string(sample.number) +
           " age_ms=" + std::to_string(std::max(age, 0ms).count()) +
           " tour_dirty=" + std::to_string(sample.status.tourDirty) +
           " selected_nodes=" + std::to_string(sample.status.selected) + "\n";
}

constexpr std::array<Text, 5> tools{"select", "sculpt", "scatter", "channels", "other"};
Request control(Text rest, Text token, bool& authorized) {
    constexpr auto bad = "v2 error bad_request\n";
    if (rest.starts_with("auth ")) {
        authorized = matchesToken(rest.substr(5), token);
        return {authorized ? "v2 ok authenticated\n" : "v2 error denied\n", {}};
    }
    if (!authorized)
        return {"v2 error denied\n", {}};
    std::array<Text, 6> args{};
    size_t n = 0;
    for (;;) {
        auto sep = rest.find(' ');
        if (!sep || rest.empty() || n >= args.size())
            return {bad, {}};
        args[n++] = rest.substr(0, sep);
        if (sep == Text::npos)
            break;
        rest.remove_prefix(sep + 1);
    }
    Action a;
    if (args[0] == "state" && n == 1)
        return {{}, a};
    if (n < 2 || !number(args[1], a.scene) || !a.scene)
        return {bad, {}};
    if (n == 3 && (args[0] == "select" || args[0] == "toggle" || args[0] == "range")) {
        if (!number(args[2], a.node) || a.node == UINT32_MAX)
            return {bad, {}};
        a.verb = args[0] == "toggle"  ? Verb::Toggle
                 : args[0] == "range" ? Verb::Range
                                      : Verb::Select;
    } else if (n == 2 && args[0] == "clear")
        a.verb = Verb::Clear;
    else if (n == 2 && args[0] == "undo")
        a.verb = Verb::Undo;
    else if (n == 2 && args[0] == "redo")
        a.verb = Verb::Redo;
    else if (n == 3 && args[0] == "tool") {
        a.verb = Verb::Tool;
        const auto it = std::find(tools.begin(), tools.end(), args[2]);
        if (it >= tools.end() - 1)
            return {bad, {}};
        a.tool = Tool(it - tools.begin());
    } else if (n == 6 && (args[0] == "stroke" || args[0] == "paint")) {
        a.verb = args[0] == "stroke" ? Verb::Stroke : Verb::Paint;
        for (size_t i = 0; i < 4; ++i) {
            auto& v = a.points[i];
            if (!number(args[i + 2], v) || !std::isfinite(v) ||
                (a.verb == Verb::Stroke && (v < 0 || v >= 1)))
                return {bad, {}};
        }
    } else
        return {bad, {}};
    return {{}, a};
}
} // namespace

bool Config::parsePort(std::string_view value) {
    uint16_t p;
    if (port || !number(value, p))
        return false;
    port = p;
    return true;
}
bool Config::setToken(std::string_view value) {
    if (!port || value.size() != 64 || !std::all_of(value.begin(), value.end(), [](char c) {
            return digit(c) || (c >= 'a' && c <= 'f');
        }))
        return false;
    token = value;
    return true;
}

Request decode(Text line, const Sample& sample, Time now, Text token, bool& authorized) {
    if (line.ends_with('\r'))
        line.remove_suffix(1);
    if (!token.empty() && line.starts_with("v2 "))
        return control(line.substr(3), token, authorized);
    const auto sep = line.find(' ');
    constexpr auto bad = "v1 error bad_request\n";
    if (sep == Text::npos || sep < 2 || line.front() != 'v' ||
        !std::all_of(line.begin() + 1, line.begin() + sep, digit))
        return {bad, {}};
    const auto name = line.substr(sep + 1);
    if (name.empty() || !letter(name.front()) || !std::all_of(name.begin(), name.end(), [](char c) {
            return letter(c) || digit(c) || c == '_' || c == '.';
        }))
        return {bad, {}};
    if (line.substr(0, sep) != "v1")
        return {"v1 error unsupported_version\n", {}};
    if (name == "ping")
        return {"v1 ok pong\n", {}};
    if (name == "editor.status")
        return {statusLine(sample, now), {}};
    return {"v1 error unknown_command\n", {}};
}
std::string format(const Result& r) {
    if (r.error)
        return std::string("v2 error ") + r.error + "\n";
    return "v2 ok scene=" + std::to_string(r.scene) +
           " selected_nodes=" + std::to_string(r.selected) +
           " primary=" + (r.primary == UINT32_MAX ? "none" : std::to_string(r.primary)) +
           " tool=" + std::string(tools[size_t(r.tool)]) + " tour_undo=" + std::to_string(r.undo) +
           " tour_redo=" + std::to_string(r.redo) + " heights=" + std::to_string(r.heights) +
           " stamps=" + std::to_string(r.stamps) + " masks=" + std::to_string(r.masks) +
           " tour_dirty=" + std::to_string(r.tourDirty) + "\n";
}

Sample Bridge::read() {
    std::lock_guard lock(mutex);
    return sample;
}
void Bridge::publish(Status status, std::optional<Result> result, Time now) {
    if (result)
        completed = result;
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock)
        return;
    sample = {sample.number + 1, now, status};
    if (completed) {
        if (executing && executing == ticket)
            reply = completed;
        executing = 0;
        completed.reset();
    }
}
uint64_t Bridge::submit(const Action& action, Time now) {
    std::lock_guard lock(mutex);
    if (ticket || executing)
        return 0;
    ticket = ++next;
    pending = action;
    deadline = now + 5s;
    return ticket;
}
void Bridge::cancel(uint64_t id) {
    std::lock_guard lock(mutex);
    if (ticket == id) {
        ticket = 0;
        reply.reset();
    }
}
std::optional<Action> Bridge::take(Time now) {
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock || !ticket || executing || reply || now >= deadline)
        return {};
    executing = ticket;
    return pending;
}
std::optional<Result> Bridge::receive(uint64_t id, Time now) {
    std::lock_guard lock(mutex);
    if (ticket != id)
        return Result{"cancelled"};
    if (!executing && !reply && now >= deadline)
        reply = Result{"timeout"};
    if (!reply)
        return {};
    auto result = reply;
    reply.reset();
    ticket = 0;
    return result;
}

bool Client::expired(Time now) const {
    return now - activity >= 30s || (partial && !paused && now - *partial >= 5s) ||
           (end > offset && now - progress >= 5s);
}
bool Client::canRead() const {
    return !ticket && used < input.size() && output.size() - (end - offset) >= maxReply;
}
bool Client::ready() const {
    return !ticket && output.size() - (end - offset) >= maxReply &&
           (used > maxLine || std::memchr(input.data(), '\n', used));
}
void Client::sent(size_t bytes, Time now) {
    offset += bytes;
    if (offset == end)
        offset = end = 0;
    activity = progress = now;
}
void Client::append(Text line, Time now) {
    if (line.size() > maxReply)
        line = "v2 error overflow\n";
    if (end + line.size() > output.size()) {
        std::memmove(output.data(), output.data() + offset, end - offset);
        end -= offset;
        offset = 0;
    }
    if (end == offset)
        progress = now;
    std::memcpy(output.data() + end, line.data(), line.size());
    end += line.size();
}
bool Client::parse(Bridge& bridge, Text token, Time now, unsigned& lines) {
    if (ticket) {
        if (auto r = bridge.receive(ticket, now)) {
            ticket = 0;
            append(format(*r), now);
        }
    }
    while (used) {
        const auto* lf = static_cast<const char*>(std::memchr(input.data(), '\n', used));
        const size_t count = lf ? size_t(lf - input.data()) : used;
        if (count > maxLine)
            return false;
        if (!lf) {
            if (!partial)
                partial = now;
            break;
        }
        if (!lines || ticket || output.size() - (end - offset) < maxReply)
            break;
        --lines;
        partial.reset();
        const Text line(input.data(), count);
        const auto sample = line.starts_with("v1 editor.status") ? bridge.read() : Sample{};
        const auto request = decode(line, sample, now, token, authorized);
        if (request.action) {
            ticket = bridge.submit(*request.action, now);
            if (!ticket)
                append("v2 error busy\n", now);
        } else
            append(request.reply, now);
        used -= count + 1;
        std::memmove(input.data(), lf + 1, used);
    }
    if (!canRead()) {
        if (!paused)
            paused = now;
    } else if (paused) {
        if (partial)
            *partial += now - *paused;
        paused.reset();
    }
    return true;
}
} // namespace editor::tcp
