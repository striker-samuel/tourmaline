// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_tcp_protocol.h"
#include "editor_map_layers.h"
#include "editor_presentation.h"
#include "editor_tcp_names.h"
#include <Engine/Core/utf8.h>
#include <Engine/Placement/placement_audio_path.h>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <numeric>

namespace editor::tcp {
using namespace std::chrono_literals;
uint64_t nextNamedSession(uint64_t last, std::span<const uint64_t> connected) {
    for (size_t i = 0; i < givenNames.size(); ++i) {
        if (!++last)
            ++last;
        if (std::none_of(connected.begin(), connected.end(), [last](uint64_t id) {
                return id && (id - 1) % givenNames.size() == (last - 1) % givenNames.size();
            }))
            return last;
    }
    return last; // All first names in use. The suffix still distinguishes owners.
}

std::string sessionName(uint64_t session) {
    if (!session)
        return "none";
    // A stable permutation lets a client hint survive an editor restart.
    // 7919 and 1056 are coprime. The socket allocator skips occupied slots.
    const auto index = session - 1;
    const auto slot = (index % givenNames.size()) * 7919 % givenNames.size();
    // A readable tag, independent of the authentication token. A per-process
    // offset and a stride coprime to 36^4 permute 1,679,616 tags per name.
    // Keep the high digits on longer runs instead of wrapping a label.
    static const uint64_t salt = uint64_t(Clock::now().time_since_epoch().count());
    constexpr uint64_t period = 36 * 36 * 36 * 36;
    const auto cycle = index / givenNames.size();
    auto code = ((cycle % period) * 7919 + slot * 1013 + salt % period) % period;
    std::string name(givenNames[slot]);
    name += '_';
    for (int i = 0; i < 4; ++i) {
        name += "0123456789abcdefghijklmnopqrstuvwxyz"[code % 36];
        code /= 36;
    }
    if (cycle >= period)
        name += std::to_string(cycle / period);
    return name + " Bot";
}

namespace {
using Text = std::string_view;

template <class T> bool number(Text text, T& out) {
    if (text.empty())
        return false;
    const auto* end = text.data() + text.size();
    auto [p, ec] = std::from_chars(text.data(), end, out);
    return ec == std::errc{} && p == end;
}

bool graphName(Text name, auto& dst) {
    if (name.empty() || name.size() >= dst.size() ||
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") !=
            Text::npos)
        return false;
    std::copy(name.begin(), name.end(), dst.begin());
    return true;
}

bool penContact(Text token, PenContact& out, bool viewport) {
    auto part = [&](float& field) {
        const auto sep = token.find(',');
        if (sep == Text::npos || !number(token.substr(0, sep), field) || !std::isfinite(field))
            return false;
        token.remove_prefix(sep + 1);
        return true;
    };
    return part(out.x) && part(out.y) && number(token, out.pressure) && out.pressure >= 0 &&
           out.pressure <= 1 && (!viewport || (out.x >= 0 && out.x < 1 && out.y >= 0 && out.y < 1));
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

constexpr std::array<Text, 6> tools{"select", "sculpt", "scatter", "channels", "probe", "other"};
constexpr std::array<Text, 5> profiles{"smooth", "bell", "plateau", "crease", "linear"};
constexpr std::array<Text, 3> shapes{"off", "square", "chisel"};
constexpr std::array<Text, 6> gestures{"freehand",
                                       "dot",
                                       "drag_dot",
                                       "line",
                                       "drag_size",
                                       "drag_force"};
constexpr std::array<Text, 34> settings{
    "current", "radius",      "strength", "spacing",   "fit",       "onion",   "layer",
    "flow",    "hardness",    "target",   "rows",      "inputs",    "weights", "targets",
    "pick",    "history",     "filters",  "elevation", "slope",     "test",    "op",
    "ops",     "presets",     "preset",   "tip",       "pressure",  "profile", "alpha",
    "focus",   "orientation", "invert",   "depth",     "reset_tip", "gesture"};
constexpr std::array<Text, 4> layers{"ecotope", "density", "coverage", "mix"};
constexpr std::array<Text, 8>
    strokes{"line", "dab", "erase", "raise", "lower", "flatten", "smooth", "rake"};
constexpr std::array<Text, 14> views{"current",
                                     "lit",
                                     "unlit",
                                     "matcap",
                                     "meshlets",
                                     "cascades",
                                     "lods",
                                     "colors",
                                     "uv0",
                                     "uv1",
                                     "pom",
                                     "baked",
                                     "flat_uv0",
                                     "flat_uv1"};
constexpr std::array<Text, 11> mapActions{"status",
                                          "scene",
                                          "channels",
                                          "fit",
                                          "local",
                                          "follow",
                                          "pan",
                                          "pin",
                                          "ruler",
                                          "paint",
                                          "clear"};
constexpr std::array<Text, 3> finishes{"clay", "silver", "terracotta"};
constexpr std::array<Text, 4> histories{"focus", "tour", "scatter", "channels"};
template <class T, size_t N> bool choice(Text text, const std::array<Text, N>& options, T& out) {
    auto it = std::find(options.begin(), options.end(), text);
    if (it == options.end())
        return false;
    out = T(it - options.begin());
    return true;
}
// Decode an opaque display label or literal registry search term.
// Callers never interpret it as a file path or a command.
template <size_t N>
bool decodeLabel(Text text, std::array<char, N>& label, bool multiline = false) {
    size_t i = 0;
    while (!text.empty()) {
        unsigned c = static_cast<unsigned char>(text.front());
        text.remove_prefix(1);
        if (c == '%') {
            if (text.size() < 2)
                return false;
            const auto* end = text.data() + 2;
            auto [ptr, ec] = std::from_chars(text.data(), end, c, 16);
            if (ec != std::errc{} || ptr != end)
                return false;
            text.remove_prefix(2);
        } else if (c <= 32 || c >= 127) {
            return false;
        }
        if ((c < 32 && !(multiline && (c == '\n' || c == '\t' || c == '\r'))) || c == 127 ||
            i >= label.size() - 1)
            return false;
        label[i++] = char(c);
    }
    label[i] = '\0';
    return i > 0 && tour::utf8::valid(Text(label.data(), i));
}
bool projectGuid(Text text) {
    return text.size() == 32 && text.find_first_not_of("0123456789abcdef") == Text::npos;
}
bool levelAction(const auto& args, size_t n, LevelCommand& out) {
    using Op = LevelOp;
    if (n == 2 || (n == 3 && args[2] == "status"))
        return true;
    const auto op = args[2];
    if (n == 3) {
        if (op == "shelf")
            out.op = Op::Shelf;
        else if (op == "selection")
            out.op = Op::Selection;
        else if (op == "service")
            out.op = Op::Service;
        else if (op == "placement")
            out.op = Op::Placement;
        else if (op == "open")
            out.op = Op::Open;
        else if (op == "close")
            out.op = Op::Close;
        else if (op == "refresh")
            out.op = Op::Refresh;
        else if (op == "disconnect")
            out.op = Op::Disconnect;
        else if (op == "unwatch")
            out.op = Op::Unwatch;
        else
            return false;
        return true;
    }
    const auto set = [&](Op verb, Text target) {
        out.op = verb;
        if (target.size() >= out.target.size())
            return false;
        std::copy(target.begin(), target.end(), out.target.begin());
        return true;
    };
    if (n == 4) {
        if (op == "shelf-at")
            return number(args[3], out.x) && out.x >= 0 && out.x < 256 && set(Op::ShelfAt, {});
        if (op == "apply-shelf" || op == "next-shelves")
            return number(args[3], out.token) && out.token > 0 &&
                   set(op == "apply-shelf" ? Op::ApplyShelf : Op::NextShelves, {});
        if (op == "undo" || op == "redo" || op == "shelves") {
            if (!projectGuid(args[3]))
                return false;
            std::copy(args[3].begin(), args[3].end(), out.workspace.begin());
            return set(op == "undo" ? Op::Undo : op == "redo" ? Op::Redo : Op::Shelves, {});
        }
        if (op == "workspace" || op == "compare")
            return projectGuid(args[3]) &&
                   set(op == "workspace" ? Op::Workspace : Op::Compare, args[3]);
        if (op == "connect")
            return !args[3].empty() &&
                   args[3].find_first_not_of(
                       "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") ==
                       Text::npos &&
                   set(Op::Connect, args[3]);
        return false;
    }
    if (n == 5 && op == "group-at")
        return number(args[3], out.token) && out.token > 0 && number(args[4], out.x) &&
               out.x >= 0 && out.x < 1024 && set(Op::GroupAt, {});
    if (n == 5 && (op == "review-shelf" || op == "share-shelf" || op == "unshare-shelf")) {
        if (!number(args[3], out.token) || out.token <= 0)
            return false;
        if (op == "review-shelf")
            return number(args[4], out.x) && out.x >= 0 && out.x < 256 && set(Op::ReviewShelf, {});
        return projectGuid(args[4]) &&
               set(op == "share-shelf" ? Op::ShareShelf : Op::UnshareShelf, args[4]);
    }
    if (!projectGuid(args[3]))
        return false;
    std::copy(args[3].begin(), args[3].end(), out.workspace.begin());
    if (n == 6 && op == "commit-group-light") {
        out.light = true;
        return number(args[4], out.token) && out.token > 0 && decodeLabel(args[5], out.goal) &&
               set(Op::CommitGroup, {});
    }
    if (n == 5) {
        if (op == "commit-group")
            return number(args[4], out.token) && out.token > 0 && set(Op::CommitGroup, {});
        if (op == "dismiss" || op == "preview")
            return number(args[4], out.token) && out.token > 0 &&
                   set(op == "preview" ? Op::Preview : Op::Dismiss, {});
        if (!projectGuid(args[4]))
            return false;
        if (op == "select-node")
            return set(Op::SelectNode, args[4]);
        if (op == "merge")
            return set(Op::Merge, args[4]);
        if (op == "keep-local")
            return set(Op::KeepLocal, args[4]);
        if (op == "take-incoming")
            return set(Op::TakeIncoming, args[4]);
        if (op == "shelve")
            return set(Op::Shelve, args[4]);
        if (op == "submit")
            return set(Op::Submit, args[4]);
        return false;
    }
    if (n == 8 && op == "position") {
        for (size_t i = 0; i < 3; ++i)
            if (!number(args[5 + i], out.position[i]) || !std::isfinite(out.position[i]))
                return false;
        return number(args[4], out.token) && out.token > 0 && set(Op::Position, {});
    }
    if (!number(args[4], out.x) || !number(args[5], out.z))
        return false;
    if (n == 6) {
        if (op == "review-group")
            return set(Op::ReviewGroup, {});
        if (op == "commit")
            return set(Op::Commit, {});
        return op == "page" && set(Op::Page, {});
    }
    if (n == 7 && op == "commit-light") {
        out.light = true;
        return decodeLabel(args[6], out.goal) && set(Op::Commit, {});
    }
    if (n == 7 && op == "checkout-light") {
        out.light = true;
        return number(args[6], out.token) && out.token >= 0 && set(Op::Sync, "checkout");
    }
    if (n == 7 && (op == "sync" || op == "checkout"))
        return number(args[6], out.token) && out.token >= 0 &&
               set(Op::Sync, op == "checkout" ? "checkout" : "");
    if (n == 7 && op == "watch")
        return (args[6] == "notify" || args[6] == "refresh" || args[6] == "ignore") &&
               set(Op::Watch, args[6]);
    auto duration = [&](Text arg) {
        return number(arg, out.ttl) && out.ttl >= 1 && out.ttl <= 3600;
    };
    if (n == 7 && (op == "reserve" || op == "exclusive"))
        return duration(args[6]) && set(op == "reserve" ? Op::Reserve : Op::Exclusive, {});
    if (!number(args[6], out.token) || out.token <= 0)
        return false;
    if (n == 7 && op == "release")
        return set(Op::Release, {});
    if (n == 8 && op == "hold")
        return duration(args[7]) && set(Op::Renew, "hold");
    return n == 8 && op == "renew" && duration(args[7]) && set(Op::Renew, {});
}

bool animationAction(const auto& args, size_t n, Action& a) {
    using Op = AnimationOp;
    if (n == 2)
        return true;
    const auto sub = args[2];
    const auto row = [&](Text arg) {
        return number(arg, a.cursor) && a.cursor >= 0 && a.cursor < UINT32_MAX;
    };
    const auto value = [&](Text arg) {
        return number(arg, a.animationValue) && std::isfinite(a.animationValue);
    };
    auto op = [&](Op kind) {
        a.animation = kind;
        return true;
    };
    if (a.verb == Verb::Clip) {
        if (n == 3) {
            if (sub == "reload")
                return op(Op::Reload);
            if (sub == "save")
                return op(Op::SaveTags);
            if (sub == "discard")
                return op(Op::DiscardTags);
            if (sub == "play")
                return op(Op::Play);
            if (sub == "pause")
                return op(Op::Pause);
            if (sub == "prevkey")
                return op(Op::PreviousKey);
            if (sub == "nextkey")
                return op(Op::NextKey);
            if (sub == "fit")
                return op(Op::Fit);
            if (sub == "prev")
                return op(Op::Previous);
            if (sub == "next")
                return op(Op::Next);
        } else if (n == 4) {
            if (sub == "prefab" && (args[3] == "0" || args[3] == "1"))
                return op(args[3] == "1" ? Op::Attach : Op::Detach);
            if (sub == "follow" && (args[3] == "0" || args[3] == "1"))
                return row(args[3]) && op(Op::Follow);
            if (sub == "track")
                return row(args[3]) && op(Op::Track);
            if (sub == "joint")
                return row(args[3]) && op(Op::Joint);
            if (sub == "cue")
                return row(args[3]) && op(Op::Cue);
            if (sub == "remove") {
                a.edit = CueEdit::Remove;
                return row(args[3]) && op(Op::EditTag);
            }
            if (sub == "select")
                return row(args[3]) && op(Op::Select);
            if (sub == "seek")
                return value(args[3]) && a.animationValue >= 0 && op(Op::Seek);
            if (sub == "rate")
                return value(args[3]) && a.animationValue >= .05 && a.animationValue <= 4 &&
                       op(Op::Rate);
            if (sub == "loop" && (args[3] == "0" || args[3] == "1")) {
                a.loop = args[3] == "1";
                return op(Op::Loop);
            }
        } else if ((sub == "add" && n == 5) || (sub == "set" && n == 6 && row(args[3]))) {
            a.edit = sub == "add" ? CueEdit::Add : CueEdit::Set;
            a.sound = args[n - 2] == "sound";
            return (a.sound || args[n - 2] == "effect") && decodeLabel(args[n - 1], a.tag) &&
                   op(Op::EditTag);
        } else if (n == 5 && sub == "range") {
            return value(args[3]) && a.animationValue >= 0 && number(args[4], a.rangeEnd) &&
                   std::isfinite(a.rangeEnd) && a.rangeEnd > a.animationValue && op(Op::Range);
        }
    } else if (n == 3) {
        if (sub == "reset")
            return op(Op::Reset);
        if (sub == "tick")
            return op(Op::Tick);
        if (sub == "stop")
            return op(Op::Stop);
        if (sub == "refresh")
            return op(Op::RefreshTakes);
        if (sub == "undo")
            return op(Op::Undo);
        if (sub == "redo")
            return op(Op::Redo);
    } else if (sub == "transition" && n == 4) {
        return row(args[3]) && op(Op::Transition);
    } else if (sub == "priority" && n == 5) {
        return row(args[3]) && number(args[4], a.priority) && a.priority < UINT32_MAX &&
               op(Op::Priority);
    } else if (sub == "take" && n == 5 && projectGuid(args[3]) && row(args[4])) {
        std::copy(args[3].begin(), args[3].end(), a.motionGuid.begin());
        return op(Op::Take);
    } else if (n >= 4) {
        if (args[3] == "*" && (sub == "connect" || sub == "move"))
            a.term[0] = '*';
        else if (!graphName(args[3], a.term))
            return false;
        if (sub == "state" && n == 4)
            return op(Op::AddState);
        if (sub == "param" && n == 5 &&
            (args[4] == "bool" || args[4] == "int" || args[4] == "float" || args[4] == "trigger"))
            return graphName(args[4], a.parameter) && op(Op::AddParam);
        if (sub == "move" && n == 6) {
            for (int i = 0; i < 2; ++i)
                if (!number(args[4 + i], a.points[i]) || !std::isfinite(a.points[i]) ||
                    std::abs(a.points[i]) > 100000)
                    return false;
            return op(Op::MoveState);
        }
        if (sub == "connect" && (n == 6 || n == 8) && graphName(args[4], a.destination) &&
            graphName(args[5], a.parameter)) {
            if (n == 8) {
                const auto cmp = args[6];
                if ((cmp != "==" && cmp != "!=" && cmp != "<" && cmp != ">" && cmp != "<=" &&
                     cmp != ">=") ||
                    !value(args[7]))
                    return false;
                std::copy(cmp.begin(), cmp.end(), a.comparison.begin());
            }
            return op(Op::Connect);
        }
        if (sub == "set" && n == 5)
            return value(args[4]) && op(Op::Set);
        if (sub == "unbind" && n == 4)
            return op(Op::Unbind);
        if (sub == "bind" && n == 8 && projectGuid(args[4]) && row(args[5]) &&
            (args[6] == "loop" || args[6] == "once") && value(args[7]) && a.animationValue > 0 &&
            a.animationValue <= 100) {
            a.loop = args[6] == "loop";
            std::copy(args[4].begin(), args[4].end(), a.motionGuid.begin());
            return op(Op::Bind);
        }
    }
    return false;
}
constexpr std::array<Text, 4> noteKinds{"lore", "hint", "danger", "task"};
bool noteAction(const auto& args, size_t n, Action& a) {
    auto& c = a.note;
    if (n == 2)
        return true;
    if (n < 5 || !number(args[3], c.revision) || !c.revision)
        return false;
    const bool add = args[2] == "add";
    if (!add && (!number(args[4], c.index) || c.index < 0 || c.index >= 256))
        return false;
    if (args[2] == "get") {
        c.op = NoteOp::Get;
        return n == 5 || (n == 6 && number(args[5], c.offset) && c.offset < c.text.size() - 1);
    }
    if (args[2] == "delete") {
        c.op = NoteOp::Delete;
        return n == 5;
    }
    if (!add && args[2] != "edit")
        return false;
    c.op = add ? NoteOp::Add : NoteOp::Edit;
    const size_t start = add ? 4 : 5;
    if (n != start + 5 || !choice(args[start], noteKinds, c.kind))
        return false;
    for (size_t i = 0; i < 3; ++i)
        if (!number(args[start + i + 1], a.points[i]) || !std::isfinite(a.points[i]) ||
            std::abs(a.points[i]) >= 1e30f)
            return false;
    return decodeLabel(args[n - 1], c.text, true) &&
           Text(c.text.data()).find_first_not_of(" \t\r\n") != Text::npos;
}
Request control(Text rest, Text token, bool& authorized) {
    constexpr auto bad = "v2 error bad_request\n";
    if (rest.starts_with("auth ")) {
        const auto args = rest.substr(5);
        const auto delimiter = args.find(' ');
        authorized = matchesToken(args.substr(0, delimiter), token);
        std::optional<uint64_t> affinity;
        if (authorized && delimiter != Text::npos) {
            const auto hint = args.substr(delimiter + 1);
            uint64_t value{};
            const auto end = hint.data() + hint.size();
            const auto [ptr, error] = std::from_chars(hint.data(), end, value, 16);
            authorized = hint.size() == 16 && ptr == end && error == std::errc{};
            if (authorized)
                affinity = value;
        }
        return {authorized ? "v2 ok authenticated\n" : "v2 error denied\n", {}, affinity};
    }
    if (!authorized)
        return {"v2 error denied\n", {}};
    std::array<Text, 4 + maxContacts> args{};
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
    if (n == 1 && (args[0] == "work" || args[0] == "end")) {
        a.verb = args[0] == "work" ? Verb::Work : Verb::End;
        return {{}, a};
    }
    if (args[0] == "state" && n == 1)
        return {{}, a};
    if (n < 2 || !number(args[1], a.scene) || !a.scene)
        return {bad, {}};
    const auto node = [&] { return n >= 3 && number(args[2], a.node) && a.node != UINT32_MAX; };
    const auto coords = [&](size_t first, size_t count, bool uv = false) {
        if (n != first + count || count > a.points.size())
            return false;
        for (size_t i = 0; i < count; ++i) {
            float& v = a.points[i];
            if (!number(args[first + i], v) || !std::isfinite(v) || (uv && (v < 0 || v >= 1)))
                return false;
        }
        return true;
    };
    const auto cmd = args[0];
    if (cmd == "start" &&
        (n == 2 || (n == 3 && (args[2] == "active" || args[2] == "background")))) {
        a.verb = Verb::Start;
        a.mode = n == 3 && args[2] == "background" ? WorkMode::Background : WorkMode::Active;
    } else if (cmd == "changes" && n == 3 && number(args[2], a.version)) {
        a.verb = Verb::Changes;
    } else if (cmd == "anim" && n >= 4 && projectGuid(args[2]) && number(args[3], a.take)) {
        a.verb = Verb::AnimationAsset;
        std::copy(args[2].begin(), args[2].end(), a.motionGuid.begin());
        if (n == 4)
            return {{}, a};
        auto row = [&] { return number(args[5], a.cursor) && a.cursor >= 0; };
        if (n == 6 && args[4] == "cue" && row()) {
            a.edit = CueEdit::Read;
        } else if (n == 7 && args[4] == "remove" && row() && number(args[6], a.version)) {
            a.edit = CueEdit::Remove;
        } else if ((n == 9 && args[4] == "add") || (n == 10 && args[4] == "set" && row())) {
            a.edit = n == 9 ? CueEdit::Add : CueEdit::Set;
            if (!number(args[n - 4], a.version) || !number(args[n - 3], a.animationValue) ||
                !std::isfinite(a.animationValue) || a.animationValue < 0 ||
                (args[n - 2] != "sound" && args[n - 2] != "effect") ||
                !decodeLabel(args[n - 1], a.tag))
                return {bad, {}};
            a.sound = args[n - 2] == "sound";
        } else
            return {bad, {}};
    } else if (cmd == "nav" || cmd == "gallery" || cmd == "layered") {
        using Op = Action::StudioOp;
        a.verb = Verb::Workshop;
        const auto key = n > 2 ? args[2] : Text{};
        if (cmd == "layered") {
            if (n != 4 || !number(key, a.channelBit) || args[3].size() > 48 || args[3].empty())
                return {bad, {}};
            std::copy(args[3].begin(), args[3].end(), a.term.begin());
            a.studio = Op::Layered;
        } else if (cmd == "gallery") {
            if (n == 2)
                a.studio = Op::Gallery;
            else if (n == 3 && key == "open")
                a.studio = Op::GalleryOpen;
            else if (n == 3 && key == "close")
                a.studio = Op::GalleryClose;
            else if (n == 3 && key == "frame")
                a.studio = Op::GalleryFrame;
            else if (n == 3 && key == "all")
                a.studio = Op::GalleryFrameAll;
            else if (n == 4 && number(args[3], a.channelBit) &&
                     (key == "page" || key == "place" || key == "pick"))
                a.studio = key == "page"   ? Op::GalleryPage
                           : key == "pick" ? Op::GalleryPick
                                           : Op::GalleryPlace;
            else
                return {bad, {}};
        } else if (n == 2)
            a.studio = Op::Nav;
        else if (n == 3 && key == "open")
            a.studio = Op::NavOpen;
        else if (n == 3 && key == "build")
            a.studio = Op::NavBuild;
        else if (n == 3 && key == "publish")
            a.studio = Op::NavPublish;
        else if (n == 3 && key == "include")
            a.studio = Op::NavInclude;
        else if (n == 3 && key == "block")
            a.studio = Op::NavBlock;
        else if (key == "terrain" && coords(3, 1) && (a.points[0] == 0 || a.points[0] == 1))
            a.studio = Op::NavTerrain;
        else if (key == "center" && coords(3, 2) && std::abs(a.points[0]) <= 1e6f &&
                 std::abs(a.points[1]) <= 1e6f)
            a.studio = Op::NavCenter;
        else if (key == "agent" && coords(3, 4))
            a.studio = Op::NavAgent;
        else if ((key == "portal" || key == "bridge") && coords(3, 6))
            a.studio = key == "portal" ? Op::NavPortal : Op::NavBridge;
        else
            return {bad, {}};
    } else if (cmd == "ambience") {
        using Op = Action::AmbienceOp;
        a.verb = Verb::Ambience;
        if (n != 2) {
            if (n != 5 || !number(args[3], a.moveGraph) || !a.moveGraph)
                return {bad, {}};
            if ((args[2] == "point" || args[2] == "bed") && decodeLabel(args[4], a.tag) &&
                tour::ValidPlacementSoundPath(a.tag.data()))
                a.ambience = args[2] == "point" ? Op::Point : Op::Bed;
            else
                return {bad, {}};
        }
    } else if (cmd == "audio-source" && node()) {
        using F = Action::AudioField;
        a.verb = Verb::AudioSource;
        if (n == 3)
            return {{}, a};
        if (n != 5)
            return {bad, {}};
        if (args[3] == "spatial" || args[3] == "play_on_load") {
            if (args[4] != "0" && args[4] != "1")
                return {bad, {}};
            a.audioField = args[3] == "spatial" ? F::Spatial : F::PlayOnLoad;
            a.flagValue = args[4] == "1";
        } else {
            if (!coords(4, 1))
                return {bad, {}};
            const float v = a.points[0];
            if (args[3] == "volume" && v >= 0 && v <= 16)
                a.audioField = F::Volume;
            else if (args[3] == "min_distance" && v >= 0 && v <= 1000)
                a.audioField = F::MinDistance;
            else if (args[3] == "max_distance" && v >= .01f && v <= 10000)
                a.audioField = F::MaxDistance;
            else
                return {bad, {}};
        }
    } else if (cmd == "flags" && node()) {
        using F = Action::NodeFlag;
        a.verb = Verb::NodeFlags;
        if (n == 3)
            return {{}, a};
        if (n == 5 && (args[3] == "enabled" || args[3] == "static"))
            a.nodeFlag = args[3] == "enabled" ? F::Enabled : F::Static;
        else if (n == 6 && (args[3] == "receive" || args[3] == "emit") &&
                 number(args[4], a.channelBit) && a.channelBit < 32)
            a.nodeFlag = args[3] == "emit" ? F::Emit : F::Receive;
        else
            return {bad, {}};
        if (args[n - 1] != "0" && args[n - 1] != "1")
            return {bad, {}};
        a.flagValue = args[n - 1] == "1";
    } else if (n == 3 && cmd == "select" && args[2] == "world") {
        a.verb = Verb::SelectWorld;
    } else if (n == 3 && cmd == "select" && args[2] == "export") {
        a.verb = Verb::SelectExport;
    } else if (n == 3 && (cmd == "select" || cmd == "toggle" || cmd == "range" || cmd == "node" ||
                          cmd == "textures" || cmd == "transform" || cmd == "matrix")) {
        if (!node())
            return {bad, {}};
        a.verb = cmd == "node"        ? Verb::Node
                 : cmd == "textures"  ? Verb::Textures
                 : cmd == "matrix"    ? Verb::Matrix
                 : cmd == "transform" ? Verb::Transform
                 : cmd == "toggle"    ? Verb::Toggle
                 : cmd == "range"     ? Verb::Range
                                      : Verb::Select;
    } else if (cmd == "frame" && n >= 3 && args[2] == "terrain" && coords(3, 2, true)) {
        a.verb = Verb::FrameTerrain;
    } else if (cmd == "frame" && n >= 3 && args[2] == "camera" && coords(3, 6)) {
        for (auto value : a.points)
            if (std::abs(value) > 1e7f)
                return {bad, {}};
        if (std::hypot(a.points[3], a.points[4], a.points[5]) < 1e-5f)
            return {bad, {}};
        a.verb = Verb::FrameCamera;
    } else if (cmd == "frame" && (n == 2 || (n == 3 && args[2] == "all"))) {
        a.verb = n == 2 ? Verb::Frame : Verb::FrameAll;
    } else if (cmd == "bounds" && (n == 2 || n == 3)) {
        const bool all = n == 3 && args[2] == "all";
        if (!all && n == 3 && !node())
            return {bad, {}};
        a.verb = all ? Verb::SceneBounds : Verb::Bounds;
    } else if (cmd == "prefab" && n >= 3 && n <= 6) {
        a.verb = Verb::Prefab;
        auto& p = a.prefab;
        if (!number(args[2], p.index) || p.index == UINT32_MAX)
            return {bad, {}};
        if (n == 3)
            p.op = PrefabOp::Inspect;
        else if (n == 5 && args[3] == "row") {
            if (!number(args[4], p.row) || !p.row || p.row == UINT32_MAX)
                return {bad, {}};
            p.op = PrefabOp::Row;
        } else if (n == 5 && args[3] == "layer") {
            if (!number(args[4], p.layer) || !p.layer)
                return {bad, {}};
            p.op = PrefabOp::Layer;
        } else {
            if (n == 5 && args[3] == "revert")
                p.op = PrefabOp::Revert;
            else if (n == 6 && args[3] == "apply") {
                if (!number(args[4], p.layer) || !p.layer)
                    return {bad, {}};
                p.op = PrefabOp::Apply;
            } else if (n == 6 && args[3] == "variant") {
                const auto name = args[4];
                if (name.empty() || name.size() >= p.name.size() ||
                    name.find_first_not_of(
                        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") !=
                        Text::npos)
                    return {bad, {}};
                std::copy(name.begin(), name.end(), p.name.begin());
                p.op = PrefabOp::Variant;
            } else
                return {bad, {}};
            const auto arg = args[n - 1];
            if (p.op == PrefabOp::Variant && arg == "empty")
                p.row = UINT32_MAX;
            else if (arg != "all" && (!number(arg, p.row) || !p.row || p.row == UINT32_MAX))
                return {bad, {}};
        }
    } else if (cmd == "reference" && n >= 2 && n <= 4) {
        a.verb = Verb::Reference;
        a.cursor = -1;
        if (n >= 3 && (!number(args[2], a.cursor) || a.cursor < 0 || a.cursor >= UINT32_MAX))
            return {bad, {}};
        if (n == 4) {
            if (args[3] == "load")
                a.reference = ReferenceOp::Load;
            else if (args[3] == "unload")
                a.reference = ReferenceOp::Unload;
            else if (args[3] == "reload")
                a.reference = ReferenceOp::Reload;
            else if (args[3] == "import")
                a.reference = ReferenceOp::Import;
            else if (args[3] == "open_prefab")
                a.reference = ReferenceOp::OpenPrefab;
            else if (args[3] == "open_beside")
                a.reference = ReferenceOp::PrefabBeside;
            else if (args[3] == "edit_prefab")
                a.reference = ReferenceOp::EditPrefab;
            else
                return {bad, {}};
        }
    } else if (cmd == "gizmo" && (n == 2 || n == 4)) {
        a.verb = Verb::Gizmo;
        if (n == 4) {
            if (args[2] == "pivot" && (args[3] == "node" || args[3] == "bounds"))
                a.gizmo = args[3] == "node" ? GizmoSetting::Node : GizmoSetting::Bounds;
            else if (args[2] == "space" && (args[3] == "local" || args[3] == "world"))
                a.gizmo = args[3] == "local" ? GizmoSetting::Local : GizmoSetting::World;
            else if (args[2] == "mode" && args[3] == "cycle")
                a.gizmo = GizmoSetting::Cycle;
            else if (args[2] == "mode" &&
                     (args[3] == "move" || args[3] == "rotate" || args[3] == "scale"))
                a.gizmo = args[3] == "move"     ? GizmoSetting::Move
                          : args[3] == "rotate" ? GizmoSetting::Rotate
                                                : GizmoSetting::Scale;
            else
                return {bad, {}};
        }
    } else if (cmd == "translate" || cmd == "rotate" || cmd == "scale") {
        if (!node() || !coords(3, 3))
            return {bad, {}};
        a.verb = cmd == "translate" ? Verb::Translate
                 : cmd == "rotate"  ? Verb::Rotate
                                    : Verb::Scale;
    } else if (cmd == "ground" || cmd == "snap") {
        const bool query = cmd == "ground";
        if (args[n - 1] == "field" || args[n - 1] == "bed")
            a.ground.rawField = args[--n] == "field";
        if (query) {
            if (n != 4 || !node())
                return {bad, {}};
        } else if (n < 3 || n > 5 || !coords(3, n - 3) || std::abs(a.points[0]) > 4096.f ||
                   a.points[1] < 0.f || a.points[1] > 100.f) {
            return {bad, {}};
        }
        const auto anchor = args[query ? 3 : 2];
        if (anchor == "contact")
            a.ground.anchor = GroundAnchor::Contact;
        else if (anchor == "base")
            a.ground.anchor = GroundAnchor::Base;
        else if (anchor != "origin")
            return {bad, {}};
        a.verb = query ? Verb::Ground : Verb::Snap;
    } else if (cmd == "offset") {
        if (!coords(2, 3))
            return {bad, {}};
        a.verb = Verb::Offset;
    } else if (cmd == "spin") {
        if (!coords(2, 4) || (a.points[0] == 0 && a.points[1] == 0 && a.points[2] == 0))
            return {bad, {}};
        a.verb = Verb::Spin;
    } else if (cmd == "resize") {
        if (!coords(2, 1) || a.points[0] < .05f || a.points[0] > 50.f)
            return {bad, {}};
        a.verb = Verb::Resize;
    } else if (cmd == "rename" && n == 4 && number(args[2], a.node) && a.node != UINT32_MAX &&
               decodeLabel(args[3], a.tag)) {
        a.verb = Verb::Rename;
    } else if (n == 2 && (cmd == "group" || cmd == "parent" || cmd == "unparent")) {
        a.verb = cmd == "group" ? Verb::Group : cmd == "parent" ? Verb::Parent : Verb::Unparent;
    } else if (n == 2 && cmd == "clear") {
        a.verb = Verb::Clear;
    } else if ((cmd == "undo" || cmd == "redo") && (n == 2 || n == 3)) {
        if (n == 3 && !choice(args[2], histories, a.history))
            return {bad, {}};
        a.verb = cmd == "undo" ? Verb::Undo : Verb::Redo;
    } else if (n == 3 && cmd == "tool") {
        a.verb = Verb::Tool;
        if (!choice(args[2], tools, a.tool) || a.tool == Tool::Other)
            return {bad, {}};
    } else if (cmd == "brush" && n >= 2 && n <= 6) {
        a.verb = Verb::Brush;
        if (n > 2) {
            if (!choice(args[2], settings, a.setting) || a.setting == BrushSetting::Current)
                return {bad, {}};
            if (a.setting == BrushSetting::Elevation || a.setting == BrushSetting::Slope) {
                a.filterOff = n == 4 && args[3] == "off";
                if (!a.filterOff) {
                    if (a.setting == BrushSetting::Slope) {
                        if (!coords(3, 1) || a.points[0] < 0 || a.points[0] > 90)
                            return {bad, {}};
                    } else if (!coords(3, 2) || a.points[0] > a.points[1])
                        return {bad, {}};
                }
                return {{}, a};
            }
            if (a.setting == BrushSetting::Operation || a.setting == BrushSetting::Operations) {
                if ((n != 4 && n != 5) || !choice(args[3], layers, a.channel) ||
                    a.channel == Channel::Mix)
                    return {bad, {}};
                if (n == 5 && a.setting == BrushSetting::Operations) {
                    if (!number(args[4], a.cursor) || a.cursor < 0 || a.cursor > UINT32_MAX)
                        return {bad, {}};
                } else if (n == 5) {
                    const auto key = args[4];
                    if (key.size() >= a.term.size() ||
                        key.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                              "0123456789._-") != Text::npos)
                        return {bad, {}};
                    std::copy(key.begin(), key.end(), a.term.begin());
                }
                return {{}, a};
            }
            if (a.setting == BrushSetting::Presets) {
                if (n != 3 &&
                    (n != 4 || !number(args[3], a.cursor) || a.cursor < 0 || a.cursor > UINT32_MAX))
                    return {bad, {}};
                return {{}, a};
            }
            if (a.setting == BrushSetting::Preset) {
                if (n != 4 || !decodeLabel(args[3], a.presetName))
                    return {bad, {}};
                return {{}, a};
            }
            if (a.setting == BrushSetting::Gesture) {
                if (n != 4 || !choice(args[3], gestures, a.tipIndex))
                    return {bad, {}};
                return {{}, a};
            }
            if (a.setting == BrushSetting::Profile || a.setting == BrushSetting::Alpha) {
                if (n != 4 ||
                    !(a.setting == BrushSetting::Profile ? choice(args[3], profiles, a.tipIndex)
                                                         : choice(args[3], shapes, a.tipIndex)))
                    return {bad, {}};
                return {{}, a};
            }
            if (a.setting == BrushSetting::Orientation) {
                if (!coords(3, 2) || (args[3] != "0" && args[3] != "1") ||
                    std::abs(a.points[1]) > 180)
                    return {bad, {}};
                return {{}, a};
            }
            if (a.setting == BrushSetting::Depth) {
                if (!coords(3, 2) || a.points[0] < 0 || a.points[0] > 4096 ||
                    (a.points[0] > 0 && a.points[0] < .01f) || std::abs(a.points[1]) > 4096)
                    return {bad, {}};
                return {{}, a};
            }
            if (a.setting == BrushSetting::Focus || a.setting == BrushSetting::Invert) {
                if (!coords(3, 1) ||
                    (a.setting == BrushSetting::Focus ? std::abs(a.points[0]) > .95f
                                                      : (args[3] != "0" && args[3] != "1")))
                    return {bad, {}};
                return {{}, a};
            }
            if (a.setting == BrushSetting::Pressure) {
                if (n != 5 || (args[3] != "0" && args[3] != "1") ||
                    (args[4] != "0" && args[4] != "1"))
                    return {bad, {}};
                a.points[0] = args[3] == "1";
                a.points[1] = args[4] == "1";
                return {{}, a};
            }
            if (a.setting == BrushSetting::Inputs || a.setting == BrushSetting::History ||
                a.setting == BrushSetting::Filters || a.setting == BrushSetting::Tip ||
                a.setting == BrushSetting::ResetTip) {
                if (n != 3)
                    return {bad, {}};
                return {{}, a};
            }
            if (a.setting == BrushSetting::Pick || a.setting == BrushSetting::Test ||
                a.setting == BrushSetting::Weights || a.setting == BrushSetting::Targets) {
                const auto count = a.setting == BrushSetting::Weights ? 3 : 2;
                if (!coords(3, count))
                    return {bad, {}};
                if (a.setting != BrushSetting::Pick && a.setting != BrushSetting::Test) {
                    for (int i = 0; i < count; ++i)
                        if (a.points[i] < 0 || a.points[i] > 1)
                            return {bad, {}};
                    if (count == 3 && a.points[0] + a.points[1] + a.points[2] == 0)
                        return {bad, {}};
                }
                return {{}, a};
            }
            if (a.setting == BrushSetting::Rows) {
                if (n != 4 && n != 6)
                    return {bad, {}};
                if (!number(args[3], a.firstRow) || a.firstRow < 0)
                    return {bad, {}};
                if (n == 6 && (!number(args[4], a.secondRow) || a.secondRow < 0 || !coords(5, 1) ||
                               a.points[0] < 0 || a.points[0] > 1))
                    return {bad, {}};
                return {{}, a};
            }
            if (n != 4)
                return {bad, {}};
            if (a.setting == BrushSetting::Layer) {
                if (!choice(args[3], layers, a.channel) || a.channel == Channel::Mix)
                    return {bad, {}};
                return {{}, a};
            }
            if (!coords(3, 1))
                return {bad, {}};
            const float value = a.points[0];
            if ((a.setting == BrushSetting::Radius && (value <= 0 || value > 40000)) ||
                (a.setting == BrushSetting::Flow && (value < .01f || value > 1)) ||
                ((a.setting == BrushSetting::Hardness || a.setting == BrushSetting::Target) &&
                 (value < 0 || value > 1)) ||
                (a.setting == BrushSetting::Strength && (value < .01f || value > 64)) ||
                (a.setting == BrushSetting::Spacing && (value < .05f || value > 2)) ||
                ((a.setting == BrushSetting::Fit || a.setting == BrushSetting::Onion) &&
                 value != 0 && value != 1))
                return {bad, {}};
        }
    } else if (cmd == "stroke" || cmd == "paint") {
        a.verb = cmd == "stroke" ? Verb::Stroke : Verb::Paint;
        // One bounded pen trace per transaction, even if the peer disconnects.
        // Match before counting fields: a two-contact path and a legacy
        // untyped line both have six tokens.
        if (n >= 4 && args[3] == "path") {
            if (!choice(args[2], strokes, a.stroke))
                return {bad, {}};
            a.contactCount = n - 4;
            if (a.stroke == Stroke::Dab ? a.contactCount != 1 : a.contactCount < 2)
                return {bad, {}};
            for (size_t i = 0; i < a.contactCount; ++i)
                if (!penContact(args[4 + i], a.contacts[i], a.verb == Verb::Stroke))
                    return {bad, {}};
            return {{}, a};
        }
        const bool typed = n != 6;
        if (typed && (n < 3 || !choice(args[2], strokes, a.stroke)))
            return {bad, {}};
        const bool dab = a.stroke == Stroke::Dab;
        if (!coords(typed ? 3 : 2, dab ? 2 : 4, a.verb == Verb::Stroke))
            return {bad, {}};
        const bool mapTap =
            a.verb == Verb::Paint && a.points[0] == a.points[2] && a.points[1] == a.points[3];
        a.contactCount = dab || mapTap ? 1 : 2;
        for (size_t i = 0; i < a.contactCount; ++i)
            a.contacts[i] = {a.points[2 * i], a.points[2 * i + 1]};
    } else if (cmd == "footprint" && coords(3, 3)) {
        if (!choice(args[2], strokes, a.stroke) || a.stroke == Stroke::Line || a.points[2] < 0 ||
            a.points[2] > 1)
            return {bad, {}};
        a.verb = Verb::Footprint;
    } else if (cmd == "effect") {
        a.verb = Verb::Effect;
        if (n != 2 && !(n == 3 && choice(args[2], particles::fileOps, a.effect)))
            return {bad, {}};
    } else if (cmd == "particle") {
        using namespace particles;
        a.verb = Verb::Particle;
        auto& c = a.particle;
        auto id = [&] { return n >= 4 && number(args[3], c.id) && c.id && c.id <= INT32_MAX; };
        auto values = [&](size_t i, unsigned count) {
            if (!coords(i, count))
                return false;
            std::copy_n(a.points.begin(), count, c.value.begin());
            return true;
        };
        if (n == 2)
            c.op = Op::Status;
        else if (args[2] == "stage") {
            c.op = Op::Stage;
            if (n >= 4 && !choice(args[3], controls, c.control))
                return {bad, {}};
            if (c.control == Transport::Solo || (c.control == Transport::Status && n == 5)) {
                if (n != 5 || !number(args[4], c.id) || !c.id || c.id > INT32_MAX)
                    return {bad, {}};
            } else if (c.control == Transport::Camera) {
                if (!values(4, 3))
                    return {bad, {}};
            } else if (n > 4)
                return {bad, {}};
        } else if ((args[2] == "node" || args[2] == "link") &&
                   (n == 3 || (n == 4 && number(args[3], c.id))))
            c.op = args[2] == "node" ? Op::Node : Op::Link;
        else if (n == 3 && (args[2] == "undo" || args[2] == "redo"))
            c.op = args[2] == "undo" ? Op::Undo : Op::Redo;
        else if (args[2] == "add" && (n == 4 || n == 5) && choice(args[3], kinds, c.kind) &&
                 c.kind != Kind::Custom &&
                 (n == 4 || (number(args[4], c.to) && c.to && c.to <= INT32_MAX)))
            c.op = Op::Add;
        else if (!id())
            return {bad, {}};
        else if (args[2] == "motion") {
            c.op = Op::MotionProgram;
            if (n > 4 && !choice(args[4], motionNames, c.motion))
                return {bad, {}};
            if (c.motion >= Motion::Count ? !values(5, 1) : n > 5)
                return {bad, {}};
        } else if (n == 4 && args[2] == "select")
            c.op = Op::Select;
        else if (n == 4 && args[2] == "insert")
            c.op = Op::Insert;
        else if (n == 4 && args[2] == "remove")
            c.op = Op::Remove;
        else if (n == 4 && args[2] == "disconnect")
            c.op = Op::Disconnect;
        else if (n == 5 && args[2] == "connect" && number(args[4], c.to) && c.to &&
                 c.to <= INT32_MAX)
            c.op = Op::Connect;
        else if (args[2] == "move" && values(4, 2))
            c.op = Op::Move;
        else if (n >= 5 && args[2] == "param" && choice(args[4], properties, c.property)) {
            if (n == 5)
                c.op = Op::Read;
            else if (values(5, components(c.property)))
                c.op = Op::Set;
            else
                return {bad, {}};
        } else
            return {bad, {}};
    } else if (cmd == "scatter" && coords(2, 2)) {
        a.verb = Verb::Scatter;
    } else if (cmd == "graph" && n == 7 && args[2] == "control" && number(args[3], a.moveGraph) &&
               a.moveGraph && number(args[4], a.cursor) && a.cursor > 0 && a.cursor <= UINT32_MAX &&
               graphName(args[5], a.term) && (args[6] == "on" || args[6] == "off")) {
        a.verb = Verb::Graph;
        a.graphOp = args[6] == "on" ? Action::GraphOp::Expose : Action::GraphOp::Hide;
    } else if (cmd == "graph" && n == 7 && args[2] == "add" && number(args[3], a.moveGraph) &&
               a.moveGraph && graphName(args[4], a.term) && coords(5, 2) &&
               std::abs(a.points[0]) <= 1e6f && std::abs(a.points[1]) <= 1e6f) {
        a.verb = Verb::Graph;
        a.graphOp = Action::GraphOp::Add;
    } else if (cmd == "graph" && n == 7 && args[2] == "insert" && number(args[3], a.moveGraph) &&
               a.moveGraph && number(args[4], a.cursor) && a.cursor > 0 && a.cursor <= UINT32_MAX &&
               graphName(args[5], a.wire.input) && graphName(args[6], a.term)) {
        a.verb = Verb::Graph;
        a.graphOp = Action::GraphOp::Insert;
    } else if (cmd == "graph" && n == 5 && args[2] == "preview" && number(args[3], a.moveGraph) &&
               a.moveGraph && number(args[4], a.cursor) && a.cursor >= 0 && a.cursor <= INT32_MAX) {
        a.verb = Verb::Graph;
        a.graphOp = Action::GraphOp::Preview;
    } else if (cmd == "graph" && n == 6 && args[2] == "bundle" && number(args[3], a.moveGraph) &&
               a.moveGraph && number(args[4], a.cursor) && a.cursor > 0 && a.cursor <= UINT32_MAX &&
               graphName(args[5], a.term)) {
        a.verb = Verb::Graph;
        a.graphOp = Action::GraphOp::Bundle;
    } else if (cmd == "graph" && n == 7 && args[2] == "move" && number(args[3], a.moveGraph) &&
               a.moveGraph && number(args[4], a.cursor) && a.cursor > 0 && a.cursor <= UINT32_MAX &&
               coords(5, 2) && std::abs(a.points[0]) <= 1e6f && std::abs(a.points[1]) <= 1e6f) {
        a.verb = Verb::Graph;
        a.graphOp = Action::GraphOp::Move;
    } else if (cmd == "graph" && (n == 2 || (n == 3 && number(args[2], a.cursor) && a.cursor >= 0 &&
                                             a.cursor <= UINT32_MAX))) {
        a.verb = Verb::Graph;
    } else if (cmd == "prototype" && n >= 4 && n <= 7) {
        auto& r = a.prototype;
        if (!number(args[2], r.graph) || !r.graph || !number(args[3], r.node) || !r.node)
            return {bad, {}};
        if (n == 5 && args[4] == "add")
            r.op = PrototypeOp::Add;
        else if (n >= 5) {
            if (!number(args[4], r.row))
                return {bad, {}};
            if (n == 6 && args[5] == "remove")
                r.op = PrototypeOp::Remove;
            else if (n == 7 && coords(5, 2))
                r.op = PrototypeOp::Set;
            else if (n != 5)
                return {bad, {}};
        }
        a.verb = Verb::Prototype;
    } else if (cmd == "source" && n >= 4 && n <= 6) {
        auto& source = a.source;
        if (!number(args[2], source.graph) || !source.graph || !number(args[3], source.node) ||
            !source.node)
            return {bad, {}};
        if (n == 5 && args[4] == "scene")
            source.kind = SourceKind::Scene;
        else if (n == 5 && args[4] == "analytic")
            source.kind = SourceKind::Analytic;
        else if (n == 6 && args[4] == "group" && number(args[5], source.group) &&
                 source.group < INT32_MAX)
            source.kind = SourceKind::Group;
        else if (n != 4)
            return {bad, {}};
        a.verb = Verb::Source;
    } else if (cmd == "knob" && n >= 4 && n <= 8) {
        auto& k = a.knob;
        if (!number(args[2], k.graph) || !k.graph || !number(args[3], k.node) || !k.node ||
            (n > 4 && !graphName(args[4], k.name)) || (n > 5 && !coords(5, n - 5)))
            return {bad, {}};
        k.count = n > 5 ? unsigned(n - 5) : 0;
        a.verb = Verb::Knob;
    } else if (cmd == "wire" && n >= 5 && n <= 7) {
        auto& w = a.wire;
        if (!number(args[2], w.graph) || !w.graph || !number(args[3], w.to) || !w.to ||
            !graphName(args[4], w.input))
            return {bad, {}};
        if ((n == 6 && args[5] != "clear") ||
            (n == 7 && (!number(args[5], w.from) || !w.from || !graphName(args[6], w.output))))
            return {bad, {}};
        w.edit = n != 5;
        a.verb = Verb::Wire;
    } else if (cmd == "pin") {
        a.verb = Verb::Pin;
        if (n == 2)
            return {{}, a};
        if (args[2] == "clear" && n == 3)
            a.pin = Pin::Clear;
        else if (args[2] == "pick" && coords(3, 2, true))
            a.pin = Pin::Pick;
        else if (args[2] == "map" && coords(3, 3) && a.points[2] >= .00001f &&
                 a.points[2] <= 4096.f)
            a.pin = Pin::Map;
        else if (args[2] == "rejected" && n == 4 && number(args[3], a.cursor) && a.cursor >= 0 &&
                 a.cursor <= INT32_MAX)
            a.pin = Pin::Rejected;
        else if (args[2] == "value" && n == 4 && number(args[3], a.cursor) && a.cursor >= 0 &&
                 a.cursor < UINT32_MAX)
            a.pin = Pin::Value;
        else if (args[2] == "id" && n == 4 && args[3].size() == 32) {
            a.pin = Pin::Id;
            auto* start = args[3].data();
            for (auto& word : a.stable) {
                const auto [end, ec] = std::from_chars(start, start + 8, word, 16);
                if (ec != std::errc{} || end != start + 8)
                    return {bad, {}};
                start = end;
            }
        } else
            return {bad, {}};
    } else if (cmd == "nearby" && coords(2, 3) && a.points[2] > 0) {
        a.verb = Verb::Nearby;
    } else if (cmd == "terrain" && coords(2, 2)) {
        a.verb = Verb::Terrain;
    } else if (cmd == "canopy" && coords(2, 2)) {
        a.verb = Verb::Canopy;
    } else if (cmd == "canopy" && n == 5 && args[2] == "stand" && coords(3, 2)) {
        a.verb = Verb::CanopyStand;
    } else if (cmd == "ecotope" && n == 3 && number(args[2], a.cursor) && a.cursor >= 0) {
        a.verb = Verb::Ecotope;
    } else if (cmd == "ray" && coords(2, 2, true)) {
        a.verb = Verb::Ray;
    } else if (cmd == "children" && n == 4 && node() && number(args[3], a.cursor) &&
               a.cursor >= 0 && a.cursor < UINT32_MAX) {
        a.verb = Verb::Children;
    } else if (cmd == "selection" && n == 3 && number(args[2], a.cursor) && a.cursor >= 0 &&
               a.cursor <= UINT32_MAX) {
        a.verb = Verb::Selection;
    } else if (cmd == "screen" && (n == 2 || (n == 3 && node()))) {
        a.verb = Verb::Screen;
    } else if (cmd == "project" && coords(2, 3)) {
        a.verb = Verb::Project;
    } else if (cmd == "trace" && coords(2, 6)) {
        a.verb = Verb::Trace;
        if (a.points[3] == 0 && a.points[4] == 0 && a.points[5] == 0)
            return {bad, {}};
    } else if (cmd == "region" || cmd == "markers" || cmd == "pixels" || cmd == "box" ||
               cmd == "marquee") {
        if (cmd == "box") {
            if (!coords(3, 4) || !number(args[2], a.cursor) || a.cursor < 0 ||
                a.cursor > UINT32_MAX)
                return {bad, {}};
            a.verb = Verb::Box;
        } else if (cmd == "marquee") {
            if (!coords(3, 4) || (args[2] != "replace" && args[2] != "add"))
                return {bad, {}};
            a.verb = args[2] == "add" ? Verb::AddMarquee : Verb::Marquee;
        } else {
            if (!coords(2, 4))
                return {bad, {}};
            a.verb = cmd == "region"    ? Verb::Region
                     : cmd == "markers" ? Verb::Markers
                                        : Verb::Pixels;
        }
        if (a.points[0] < 0 || a.points[1] < 0 || a.points[2] > 1 || a.points[3] > 1 ||
            a.points[0] >= a.points[2] || a.points[1] >= a.points[3])
            return {bad, {}};
    } else if (cmd == "game") {
        a.verb = Verb::Game;
        if (n == 2 || (n == 3 && args[2] == "status"))
            a.game = GameOp::Status;
        else if (n == 3 && args[2] == "stop")
            a.game = GameOp::Stop;
        else if (n == 3 && args[2] == "restart")
            a.game = GameOp::Restart;
        else if (((n == 4 && args[2] == "play") || (n == 5 && args[2] == "replay")) &&
                 number(args[3], a.gameInstance) && a.gameInstance &&
                 a.gameInstance <= UINT32_MAX) {
            a.game = n == 4 ? GameOp::Play : GameOp::Replay;
            if (n == 5) {
                const Text hex = args[4];
                if (hex.empty() || hex.size() % 2 || hex.size() > 2 * a.recording.size())
                    return {bad, {}};
                for (size_t i = 0; i < hex.size(); i += 2) {
                    const char* start = hex.data() + i;
                    auto [end, ec] =
                        std::from_chars(start, start + 2, a.recording[a.recordingBytes++], 16);
                    if (ec != std::errc{} || end != start + 2)
                        return {bad, {}};
                }
            }
        } else
            return {bad, {}};
    } else if (cmd == "pacing" && (n == 2 || n == 4)) {
        a.verb = Verb::Pacing;
        if (n == 4) {
            a.present = presentation::Parse(args[2]);
            const auto fps = presentation::ParseLimit(args[3]);
            if (!a.present || !fps)
                return {bad, {}};
            a.maxFps = *fps;
        }
    } else if (cmd == "preview") {
        a.verb = Verb::Preview;
        if (n == 2)
            return {{}, a};
        if (n == 3 && args[2] == "passes")
            a.preview = PreviewSetting::Passes;
        else if (n == 3 && args[2] == "shadows")
            a.preview = PreviewSetting::Shadows;
        else if (args[2] == "shadows" && coords(4, 1) && a.points[0] >= 8 && a.points[0] <= 256) {
            a.preview = PreviewSetting::SetShadows;
            if (args[3] == "cascades")
                a.viewSwitch = 0;
            else if (args[3] == "camera")
                a.viewSwitch = 1;
            else if (args[3] == "feedback")
                a.viewSwitch = 2;
            else
                return {bad, {}};
        } else if (n == 3 && args[2] == "focus")
            a.preview = PreviewSetting::Focus;
        else if (args[2] == "focus" && coords(3, 3) && a.points[0] >= 0 && a.points[0] < 1 &&
                 a.points[1] >= 0 && a.points[1] < 1 && a.points[2] >= 0 && a.points[2] <= 64)
            a.preview = PreviewSetting::PickFocus;
        else if (args[2] == "lit" && coords(3, 1) && (a.points[0] == 0 || a.points[0] == 1)) {
            a.preview = PreviewSetting::Lit;
        } else if (args[2] == "pass" && coords(4, 1) && (a.points[0] == 0 || a.points[0] == 1)) {
            a.preview = PreviewSetting::Pass;
            while (a.viewSwitch < std::size(viewSwitches) &&
                   viewSwitches[a.viewSwitch].key != args[3])
                ++a.viewSwitch;
            if (a.viewSwitch == std::size(viewSwitches))
                return {bad, {}};
        } else if (args[2] == "placement_limit" && n == 4 && number(args[3], a.channelBit) &&
                   a.channelBit <= 40000) {
            a.preview = PreviewSetting::PlacementLimit;
        } else if (args[2] == "map_layer" && n == 4) {
            const int layer = ecotope::LayerIndex(args[3]);
            if (layer < 0)
                return {bad, {}};
            a.preview = PreviewSetting::MapLayer;
            a.viewSwitch = size_t(layer);
        } else if (args[2] == "matcap_water" && coords(3, 1) &&
                   (a.points[0] == 0 || a.points[0] == 1)) {
            a.preview = PreviewSetting::MatCapWater;
        } else if (args[2] == "quality" && coords(3, 2)) {
            a.preview = PreviewSetting::Quality;
            if ((a.points[0] != .5f && a.points[0] != .75f && a.points[0] != 1) ||
                (a.points[1] != 0 && a.points[1] != 1))
                return {bad, {}};
        } else if (args[2] == "matcap" && coords(4, 2) && choice(args[3], finishes, a.finish)) {
            a.preview = PreviewSetting::MatCap;
            if (a.points[0] < -180 || a.points[0] > 180 || a.points[1] < .5f || a.points[1] > 4)
                return {bad, {}};
        } else if (args[2] == "grid" && coords(3, 3)) {
            a.preview = PreviewSetting::Grid;
            if ((a.points[0] != 0 && a.points[0] != 1) || a.points[1] < .05f ||
                a.points[1] > 50.f || a.points[2] < 2 || a.points[2] > 512 ||
                std::floor(a.points[2]) != a.points[2])
                return {bad, {}};
        } else if (args[2] == "overlay" && coords(3, 1)) {
            a.preview = PreviewSetting::Overlay;
            if (a.points[0] != 0 && a.points[0] != 1)
                return {bad, {}};
        } else
            return {bad, {}};
    } else if (cmd == "thumbnail") {
        using Op = Action::ThumbnailOp;
        a.verb = Verb::Thumbnail;
        if (n == 3 && args[2] == "close")
            a.thumbnail = Op::Close;
        else if (n == 5 && projectGuid(args[3]) &&
                 (args[4] == "sphere" || args[4] == "cube" || args[4] == "plane")) {
            const bool plane = args[4] == "plane";
            const bool cube = args[4] == "cube";
            if (args[2] == "show")
                a.thumbnail = plane ? Op::Plane : cube ? Op::Cube : Op::Sphere;
            else if (args[2] == "save")
                a.thumbnail = plane ? Op::SavePlane : cube ? Op::SaveCube : Op::SaveSphere;
            else
                return {bad, {}};
            std::copy(args[3].begin(), args[3].end(), a.term.begin());
        } else if (n != 2)
            return {bad, {}};
    } else if (cmd == "levelpages") {
        if (!levelAction(args, n, a.level))
            return {bad, {}};
        a.verb = Verb::LevelPages;
    } else if (cmd == "memory" && (n == 2 || (n == 3 && args[2] == "uploads"))) {
        a.verb = Verb::Memory;
        a.uploadsOnly = n == 3;
    } else if (cmd == "gpu" && (n == 2 || n == 4)) {
        if (n == 4 && (!number(args[2], a.gpuFrame) || !a.gpuFrame || !number(args[3], a.cursor) ||
                       a.cursor < 0 || a.cursor > UINT32_MAX))
            return {bad, {}};
        a.verb = Verb::Gpu;
    } else if (cmd == "rayscene") {
        a.verb = Verb::RayScene;
        using Op = Action::RayOp;
        if (n == 3 && args[2] == "inspect")
            a.rayOp = Op::Status;
        else if (n == 3 && args[2] == "close")
            a.rayOp = Op::Close;
        else if (n == 3 && args[2] == "stats")
            a.rayOp = Op::Stats;
        else if (n == 3 && args[2] == "rebuild")
            a.rayOp = Op::Rebuild;
        else if (n == 3 && args[2] == "rebuild-crowns")
            a.rayOp = Op::RebuildCrowns;
        else if (n == 3 && args[2] == "graph")
            a.rayOp = Op::Graph;
        else if (n == 3 && args[2] == "ground")
            a.rayOp = Op::Ground;
        else if (n == 3 && args[2] == "rebuild-ground")
            a.rayOp = Op::RebuildGround;
        else if (n == 3 && args[2] == "save")
            a.rayOp = Op::Save;
        else if (n == 3 && args[2] == "load")
            a.rayOp = Op::Load;
        else if ((n == 6 || n == 7) && args[2] == "inspect") {
            a.rayOp = Op::Set;
            a.ray.view = RayInspection::index(RayInspection::views, args[3]);
            a.ray.cell = RayInspection::index(RayInspection::cells, args[4]);
            if (!number(args[5], a.ray.openings) || (n == 7 && !number(args[6], a.ray.radius)) ||
                !a.ray.valid())
                return {bad, {}};
        } else if (n != 2)
            return {bad, {}};
    } else if (cmd == "render" && n == 2) {
        a.verb = Verb::Render;
    } else if (cmd == "orient" && (n == 3 || n == 4)) {
        using namespace orientation;
        auto target = std::find(targets.begin(), targets.end(), args[2]);
        auto action = std::find(names.begin(), names.end(), n == 4 ? args[3] : Text("status"));
        if (target == targets.end() || action == names.end())
            return {bad, {}};
        a.verb = Verb::Orient;
        a.cameraTarget = Target(target - targets.begin());
        a.cameraCommand = Command(action - names.begin());
    } else if (cmd == "view" && (n == 2 || n == 3)) {
        a.verb = Verb::View;
        if (n == 3 && (!choice(args[2], views, a.view) || a.view > View::Baked))
            return {bad, {}};
    } else if (cmd == "clip" || cmd == "machine") {
        a.verb = cmd == "clip" ? Verb::Clip : Verb::Machine;
        if (!animationAction(args, n, a))
            return {bad, {}};
    } else if (cmd == "exchange" && n >= 2 && n <= 6) {
        a.verb = Verb::Exchange;
        if (n == 3 && args[2] == "review")
            a.exchange = ExchangeOp::Review;
        else if (n == 4 && args[2] == "review" && args[3] == "photoshop")
            a.exchange = ExchangeOp::ReviewPhotoshop;
        else if (n == 3 && args[2] == "copy")
            a.exchange = ExchangeOp::Copy;
        else if (n >= 4 && args[2] == "export" && (args[3] == "png" || args[3] == "tiff")) {
            a.exchange = ExchangeOp::Export;
            a.exchangeMetres = args[3] == "tiff";
            for (size_t i = 4; i < n; ++i) {
                if (args[i] == "all" && !a.exchangeMasks)
                    a.exchangeMasks = true;
                else if (args[i] == "flip" && !a.exchangeFlip)
                    a.exchangeFlip = true;
                else
                    return {bad, {}};
            }
        } else if (n != 2)
            return {bad, {}};
    } else if (cmd == "resolution" && n >= 2 && (n <= 4 || n == 7)) {
        a.verb = Verb::Resolution;
        if (n == 3 && args[2] == "saved")
            a.resolution = ResolutionOp::Saved;
        else if (n == 3 && args[2] == "assets")
            a.resolution = ResolutionOp::Assets;
        else if (n == 4 && args[2] == "channel" && number(args[3], a.cursor) && a.cursor >= 0)
            a.resolution = ResolutionOp::Channel;
        else if (n == 3 && args[2] == "copy")
            a.resolution = ResolutionOp::Copy;
        else if (n == 7 && args[2] == "resize" && number(args[3], a.gridSpacing) &&
                 std::isfinite(a.gridSpacing) && a.gridSpacing > 0 &&
                 number(args[4], a.gridWidth) && number(args[5], a.gridMask) &&
                 (args[6] == "adaptive" || args[6] == "nearest" || args[6] == "bilinear")) {
            a.gridFilter = args[6] == "nearest" ? 1u : args[6] == "bilinear" ? 2u : 0u;
            a.resolution = ResolutionOp::Resize;
        } else if (n == 4 && args[2] == "grid" && number(args[3], a.gridWidth) && a.gridWidth)
            a.resolution = ResolutionOp::Grid;
        else if (n == 4 && args[2] == "spacing" && number(args[3], a.gridSpacing) &&
                 std::isfinite(a.gridSpacing) && a.gridSpacing > 0)
            a.resolution = ResolutionOp::Spacing;
        else if (n == 4 && args[2] == "preset" && graphName(args[3], a.term))
            a.resolution = ResolutionOp::Preset;
        else if (n != 2)
            return {bad, {}};
    } else if (cmd == "pages") {
        a.verb = Verb::Pages;
        auto& p = a.plan;
        if (n == 2)
            a.pages = PageOp::Status;
        else if (n == 3 && args[2] == "pause")
            a.pages = PageOp::Pause;
        else if (n == 3 && args[2] == "resume")
            a.pages = PageOp::Resume;
        else if (n == 3 && args[2] == "refresh")
            a.pages = PageOp::Refresh;
        else if (n == 3 && args[2] == "export")
            a.pages = PageOp::Export;
        else if (n == 4 && args[2] == "hour" && coords(3, 1) && a.points[0] >= 0 &&
                 a.points[0] < 24)
            a.pages = PageOp::Hour;
        else if (n == 9 && (args[2] == "plan" || args[2] == "start")) {
            a.pages = args[2] == "plan" ? PageOp::Plan : PageOp::Start;
            constexpr std::array<Text, 5> areas{"pivot", "terrain", "pins", "volumes", "landscape"};
            if (!choice(args[3], areas, p.area) || !number(args[4], p.cascade) || p.cascade < 0 ||
                p.cascade > 3 || !number(args[5], p.radius) || p.radius < 0 || p.radius > 4 ||
                ((p.area == PageArea::Pins || p.area == PageArea::Volumes) && p.radius) ||
                (args[6] != "solar" && args[6] != "fixed") || !number(args[7], p.iterations) ||
                p.iterations < 1 || p.iterations > 64 || !number(args[8], p.budget) ||
                p.budget < 1 || p.budget > 1024)
                return {bad, {}};
            p.solar = args[6] == "solar";
        } else
            return {bad, {}};
    } else if (cmd == "vertex-paint") {
        a.verb = Verb::LayerPaint;
        using L = LayerOp;
        constexpr std::array<Text, 11> names{"status",
                                             "on",
                                             "off",
                                             "layer",
                                             "radius",
                                             "strength",
                                             "stroke",
                                             "undo",
                                             "redo",
                                             "revert",
                                             "save"};
        if (n > 2 && !choice(args[2], names, a.layerOp))
            return {bad, {}};
        if (a.layerOp == L::Layer) {
            if (n != 4 || !number(args[3], a.tipIndex) || a.tipIndex >= 4)
                return {bad, {}};
        } else if (a.layerOp == L::Radius || a.layerOp == L::Strength) {
            const auto upper = a.layerOp == L::Radius ? 5.f : 1.f;
            if (n != 4 || !number(args[3], a.points[0]) ||
                !(a.points[0] >= .01f && a.points[0] <= upper))
                return {bad, {}};
        } else if (a.layerOp == L::Stroke) {
            if (n < 4 || n - 3 > maxContacts)
                return {bad, {}};
            a.contactCount = n - 3;
            for (size_t i = 0; i < a.contactCount; ++i)
                if (!penContact(args[3 + i], a.contacts[i], true))
                    return {bad, {}};
        } else if (n > 3)
            return {bad, {}};
    } else if (cmd == "console") {
        a.verb = Verb::Console;
        if (n == 2)
            a.consoleOp = ConsoleOp::Status;
        else if (n == 3 && args[2] == "clear")
            a.consoleOp = ConsoleOp::Clear;
        else if (n == 4 && args[2] == "level" && choice(args[3], console::levels, a.consoleLevel))
            a.consoleOp = ConsoleOp::Level;
        else if ((n == 4 || n == 5) && args[2] == "next" && number(args[3], a.cursor) &&
                 a.cursor >= 0 && (n == 4 || choice(args[4], console::levels, a.consoleLevel))) {
            a.consoleOp = ConsoleOp::Next;
            a.consoleDefault = n == 4;
        } else
            return {bad, {}};
    } else if (cmd == "select-mode") {
        a.verb = Verb::SelectMode;
        constexpr std::array<Text, 5> modes{"status", "mesh", "face", "vertex", "cycle"};
        if (n != 2 && (n != 3 || !choice(args[2], modes, a.selection)))
            return {bad, {}};
    } else if (cmd == "notes") {
        a.verb = Verb::Notes;
        if (!noteAction(args, n, a))
            return {bad, {}};
    } else if (cmd == "lighting") {
        a.verb = Verb::Lighting;
        using L = Lighting;
        if (n == 2)
            a.lighting = L::Status;
        else if (n == 3) {
            constexpr std::pair<Text, L> choices[] = {{"point", L::Point},
                                                      {"spot", L::Spot},
                                                      {"lens", L::Lens},
                                                      {"off", L::Off},
                                                      {"cost", L::Cost},
                                                      {"affected", L::Affected},
                                                      {"compare", L::Compare},
                                                      {"visibility", L::Visibility},
                                                      {"pin", L::Pin},
                                                      {"clear", L::Clear},
                                                      {"paths", L::Paths},
                                                      {"performance", L::Performance}};
            for (auto& [key, op] : choices)
                if (args[2] == key)
                    a.lighting = op;
            if (a.lighting == L::Status)
                return {bad, {}};
        } else if (n == 4 && args[2] == "pass" && decodeLabel(args[3], a.term) &&
                   Text(a.term.data()) != "Frame")
            a.lighting = L::Performance;
        else if (n == 5 && args[2] == "tile" && number(args[3], a.tileX) &&
                 number(args[4], a.tileY))
            a.lighting = L::Tile;
        else if (n == 4 && args[2] == "faces") {
            uint32_t mask = 0;
            if (!number(args[3], mask) || mask > 63)
                return {bad, {}};
            a.lighting = L::ShadowFaces;
            a.points[0] = float(mask);
        } else if (n == 4 && coords(3, 1)) {
            const float x = a.points[0];
            if (args[2] == "range" && x >= 0 && x <= 500)
                a.lighting = L::Range;
            else if (args[2] == "bounce" && (x == 0 || x == 1))
                a.lighting = L::Bounce;
            else if (args[2] == "inner" && x >= 0 && x <= 89)
                a.lighting = L::Inner;
            else if (args[2] == "outer" && x >= 0 && x <= 89)
                a.lighting = L::Outer;
            else if (args[2] == "face" && x >= 0 && x <= 5 && x == std::floor(x))
                a.lighting = L::Face;
            else if (args[2] == "ceiling" && x >= 1 && x <= 96 && x == std::floor(x))
                a.lighting = L::Ceiling;
            else if (args[2] == "performance" && (x == 0 || x == 1)) {
                a.lighting = L::Performance;
                a.panelOpen = bool(x);
            } else if (args[2] == "overlay" && (x == 0 || x == 1))
                a.lighting = L::Overlay;
            else if (args[2] == "readback" && (x == 0 || x == 1))
                a.lighting = L::Readback;
            else if (args[2] == "glyphs" && (x == 0 || x == 1))
                a.lighting = L::Glyphs;
            else
                return {bad, {}};
        } else
            return {bad, {}};
    } else if (cmd == "probe") {
        a.verb = Verb::Probe;
        if (n == 2)
            a.probe = Probe::Status;
        else if (n == 3 && args[2] == "arm")
            a.probe = Probe::Arm;
        else if (n == 3 && args[2] == "off")
            a.probe = Probe::Off;
        else if (n == 3 && args[2] == "camera")
            a.probe = Probe::Camera;
        else if (n == 5 && args[2] == "place" && coords(3, 2, true))
            a.probe = Probe::Place;
        else if (n == 5 && args[2] == "set" && coords(3, 2) && a.points[0] >= 0 &&
                 a.points[0] <= 100 && a.points[1] >= .1f && a.points[1] <= 5000)
            a.probe = Probe::Set;
        else
            return {bad, {}};
    } else if (cmd == "map" && (n == 2 || n == 3)) {
        a.verb = Verb::Map;
        if (n == 3 && !choice(args[2], mapActions, a.map))
            return {bad, {}};
    } else if (cmd == "layout" && (n == 2 || n == 3)) {
        a.verb = Verb::Layout;
        if (n == 3) {
            if (args[2] == "single")
                a.layout = Layout::Single;
            else if (args[2] == "quad")
                a.layout = Layout::Quad;
            else if (args[2] == "light")
                a.layout = Layout::Light;
            else if (args[2] == "focus")
                a.layout = Layout::Focus;
            else if (args[2] == "panels")
                a.layout = Layout::Panels;
            else if (args[2] == "helpers-main")
                a.layout = Layout::HelpersMain;
            else if (args[2] == "helpers-all")
                a.layout = Layout::HelpersAll;
            else
                return {bad, {}};
        }
    } else if (cmd == "panel" && (n == 3 || n == 4)) {
        if (args[2].empty() || args[2].size() >= a.term.size() ||
            args[2].find_first_not_of("abcdefghijklmnopqrstuvwxyz_") != Text::npos)
            return {bad, {}};
        a.verb = Verb::Panel;
        std::copy(args[2].begin(), args[2].end(), a.term.begin());
        if (n == 4) {
            if (args[3] == "detach" || args[3] == "dock")
                a.separateWindow = args[3] == "detach";
            else if (args[3] == "show" || args[3] == "hide")
                a.panelOpen = args[3] == "show";
            else
                return {bad, {}};
        }
    } else if (cmd == "theme" && (n == 2 || n == 3)) {
        a.verb = Verb::Theme;
        if (n == 3) {
            const auto it = std::find(themeNames.begin(), themeNames.end(), args[2]);
            if (it == themeNames.end())
                return {bad, {}};
            a.theme = size_t(it - themeNames.begin());
        }
    } else if (cmd == "workspace" && (n == 2 || n == 3)) {
        a.verb = Verb::WorkspaceMode;
        if (n == 3) {
            const auto it = std::find(workspaceNames.begin(), workspaceNames.end(), args[2]);
            if (it == workspaceNames.end())
                return {bad, {}};
            a.workspace = Workspace(it - workspaceNames.begin());
        }
    } else if ((cmd == "resolve" || cmd == "openasset" || cmd == "openprefab") && n == 3) {
        if (!projectGuid(args[2]))
            return {bad, {}};
        a.verb = cmd == "resolve"      ? Verb::AssetId
                 : cmd == "openprefab" ? Verb::OpenPrefab
                                       : Verb::OpenAsset;
        std::copy(args[2].begin(), args[2].end(), a.term.begin());
    } else if (cmd == "asset" && n == 5 && args[3] == "text") {
        if (!number(args[2], a.cursor) || a.cursor < 0 || !decodeLabel(args[4], a.term) ||
            Text(a.term.data()).find_first_of("/\\") != Text::npos)
            return {bad, {}};
        a.verb = Verb::Asset;
    } else if (cmd == "asset" && n == 4) {
        if (!number(args[2], a.cursor) || a.cursor < 0 || args[3].size() >= a.term.size() ||
            !std::all_of(
                args[3].begin(),
                args[3].end(),
                [](char c) { return c > 32 && c < 127 && c != '/' && c != '\\'; }))
            return {bad, {}};
        a.verb = Verb::Asset;
        if (args[3] != "*")
            std::copy(args[3].begin(), args[3].end(), a.term.begin());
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
    if (!token.empty() && line.starts_with("v2 ")) {
        const auto body = line.substr(3);
        auto request = control(body, token, authorized);
        // Only accepted editor actions have a verb. Authentication and
        // rejected input never reach the editor trace.
        if (request.action) {
            const auto name = body.substr(0, body.find(' '));
            auto& dst = request.action->traceVerb;
            if (name.size() < dst.size())
                std::copy(name.begin(), name.end(), dst.begin());
        }
        return request;
    }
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
namespace {
// Match the four word order shown by the Placement Graph trace.
std::string stableId(const std::array<uint32_t, 4>& words) {
    char id[33];
    std::snprintf(id, sizeof(id), "%08x%08x%08x%08x", words[0], words[1], words[2], words[3]);
    return id;
}
std::string decimal(auto x) {
    char buf[32];
    auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), x);
    return ec == std::errc{} ? std::string(buf, p) : "invalid";
}
std::string vec(Triple t) {
    return decimal(t[0]) + "," + decimal(t[1]) + "," + decimal(t[2]);
}
std::string rowMix(const std::array<uint8_t, 4>& index, const std::array<uint8_t, 4>& weight) {
    std::string line;
    for (size_t i = 0; i < weight.size(); ++i) {
        if (!weight[i])
            continue;
        if (!line.empty())
            line += ",";
        line += std::to_string(index[i]) + ":" + std::to_string(weight[i]);
    }
    return line.empty() ? "none" : line;
}
std::string surface(Hit h) {
    if (h.surface == Surface::Miss)
        return "miss";
    if (h.surface == Surface::Terrain)
        return "terrain";
    return (h.surface == Surface::Mesh ? "mesh:" : "bounds:") + std::to_string(h.node);
}
std::string field(Text text, size_t limit, bool& truncated, size_t* consumed = nullptr) {
    const size_t initial = text.size();
    constexpr char digits[] = "0123456789ABCDEF";
    std::string result;
    while (!text.empty()) {
        const auto count = tour::utf8::scalarLength(text);
        const auto c = static_cast<unsigned char>(text.front());
        const bool quote = c <= 32 || c >= 127 || c == '%' || c == '=';
        if (!count || result.size() + (quote ? count * 3 : 1) > limit) {
            truncated = true;
            break;
        }
        if (quote) {
            for (unsigned char octet : text.substr(0, count)) {
                result += '%';
                result += digits[octet >> 4];
                result += digits[octet & 15];
            }
        } else
            result += char(c);
        text.remove_prefix(count);
    }
    if (consumed)
        *consumed = initial - text.size();
    return result;
}
} // namespace
static std::string displayName(uint64_t id) {
    bool truncated = false;
    return field(sessionName(id), 48, truncated);
}

std::string format(const Result& r) {
    if (r.error)
        return std::string("v2 error ") + r.error + "\n";
    std::string prefix = "v2 ok scene=" + std::to_string(r.scene);
    if (auto* w = std::get_if<WorkInfo>(&r.data)) {
        const auto mode = w->mode == WorkMode::Active       ? "active"
                          : w->mode == WorkMode::Background ? "background"
                                                            : "none";
        return prefix + " mode=" + mode + " session=" + decimal(w->session) +
               " project=" + decimal(w->project) + " cursor=" + decimal(w->cursor) +
               " name=" + displayName(w->session) + "\n";
    }
    if (auto* c = std::get_if<ChangeInfo>(&r.data))
        return prefix + " next=" + decimal(c->next) + " latest=" + decimal(c->latest) +
               " reset=" + std::to_string(c->reset) +
               " guid=" + (c->guid[0] ? c->guid.data() : "none") + " kind=" + c->kind +
               " source=" + c->source + " version=" + decimal(c->version) +
               " name=" + displayName(c->session) + "\n";
    if (auto* n = std::get_if<NotesInfo>(&r.data)) {
        auto line = prefix + " rev=" + decimal(n->revision);
        if (n->index < 0)
            return line + " total=" + decimal(n->total) + " dirty=" + decimal(int(n->dirty)) +
                   " conflict=" + decimal(int(n->conflict)) + "\n";
        if (n->kind >= noteKinds.size() || n->offset >= n->text.size() ||
            !tour::utf8::scalarLength(Text(n->text).substr(n->offset)))
            return "v2 error bad_offset\n";
        line += " index=" + decimal(n->index) + " kind=" + std::string(noteKinds[n->kind]) +
                " xyz=" + vec(n->position);
        // Keep the 256-byte response bound. next is a UTF-8 byte offset or zero at EOF.
        constexpr size_t suffix = sizeof(" next=384 text=\n") - 1;
        if (line.size() + suffix + 12 > maxReply)
            return "v2 error reply_too_long\n";
        size_t used = 0;
        bool more = false;
        auto chunk =
            field(Text(n->text).substr(n->offset), maxReply - line.size() - suffix, more, &used);
        return line + " next=" + decimal(more ? n->offset + used : 0) + " text=" + chunk + "\n";
    }
    if (auto* a = std::get_if<AnimationAssetInfo>(&r.data))
        return prefix + " version=" + decimal(a->version) + " cursor=" + decimal(a->cursor) +
               " takes=" + decimal(a->takes) + " cues=" + decimal(a->cues) +
               " duration=" + decimal(a->duration) + " fps=" + decimal(a->fps) + "\n";
    if (auto* info = std::get_if<PresetInfo>(&r.data)) {
        bool cut = false;
        const auto label = field(info->name.data(), 148, cut);
        return prefix + " tool=" + std::string(tools[size_t(r.tool)]) +
               " total=" + std::to_string(info->total) + " next=" + std::to_string(info->next) +
               " name=" + label + " truncated=" + std::to_string(cut) + "\n";
    }
    if (auto* t = std::get_if<TipInfo>(&r.data)) {
        if (t->gesture >= gestures.size() || t->profile >= profiles.size() ||
            t->alpha > shapes.size() || !t->operation)
            return "v2 error invalid_tip\n";
        return prefix + " tool=" + std::string(tools[size_t(r.tool)]) + " op=" + t->operation +
               " profile=" + std::string(profiles[t->profile]) +
               " alpha=" + (t->alpha == shapes.size() ? "image" : std::string(shapes[t->alpha])) +
               " pressure_strength=" + std::to_string(t->strength) +
               " pressure_radius=" + std::to_string(t->radius) +
               " follow=" + std::to_string(t->follow) + " invert=" + std::to_string(t->invert) +
               " texture=" + std::to_string(t->texture) + " focus=" + decimal(t->focus) +
               " angle=" + decimal(t->angle) + " depth=" + decimal(t->depth) +
               " imbed=" + decimal(t->imbed) + " gesture=" + std::string(gestures[t->gesture]) +
               "\n";
    }
    if (auto* c = std::get_if<ChannelInfo>(&r.data)) {
        auto line = prefix + " tool=channels layer=" + std::string(layers[size_t(c->layer)]) +
                    " mode=" + c->mode + " radius=" + decimal(c->radius) +
                    " flow=" + decimal(c->flow) + " hardness=" + decimal(c->hardness) +
                    " spacing=" + decimal(c->spacing) + " pitch=" + decimal(c->pitch) +
                    " max_radius=" + decimal(c->maxRadius) +
                    (c->target ? " target=" + decimal(*c->target) : "");
        if (c->layer == Channel::Ecotope || c->layer == Channel::Mix) {
            line += " row=";
            line += c->picked         ? "sampled"
                    : c->firstRow < 0 ? "foundation"
                                      : std::to_string(c->firstRow);
            if (c->secondRow >= 0)
                line += " second=" + std::to_string(c->secondRow) + " blend=" + decimal(c->blend);
        }
        return line + "\n";
    }
    if (auto* h = std::get_if<ChannelHistory>(&r.data))
        return prefix + " undo=" + std::to_string(h->undo) + " redo=" + std::to_string(h->redo) +
               " undo_bytes=" + std::to_string(h->undoBytes) +
               " redo_bytes=" + std::to_string(h->redoBytes) +
               " restore_bytes=" + std::to_string(h->restoreBytes) +
               " max_strokes=" + std::to_string(h->maxGestures) +
               " budget_bytes=" + std::to_string(h->budget) + "\n";
    if (auto* f = std::get_if<ChannelFilters>(&r.data))
        return prefix + " height=" + std::to_string(f->height) + " low=" + decimal(f->low) +
               " high=" + decimal(f->high) + " slope=" + std::to_string(f->slope) +
               " degrees=" + decimal(f->degrees) + " base=" + decimal(f->base) +
               " top=" + decimal(f->top) + "\n";
    if (auto* op = std::get_if<ChannelOperation>(&r.data)) {
        bool cut = op->truncated;
        const auto label = field(op->label.data(), 64, cut);
        return prefix + " channel=" + std::string(layers[size_t(op->channel)]) +
               " key=" + op->key.data() + " active=" + std::to_string(op->active) +
               " total=" + std::to_string(op->total) + " next=" + std::to_string(op->next) +
               " label=" + label + " truncated=" + std::to_string(cut) + "\n";
    }
    if (auto* t = std::get_if<ChannelTest>(&r.data))
        return prefix + " cell_x=" + decimal(t->x) + " cell_z=" + decimal(t->z) +
               " height=" + decimal(t->height) + " degrees=" + decimal(t->degrees) +
               " height_blocked=" + std::to_string(t->heightBlocked) +
               " slope_blocked=" + std::to_string(t->slopeBlocked) + "\n";
    if (auto* c = std::get_if<ChannelInputs>(&r.data))
        return prefix + " weights=" + vec(c->weights) + " targets=" + decimal(c->densityTarget) +
               "," + decimal(c->coverageTarget) + " foundation=" + vec(c->foundation) +
               " sampled=" + rowMix(c->index, c->weight) + "\n";
    if (auto* info = std::get_if<particles::FileInfo>(&r.data))
        return prefix + " guid=" + std::string(info->guid[0] ? info->guid.data() : "none") +
               " version=" + std::to_string(info->version) +
               " dirty=" + std::to_string(info->dirty) +
               " external=" + std::to_string(info->external) + "\n";
    if (auto* info = std::get_if<particles::Info>(&r.data)) {
        using namespace particles;
        const auto& c = info->request;
        const auto number = [](uint32_t x) { return std::to_string(x); };
        if (c.op == Op::Stage && c.control == Transport::Status && c.id) {
            const auto& gpu = info->gpu;
            constexpr std::string_view phases[]{"idle", "pending", "active", "retiring"};
            return prefix + " node=" + number(c.id) + " ready=" + number(info->stageReady) +
                   " measured=" + number(gpu.ready) + " requested=" + number(gpu.requested) +
                   " granted=" + number(gpu.granted) + " dropped=" + number(gpu.dropped) +
                   " expired=" + number(gpu.expired) + " sampled_tick=" + std::to_string(gpu.tick) +
                   " age_frames=" + std::to_string(gpu.age) +
                   " gpu_bytes=" + std::to_string(gpu.bytes) +
                   " capture=" + std::string(phases[std::min(gpu.capture, 3u)]) + "\n";
        }
        if (c.op == Op::Stage) {
            const auto& p = info->playback;
            return prefix + " stage=" + std::string(particles::modes.at(size_t(p.mode))) +
                   " solo=" + number(p.solo) + " playing=" + number(p.playing) +
                   " tick=" + number(p.tick) + " time=" + decimal(p.seconds) +
                   " camera=" + decimal(p.camera[0]) + "," + decimal(p.camera[1]) + "," +
                   decimal(p.camera[2]) + " ready=" + number(info->stageReady) + "\n";
        }
        if (c.op == Op::MotionProgram) {
            auto& m = info->motion;
            return prefix + " node=" + number(c.id) +
                   " motion=" + std::string(motionNames.at(size_t(m.kind))) +
                   " key=" + std::to_string(m.key) + " count=" + number(m.count) +
                   " seed=" + number(m.seed) + " life=" + decimal(m.life) +
                   " radius=" + decimal(m.radius) + " delay=" + decimal(m.delay) +
                   " settle=" + decimal(m.settle) + " offset=" + decimal(m.offset) +
                   " release=" + decimal(m.release) + " limit=" + decimal(m.limit) +
                   " strength=" + decimal(m.strength) + " changed=" + number(info->changed) + "\n";
        }
        if (c.op == Op::Link)
            return prefix + " link=" + number(c.id) + " from=" + number(info->from) +
                   " to=" + number(c.to) + " next=" + number(info->next) + "\n";
        if (c.op == Op::Read || c.op == Op::Set) {
            auto reply = prefix + " node=" + number(c.id) +
                         " param=" + std::string(properties.at(size_t(c.property))) +
                         " value=" + decimal(c.value[0]);
            for (unsigned i = 1; i < components(c.property); i++)
                reply += "," + decimal(c.value[i]);
            return reply + " changed=" + number(info->changed) + "\n";
        }
        if (c.op == Op::Node || c.op == Op::Move || c.op == Op::Insert || c.op == Op::Add)
            return prefix + " node=" + number(c.id) +
                   " type=" + std::string(kinds.at(size_t(c.kind))) + " xy=" + decimal(info->x) +
                   "," + decimal(info->y) + " next=" + number(info->next) +
                   " changed=" + number(info->changed) + "\n";
        static constexpr const char* states[] = {"idle", "ready", "empty", "limited", "failed"};
        return prefix + " nodes=" + number(info->nodes) + " links=" + number(info->links) +
               " selected=" + number(info->selected) + " undo=" + number(info->undo) +
               " redo=" + number(info->redo) + " preview=" + states[size_t(info->preview)] +
               " sprites=" + number(info->billboards) + " meshes=" + number(info->meshes) +
               " changed=" + number(info->changed) + "\n";
    }
    if (auto* q = std::get_if<GraphInfo>(&r.data)) {
        auto line = prefix + " graph=" + std::to_string(q->graph) +
                    " node=" + std::to_string(q->node) + " next=" + std::to_string(q->next) +
                    " preview=" + std::to_string(q->preview);
        if (!q->node)
            return line + "\n";
        // Only registered schema tokens cross this boundary, never user strings.
        return line + " xy=" + decimal(q->x) + "," + decimal(q->y) +
               " changed=" + std::to_string(q->changed) + " type=" + q->type +
               " inputs=" + q->inputs + " outputs=" + q->outputs + "\n";
    }
    if (auto* q = std::get_if<PrototypeInfo>(&r.data)) {
        const auto& p = q->request;
        return prefix + " graph=" + std::to_string(p.graph) + " node=" + std::to_string(p.node) +
               " rows=" + std::to_string(q->rows) + " row=" + std::to_string(p.row) +
               " weight=" + decimal(q->weight) + " radius=" + decimal(q->radius) +
               " changed=" + std::to_string(q->changed) + "\n";
    }
    if (auto* q = std::get_if<SourceInfo>(&r.data)) {
        const auto& s = q->source;
        auto line =
            prefix + " graph=" + std::to_string(s.graph) + " node=" + std::to_string(s.node);
        if (s.kind == SourceKind::Group)
            line += " source=group group=" + std::to_string(s.group);
        else
            line += s.kind == SourceKind::Scene ? " source=scene" : " source=analytic";
        return line + " available=" + std::to_string(q->available) +
               " changed=" + std::to_string(q->changed) + "\n";
    }
    if (auto* q = std::get_if<KnobInfo>(&r.data)) {
        const auto& k = q->knob;
        auto line =
            prefix + " graph=" + std::to_string(k.graph) + " node=" + std::to_string(k.node);
        if (!k.name[0])
            return line + " knobs=" + (q->names.empty() ? "none" : q->names) + "\n";
        line += " name=" + std::string(k.name.data()) + " type=" + q->type + " value=";
        for (size_t i = 0; i < k.count; ++i)
            line += (i ? "," : "") + decimal(q->values[i]);
        line += " step=" + decimal(q->step);
        if (q->min < q->max)
            line += " min=" + decimal(q->min) + " max=" + decimal(q->max);
        return line + " changed=" + std::to_string(q->changed) + "\n";
    }
    if (auto* q = std::get_if<WireInfo>(&r.data)) {
        const auto& w = q->wire;
        auto line = prefix + " graph=" + std::to_string(w.graph) + " to=" + std::to_string(w.to) +
                    " input=" + w.input.data() + " changed=" + std::to_string(q->changed);
        if (!w.from)
            return line + " from=none\n";
        return line + " from=" + std::to_string(w.from) + " output=" + w.output.data() + "\n";
    }
    if (auto* q = std::get_if<PinInfo>(&r.data)) {
        if (!q->stable)
            return prefix + " state=none\n";
        const auto id = " stable=" + stableId(*q->stable);
        if (q->rejected)
            return prefix + " state=rejected" + id + " index=" + std::to_string(q->index) +
                   " candidate=" + std::to_string(q->candidate) +
                   " density=" + decimal(q->density) + " threshold=" + decimal(q->threshold) +
                   " position=" + vec(q->position) + "\n";
        if (q->index < 0)
            return prefix + " state=missing" + id + "\n";
        return prefix + " state=ready" + id + " index=" + std::to_string(q->index) +
               " prototype=" + std::to_string(q->prototype) +
               " candidate=" + std::to_string(q->candidate) + " position=" + vec(q->position) +
               "\n";
    }
    if (auto* q = std::get_if<PinValue>(&r.data))
        return prefix + " stable=" + stableId(q->stable) + " slot=" + std::to_string(q->slot) +
               " total=" + std::to_string(q->total) + " node=" + std::to_string(q->node) +
               " value=" + decimal(q->value) + "\n";
    if (auto* q = std::get_if<NearbyInfo>(&r.data)) {
        auto line = prefix + " count=" + std::to_string(q->count) +
                    (q->limited ? " limited=1" : " limited=0");
        if (!q->count)
            return line + " nearest=none\n";
        return line + " nearest=" + std::to_string(q->index) + " stable=" + stableId(q->stable) +
               " prototype=" + std::to_string(q->prototype) +
               " candidate=" + std::to_string(q->candidate) + " position=" + vec(q->position) +
               "\n";
    }
    if (auto* s = std::get_if<ScatterInfo>(&r.data)) {
        auto line = prefix + " tile=" + std::to_string(s->x) + "," + std::to_string(s->z);
        if (s->outsidePreview)
            return line + " preview=outside mask=" + decimal(s->weight) + "\n";
        return line + (s->candidates ? " preview=ready" : " preview=empty") +
               " mask=" + decimal(s->weight) + " accepted=" + std::to_string(s->accepted) +
               " candidates=" + std::to_string(s->candidates) + "\n";
    }
    if (auto* b = std::get_if<BrushInfo>(&r.data)) {
        if (b->scatter)
            return prefix + " tool=scatter radius=" + decimal(b->radius) +
                   " strength=" + decimal(b->strength) + " spacing=" + decimal(b->spacing) + "\n";
        return prefix + " radius=" + decimal(b->radius) + " effective=" + decimal(b->effective) +
               " strength=" + decimal(b->strength) + " spacing=" + decimal(b->spacing) +
               " pitch=" + decimal(b->pitch) + " quantum=" + decimal(b->quantum) +
               " fit=" + std::to_string(b->fit) + " limited=" + std::to_string(b->limited) +
               " onion=" + std::to_string(b->onion) + "\n";
    }
    if (auto* px = std::get_if<PixelInfo>(&r.data)) {
        char hex[16];
        const auto end = std::to_chars(hex, hex + sizeof(hex), px->rgbHash, 16).ptr;
        return prefix + " frame=" + std::to_string(px->frame) +
               " view=" + std::string(views[size_t(px->view)]) + " terrain=" + px->terrain +
               " profile=" + px->profile + " scale=" + decimal(px->scale) +
               " origin=" + std::to_string(px->x) + "," + std::to_string(px->y) +
               " size=" + std::to_string(px->width) + "x" + std::to_string(px->height) +
               " min=" + vec(px->minimum) + " mean=" + vec(px->mean) + " max=" + vec(px->maximum) +
               " fnv=" + std::string(hex, end) + "\n";
    }
    if (auto* info = std::get_if<TextureInfo>(&r.data)) {
        constexpr const char* modes[] = {"off", "streaming", "coarse", "paused"};
        constexpr const char* names[] = {"base", "mr", "normal", "ao", "emissive", "cavity"};
        prefix += " frame=" + std::to_string(info->frame) + " node=" + std::to_string(info->node) +
                  " material=" +
                  (info->material == UINT32_MAX ? "none" : std::to_string(info->material)) +
                  " mode=" + modes[size_t(info->mode)];
        for (size_t i = 0; i < info->maps.size(); ++i) {
            const auto& map = info->maps[i];
            using State = TextureInfo::Map::State;
            prefix += std::string(" ") + names[i] + "=";
            if (map.state == State::Tracked)
                prefix += std::to_string(map.resident) + "/" + std::to_string(map.desired) + "/" +
                          std::to_string(map.levels);
            else
                prefix += map.state == State::None       ? "none"
                          : map.state == State::Unmapped ? "unmapped"
                                                         : "untracked";
        }
        return prefix + "\n";
    }
    if (auto* s = std::get_if<StudioInfo>(&r.data))
        return prefix + " " + s->fields + "\n";
    if (auto* s = std::get_if<AudioSourceInfo>(&r.data))
        return prefix + " node=" + std::to_string(s->node) + " volume=" + decimal(s->volume) +
               " spatial=" + std::to_string(s->spatial) +
               " play_on_load=" + std::to_string(s->playOnLoad) +
               " min_distance=" + decimal(s->minDistance) +
               " max_distance=" + decimal(s->maxDistance) + " slots=" + std::to_string(s->slots) +
               "\n";
    if (auto* f = std::get_if<NodeFlagsInfo>(&r.data))
        return prefix + " node=" + std::to_string(f->node) +
               " enabled=" + std::to_string(f->enabled) +
               " static=" + std::to_string(f->markedStatic) +
               " visible=" + std::to_string(f->visible) +
               " effective_static=" + std::to_string(f->effectiveStatic) +
               " local_enabled=" + std::to_string(f->localEnabled) +
               " local_static=" + std::to_string(f->localStatic) +
               " receive=" + std::to_string(f->receive) +
               " emit=" + (f->light ? std::to_string(f->emit) : "none") + "\n";
    if (auto* item = std::get_if<NodeInfo>(&r.data)) {
        const auto id = [](uint32_t n) { return n == UINT32_MAX ? "none" : std::to_string(n); };
        bool cut = item->truncated;
        auto line = prefix + " node=" + id(item->node) + " parent=" + id(item->parent) +
                    " mesh=" + std::to_string(item->mesh) +
                    " visible=" + std::to_string(item->visible) +
                    " selected=" + std::to_string(item->selected) + " ref=" + id(item->reference) +
                    " guid=" + (item->guid[0] ? item->guid.data() : "none") + " name=";
        const auto type = field(item->type.data(), 48, cut);
        const auto reserved = line.size() + type.size() + Text(" type= truncated=1\n").size();
        if (reserved > maxReply)
            return "v2 error reply_too_long\n";
        const auto name = field(item->name.data(), maxReply - reserved, cut);
        return line + name + " type=" + type + " truncated=" + std::to_string(cut) + "\n";
    }
    if (auto* t = std::get_if<TransformInfo>(&r.data))
        return prefix + " node=" + std::to_string(t->node) + " t=" + vec(t->translation) +
               " r=" + vec(t->rotation) + " s=" + vec(t->scale) + "\n";
    if (auto* m = std::get_if<MatrixInfo>(&r.data))
        return prefix + " node=" + std::to_string(m->node) + " x=" + vec(m->x) + " y=" + vec(m->y) +
               " z=" + vec(m->z) + " o=" + vec(m->origin) + "\n";
    if (auto* g = std::get_if<GroundInfo>(&r.data))
        return prefix + " node=" + std::to_string(g->node) + " anchor=" +
               (g->options.anchor == GroundAnchor::Contact ? "contact"
                : g->options.anchor == GroundAnchor::Base  ? "base"
                                                           : "origin") +
               " point=" + vec(g->point) + " height=" + decimal(g->height) +
               " gap=" + decimal(g->point[1] - g->height) + " span=" + decimal(g->span) +
               " normal=" + vec(g->normal) + " surface=" + (g->options.rawField ? "field" : "bed") +
               "\n";
    if (auto* p = std::get_if<PrefabInfo>(&r.data)) {
        auto cut = p->truncated;
        auto line =
            prefix + " index=" + std::to_string(p->index) + " layers=" + std::to_string(p->layers) +
            " rows=" + std::to_string(p->rows) + " edits=" + std::to_string(p->edits) +
            " pending=" + std::to_string(p->pending) + " layer=" + std::to_string(p->layer) +
            " source=" + field(p->source.data(), 192, cut);
        if (p->row) {
            line += " row=" + std::to_string(p->row) + " local=" + std::to_string(p->local) +
                    " node=" + std::to_string(p->node) +
                    " property=" + field(p->property.data(), 128, cut);
            line += " value=" + field(p->value.data(), 192, cut);
        }
        return line + " truncated=" + std::to_string(cut) + "\n";
    }
    if (auto* ref = std::get_if<ReferenceInfo>(&r.data)) {
        auto line = prefix + " count=" + std::to_string(ref->count) +
                    " pending=" + std::to_string(ref->pending);
        if (ref->index != UINT32_MAX) {
            auto cut = ref->truncated;
            const auto label = field(ref->name.data(), 320, cut);
            line +=
                " index=" + std::to_string(ref->index) +
                " anchor=" + (ref->anchor == UINT32_MAX ? "none" : std::to_string(ref->anchor)) +
                " root=" + std::to_string(ref->root) + " loaded=" + std::to_string(ref->loaded) +
                " local=" + std::to_string(ref->local) +
                " visible=" + std::to_string(ref->visible) + " name=" + label +
                " truncated=" + std::to_string(cut);
        }
        return line + "\n";
    }
    if (auto* g = std::get_if<GizmoInfo>(&r.data))
        return prefix + " mode=" + g->mode + " space=" + (g->local ? "local" : "world") +
               " axes=" + (g->localAxes ? "local" : "world") +
               " pivot=" + (g->bounds ? "bounds" : "node") +
               " active=" + std::to_string(g->active) +
               " selected_nodes=" + std::to_string(g->selected) +
               " primary=" + (g->primary == UINT32_MAX ? "none" : std::to_string(g->primary)) +
               " center=" + (g->primary == UINT32_MAX ? "none" : vec(g->center)) + "\n";
    if (auto* b = std::get_if<BoundsInfo>(&r.data)) {
        const auto scope = b->all                  ? "all"
                           : b->node == UINT32_MAX ? "selection"
                                                   : std::to_string(b->node);
        return prefix + " scope=" + scope + " min=" + vec(b->min) + " max=" + vec(b->max) + "\n";
    }
    if (auto* c = std::get_if<orientation::Lens>(&r.data))
        return prefix + " projection=" + (c->ortho ? "ortho" : "perspective") +
               " yaw=" + decimal(c->yaw) + " elevation=" + decimal(c->elevation) +
               " distance=" + decimal(c->distance) + " half_height=" + decimal(c->halfHeight) +
               "\n";
    if (auto* f = std::get_if<FrameInfo>(&r.data))
        return prefix + " target=" + vec(f->target) + " distance=" + decimal(f->distance) +
               " far=" + decimal(f->farClip) + " projection=" +
               (f->ortho ? "ortho half_height=" + decimal(f->halfHeight) : "perspective") + "\n";
    if (auto* f = std::get_if<ChannelFootprint>(&r.data)) {
        auto line =
            prefix + " radius=" + decimal(f->radius) + " predicted=" + std::to_string(f->changed) +
            " tiles=" + std::to_string(f->tiles) + " ecotope=" + std::to_string(f->ecotope) +
            " density=" + std::to_string(f->density) + " coverage=" + std::to_string(f->coverage) +
            " holes=" + std::to_string(f->holes) + " filled=" + std::to_string(f->filled) +
            " rgba=";
        for (size_t i = 0; i < f->mask.size(); ++i)
            line += (i ? "," : "") + std::to_string(f->mask[i]);
        return line + " mix=" + rowMix(f->index, f->weight) + "\n";
    }
    if (auto* f = std::get_if<FootprintInfo>(&r.data)) {
        const auto count = f->raised + f->lowered;
        auto line = prefix + " radius=" + decimal(f->radius) +
                    " predicted=" + std::to_string(count) + " raised=" + std::to_string(f->raised) +
                    " lowered=" + std::to_string(f->lowered) + " peak_up=" + decimal(f->peakUp) +
                    " peak_down=" + decimal(f->peakDown) + " bounds=";
        if (!count)
            return line + "none\n";
        return line + decimal(f->bounds[0]) + "," + decimal(f->bounds[1]) + "," +
               decimal(f->bounds[2]) + "," + decimal(f->bounds[3]) + "\n";
    }
    if (auto* c = std::get_if<CanopyInfo>(&r.data)) {
        // Both views include the stable ID so a client can join them without
        // relaxing the fixed 256-byte reply budget.
        auto line = prefix + " tile=" + decimal(c->tileX) + "," + decimal(c->tileZ) +
                    " cell=" + decimal(c->cell) + " stable=" + stableId(c->stable);
        if (c->standOnly)
            line += " channel=" + decimal(c->channel);
        else
            line += " xz=" + decimal(c->x) + "," + decimal(c->z) +
                    " density=" + decimal(c->density) + " threshold=" + decimal(c->threshold) +
                    " draw=" + decimal(c->draw);
        if (!c->accepted)
            return line + " accepted=0 reason=density\n";
        line += " accepted=1 species=" + decimal(c->species) + " scale=" + decimal(c->scale);
        if (!c->standOnly)
            return line + "\n";
        line += " stand_index=" + decimal(c->standIndex) + " stand=" + decimal(c->stand) +
                " tint=" + decimal(c->stand >> 24) + " tickets=";
        if (!(c->stand & 0x00ffffffu))
            return line + "uniform\n";
        for (uint32_t i = 0; i < c->speciesCount && i < 8; ++i)
            line += (i ? "," : "") + decimal((c->stand >> (3 * i)) & 7u);
        return line + "\n";
    }
    if (auto* t = std::get_if<TerrainInfo>(&r.data)) {
        auto line = prefix + " height=" + decimal(t->height) + " normal=" + vec(t->normal) +
                    " spacing=" + decimal(t->spacing) +
                    " source=" + (t->document ? "document" : "packed") + " rgba=";
        for (size_t i = 0; i < t->mask.size(); ++i)
            line += (i ? "," : "") + std::to_string(t->mask[i]);
        line += " packed=";
        for (size_t i = 0; i < t->packed.size(); ++i)
            line += (i ? "," : "") + std::to_string(t->packed[i]);
        line += " rows=" + std::to_string(t->rows) + " mix=";
        line += rowMix(t->index, t->weight);
        return line + "\n";
    }
    if (auto* e = std::get_if<EcotopeInfo>(&r.data)) {
        bool cut = e->truncated;
        auto name = field(e->name.data(), 100, cut);
        return prefix + " index=" + std::to_string(e->index) + " rows=" + std::to_string(e->rows) +
               " heath=" + std::to_string(e->heath) + " wetland=" + std::to_string(e->wetland) +
               " name=" + name + " truncated=" + std::to_string(cut) + "\n";
    }
    if (auto* s = std::get_if<ScreenInfo>(&r.data)) {
        auto line = prefix + " frame=" + std::to_string(s->frame) +
                    " view=" + std::string(views[size_t(s->view)]) +
                    " scope=" + (s->node == UINT32_MAX ? "selection" : std::to_string(s->node)) +
                    " source=" + (s->mesh ? "mesh" : "bounds") + " clip=" + s->clip;
        if (s->rect) {
            const auto& b = *s->rect;
            line += " rect=" + decimal(b[0]) + "," + decimal(b[1]) + "," + decimal(b[2]) + "," +
                    decimal(b[3]);
        }
        return line + "\n";
    }
    if (auto* p = std::get_if<ProjectionInfo>(&r.data)) {
        constexpr const char* labels[]{"inside", "outside", "behind", "near", "far"};
        auto line = prefix + " frame=" + std::to_string(p->frame) +
                    " view=" + std::string(views[size_t(p->view)]) +
                    " clip=" + labels[size_t(p->clip)];
        if (p->clip == ProjectionInfo::Clip::Inside)
            line += " uv=" + decimal(p->u) + "," + decimal(p->v) + " depth=" + decimal(p->depth);
        return line + "\n";
    }
    if (auto* ray = std::get_if<RayInfo>(&r.data))
        return prefix + " hit=" + surface(ray->hit) +
               (ray->hit.surface == Surface::Miss
                    ? ""
                    : " point=" + vec(ray->point) + " distance=" + decimal(ray->distance)) +
               "\n";
    if (auto* page = std::get_if<NodePage>(&r.data)) {
        auto line = prefix;
        if (page->parent) {
            line += " parent=" + std::to_string(*page->parent) +
                    " count=" + std::to_string(page->count);
        } else if (page->view) {
            line += " view=" + std::string(views[size_t(*page->view)]);
        } else {
            line += " primary=" + (r.primary == UINT32_MAX ? "none" : std::to_string(r.primary));
            if (page->order)
                line += " order=" + std::to_string(*page->order);
        }
        if (!page->parent)
            line += " total=" + std::to_string(page->total);
        line += " next=" + std::to_string(page->next) + " nodes=";
        if (!page->count)
            line += "none";
        for (size_t i = 0; i < std::min(page->count, page->nodes.size()); ++i) {
            if (i)
                line += ',';
            line += std::to_string(page->nodes[i]);
        }
        return line + "\n";
    }
    if (auto* m = std::get_if<MarkerInfo>(&r.data)) {
        return prefix + " view=" + std::string(views[size_t(m->view)]) +
               " accepted=" + std::to_string(m->accepted) + " shown=" + std::to_string(m->shown) +
               " limited=" + (m->limited ? "1" : "0") + " order=" + std::to_string(m->order) + "\n";
    }
    if (auto* region = std::get_if<RegionInfo>(&r.data)) {
        auto line =
            prefix + " view=" + std::string(views[size_t(region->view)]) + " grid=3x3 hits=";
        for (size_t i = 0; i < region->samples.size(); ++i) {
            if (i)
                line += ',';
            line += surface(region->samples[i]);
        }
        return line + "\n";
    }
    if (auto* v = std::get_if<GameInfo>(&r.data)) {
        auto line = prefix + " entry=" + v->entry + " active=" + std::to_string(v->active) +
                    " pending=" + std::to_string(v->pending) +
                    " instance=" + std::to_string(v->instance) +
                    " nodes=" + std::to_string(v->nodes) + " bytes=" + std::to_string(v->bytes) +
                    " message=";
        bool cut = false;
        return line + field(v->message.data(), maxReply - line.size() - 1, cut) + "\n";
    }
    if (auto* v = std::get_if<PacingInfo>(&r.data)) {
        if (v->requested >= presentation::names.size() || v->active >= presentation::names.size())
            return "v2 error invalid_mode\n";
        return prefix + " requested=" + std::string(presentation::names[v->requested]) +
               " active=" + std::string(presentation::names[v->active]) +
               " limit=" + std::to_string(v->limit) + " benchmark=" + std::to_string(v->benchmark) +
               " pending=" + std::to_string(v->pending) + "\n";
    }
    if (auto* v = std::get_if<ThumbnailInfo>(&r.data))
        return prefix + " open=" + std::to_string(v->open) +
               " material=" + (v->guid[0] ? v->guid.data() : "none") + " shape=" + v->shape +
               " ready=" + std::to_string(v->ready) + " save=" + v->save + "\n";
    if (auto* v = std::get_if<PreviewInfo>(&r.data)) {
        auto line = prefix;
        // Keep each independently queryable group within the wire reply budget.
        if (v->shadows) {
            const char* mode = v->shadowMode == 2   ? "feedback"
                               : v->shadowMode == 1 ? "camera"
                                                    : "cascades";
            return line + " shadows=" + mode + " page_m=" + decimal(v->pageMetres) + "\n";
        }
        if (v->focus)
            return line + " pending=" + std::to_string(v->focusPending) +
                   " miss=" + std::to_string(v->focusMiss) +
                   " dof=" + std::to_string(v->lit.focus) + " focus_m=" + decimal(v->focusMetres) +
                   " radius_px=" + decimal(v->blurPixels) + "\n";
        if (v->passes) {
            for (const auto& option : viewSwitches)
                line += " " + std::string(option.key) + "=" + std::to_string(v->lit.*option.field);
            return line + " placement_limit=" + std::to_string(v->lit.placementLimit) + "\n";
        }
        line += " matcap_water=" + std::to_string(v->water) + " map_layer=" + v->mapLayer;
        return line + " scale=" + decimal(v->scale) + " detail=" + std::to_string(v->detail) +
               " overlay=" + std::to_string(v->overlay) +
               " finish=" + std::string(finishes[size_t(v->finish)]) +
               " angle=" + decimal(v->angle) + " relief=" + decimal(v->relief) +
               " grid_visible=" + std::to_string(v->gridVisible) +
               " grid_cell=" + decimal(v->gridCell) +
               " grid_extent=" + std::to_string(v->gridExtent) + "\n";
    }
    if (auto* p = std::get_if<LevelInfo>(&r.data)) {
        const auto start = prefix + " busy=" + std::to_string(p->working);
        if (p->detail == LevelOp::GroupAt)
            return start + " review=" + decimal(p->review) + " x=" + decimal(p->x) +
                   " z=" + decimal(p->z) + " snapshot=" + decimal(p->snapshot) +
                   " generation=" + decimal(p->generation) + " before=" + decimal(p->beforeCount) +
                   " after=" + decimal(p->afterCount) + " changed=" + decimal(int(p->dirty)) + "\n";
        if (p->detail == LevelOp::Shelf || p->detail == LevelOp::ShelfAt) {
            auto result = start + " review=" + decimal(p->review) +
                          " count=" + decimal(p->shelfCount) +
                          " owner=" + (p->shelfOwner[0] ? p->shelfOwner.data() : "none") +
                          " attempt=" + (p->shelfAttempt[0] ? p->shelfAttempt.data() : "none");
            return result +
                   (p->detail == LevelOp::ShelfAt
                        ? std::string(" recipient=") +
                              (p->recipient[0] ? p->recipient.data() : "none")
                        : " pages=" + decimal(p->shelfSize)) +
                   "\n";
        }
        if (p->detail == LevelOp::Selection)
            return start + " workspace=" + (p->workspace[0] ? p->workspace.data() : "none") +
                   " attempt=" + (p->attempt[0] ? p->attempt.data() : "none") +
                   " x=" + std::to_string(p->x) + " z=" + std::to_string(p->z) +
                   " snapshot=" + std::to_string(p->snapshot) +
                   " dirty=" + std::to_string(p->dirty) +
                   " mergeable=" + std::to_string(p->mergeable) + "\n";
        if (p->detail == LevelOp::Placement)
            return start + " node=" + (p->node[0] ? p->node.data() : "none") +
                   " xyz=" + decimal(p->position[0]) + "," + decimal(p->position[1]) + "," +
                   decimal(p->position[2]) + " local=" + decimal(int(p->local)) +
                   " review=" + decimal(p->review) + " linked=" + decimal(p->linked) + "\n";
        if (p->detail == LevelOp::Service)
            return start + " connected=" + std::to_string(p->connected) +
                   " head=" + std::to_string(p->head) + " leases=" + std::to_string(p->leases) +
                   " fence=" + std::to_string(p->fence) +
                   " watching=" + std::to_string(p->watching) +
                   " notice=" + std::to_string(p->notice) + "\n";
        return start + " open=" + std::to_string(p->open) +
               " workspaces=" + std::to_string(p->workspaces) +
               " pages=" + std::to_string(p->pages) + " pending=" + std::to_string(p->pending) +
               " conflicts=" + std::to_string(p->conflicts) +
               " notices=" + std::to_string(p->notices) + " outcome=" + p->outcome + "\n";
    }
    if (auto* m = std::get_if<MemoryInfo>(&r.data)) {
        if (m->uploadsOnly)
            return prefix + " upload_frame=" + std::to_string(m->frameRings) +
                   " upload_compact=" + std::to_string(m->compactRings) +
                   " upload_large=" + std::to_string(m->largeRings) +
                   " upload_retiring=" + std::to_string(m->retiringRings) +
                   " bulk_initial=" + std::to_string(m->bulkInitial) +
                   " bulk_limit=" + std::to_string(m->bulkLimit) + "\n";
        return prefix + " profile=" + (m->editorProfile ? "editor" : "runtime") +
               " geometry=" + std::to_string(m->geometry) +
               " textures=" + std::to_string(m->textures) +
               " working_set=" + std::to_string(m->workingSet) +
               " capacity=" + std::to_string(m->capacity) + " budget=" + std::to_string(m->budget) +
               " usage=" + std::to_string(m->usage) + " streaming=" + std::to_string(m->streaming) +
               " resident=" + std::to_string(m->resident) + " full=" + std::to_string(m->full) +
               "\n";
    }
    if (auto* gpu = std::get_if<GpuInfo>(&r.data))
        return prefix + " frame=" + std::to_string(gpu->frame) +
               " read_at=" + std::to_string(gpu->readAt) +
               " view=" + std::string(views[size_t(gpu->view)]) + " profile=" + gpu->profile +
               " scale=" + decimal(gpu->scale) + " ms=" + decimal(gpu->ms) +
               " passes=" + std::to_string(gpu->passes) + "\n";
    if (auto* pass = std::get_if<GpuPassInfo>(&r.data)) {
        bool cut = pass->truncated;
        const auto label = field(pass->name.data(), 108, cut);
        return prefix + " frame=" + std::to_string(pass->frame) +
               " index=" + std::to_string(pass->index) + " ms=" + decimal(pass->ms) +
               " name=" + label + " truncated=" + std::to_string(cut) + "\n";
    }
    if (auto* v = std::get_if<RayInspectionInfo>(&r.data)) {
        const auto& q = v->requested;
        if (!q.valid() || v->cell < 0 || size_t(v->cell) >= RayInspection::cells.size())
            return "v2 error invalid_view\n";
        const auto generation = " generation=" + std::to_string(v->generation);
        if (v->groundOnly)
            return prefix + " open=" + decimal(unsigned(v->open)) +
                   " generation=" + std::to_string(v->groundGeneration) +
                   " tris=" + decimal(v->groundTriangles) +
                   " stale=" + decimal(unsigned(v->groundStale)) +
                   " failed=" + decimal(unsigned(v->groundFailed)) + "\n";
        if (v->statsOnly)
            return prefix + generation + " tile_x=" + decimal(v->x) + " tile_z=" + decimal(v->z) +
                   " stamps=" + decimal(v->stamps) + " tiles=" + decimal(v->tiles) +
                   " split=" + decimal(v->split) + " lower=" + decimal(v->lower) +
                   " upper=" + decimal(v->upper) + " holes=" + decimal(v->holes) +
                   " tris=" + decimal(v->triangles) + "\n";
        return prefix + " view=" + RayInspection::views[q.view] +
               " cell=" + RayInspection::cells[q.cell] + " openings=" + decimal(q.openings) +
               " open=" + decimal(unsigned(v->open)) + " active=" + decimal(unsigned(v->active)) +
               " radius=" + decimal(q.radius) + generation +
               " baked=" + RayInspection::cells[v->cell] +
               " baked_openings=" + decimal(v->openings) + " baked_radius=" + decimal(v->radius) +
               " pending=" + decimal(unsigned(v->pending)) +
               " unsaved=" + decimal(unsigned(v->unsaved)) +
               " failed=" + decimal(unsigned(v->failed)) +
               " fallback=" + decimal(unsigned(v->fallback)) + "\n";
    }
    if (auto* rt = std::get_if<RaySceneInfo>(&r.data))
        return prefix + " frame=" + std::to_string(rt->frame) +
               " supported=" + std::to_string(rt->supported) +
               " omm_supported=" + std::to_string(rt->micromaps) +
               " ready=" + std::to_string(rt->ready) +
               " world_rev=" + std::to_string(rt->worldRevision) +
               " texture_rev=" + std::to_string(rt->textureRevision) +
               " binding_rev=" + std::to_string(rt->bindingRevision) + "\n";
    if (auto* v = std::get_if<RenderInfo>(&r.data)) {
        auto line = prefix + " frame=" + std::to_string(v->frame) +
                    " view=" + std::string(views[size_t(v->view)]) + " terrain=" + v->terrain +
                    " profile=" + v->profile + " scale=" + decimal(v->scale) +
                    " target=" + std::to_string(v->width) + "x" + std::to_string(v->height) +
                    " enabled=";
        const auto append = [&](bool enabled, Text name) {
            if (enabled) {
                if (line.back() != '=')
                    line += ',';
                line += name;
            }
        };
        append(v->shadows, "csm");
        append(v->detail, "detail");
        append(v->placement, "placement");
        append(v->motion, "motion");
        append(v->bloom, "bloom");
        append(v->blur, "blur");
        append(v->dof, "dof");
        append(v->ssr, "ssr");
        append(v->fog, "fog");
        append(v->particles, "particles");
        if (line.back() == '=')
            line += "none";
        return line + "\n";
    }
    if (auto* v = std::get_if<ViewInfo>(&r.data)) {
        return prefix + " view=" + std::string(views[size_t(v->view)]) + " terrain=" + v->terrain +
               " viewport=" + std::to_string(v->width) + "x" + std::to_string(v->height) +
               " bloom=" + std::to_string(v->bloom) + " ssr=" + std::to_string(v->ssr) +
               " dof=" + std::to_string(v->dof) + " blur=" + std::to_string(v->blur) +
               " auto_exposure=" + std::to_string(v->autoExposure) +
               " ao=" + std::to_string(v->ao) + " aa=" + std::to_string(v->aa) +
               " tonemap=" + std::to_string(v->tonemap) + " ev=" + decimal(v->exposureEv) + "\n";
    }
    if (auto* t = std::get_if<TransitionInfo>(&r.data)) {
        bool cut = t->truncated;
        auto label = field(t->label.data(), 160, cut);
        return prefix + " transition=" + std::to_string(t->index) + " label=" + label +
               " truncated=" + std::to_string(cut) + "\n";
    }
    if (auto* t = std::get_if<TakeInfo>(&r.data)) {
        bool cut = t->truncated;
        auto line = prefix + " clip=" + std::to_string(t->index) +
                    " count=" + std::to_string(t->count) + " duration=" + decimal(t->duration) +
                    " fps=" + decimal(t->fps) + " tracks=" + std::to_string(t->tracks) +
                    " cues=" + std::to_string(t->cues) +
                    " playable=" + std::to_string(t->playable) + " name=";
        const size_t reserved = line.size() + Text(" truncated=1\n").size();
        if (reserved > maxReply)
            return "v2 error reply_too_long\n";
        auto name = field(t->name.data(), maxReply - reserved, cut);
        return line + name + " truncated=" + std::to_string(cut) + "\n";
    }
    if (auto* c = std::get_if<CueInfo>(&r.data)) {
        bool cut = c->truncated;
        auto tag = field(c->tag.data(), 135, cut);
        return prefix + " time=" + decimal(c->time) + " kind=" + (c->sound ? "sound" : "effect") +
               " tag=" + tag + " truncated=" + std::to_string(cut) + "\n";
    }
    if (auto* anim = std::get_if<AnimationInfo>(&r.data)) {
        if (anim->state[0]) {
            return prefix + " active=" + anim->state.data() +
                   " dirty=" + std::to_string(anim->dirty) +
                   " states=" + std::to_string(anim->states) +
                   " params=" + std::to_string(anim->parameters) +
                   " transitions=" + std::to_string(anim->transitions) +
                   " guid=" + (anim->guid[0] ? anim->guid.data() : "none") +
                   " clip=" + (anim->clip == UINT32_MAX ? "none" : std::to_string(anim->clip)) +
                   "\n";
        }
        return prefix + " clip=" + std::to_string(anim->clip) +
               " tracks=" + std::to_string(anim->tracks) + " cues=" + std::to_string(anim->cues) +
               " time=" + decimal(anim->seconds) + " playing=" + std::to_string(anim->playing) +
               " loop=" + std::to_string(anim->loop) + " pose=" + std::to_string(anim->pose) +
               " dirty=" + std::to_string(anim->dirty) + " follow=" + std::to_string(anim->follow) +
               " rate=" + decimal(anim->rate) + " morphs=" + std::to_string(anim->morphs) +
               " track=" + std::to_string(anim->track) + " begin=" + decimal(anim->begin) +
               " end=" + decimal(anim->end) + "\n";
    }
    if (auto* v = std::get_if<ExchangeInfo>(&r.data)) {
        auto line = prefix + " job=" + v->job + " id=" + (v->folderId.empty() ? "-" : v->folderId);
        if (!v->asset.empty())
            return line + " asset=" + v->asset + " scene_asset=" + v->sceneAsset + "\n";
        return line + " tiles=" + std::to_string(v->tiles) +
               " height=" + std::to_string(v->height) + " masks=" + std::to_string(v->masks) + "\n";
    }
    if (auto* v = std::get_if<ResolutionInfo>(&r.data)) {
        if (v->channel) {
            const auto& c = *v->channel;
            bool cut = false;
            auto line = prefix + " count=" + decimal(v->channelCount) + " id=" + c.id +
                        " width=" + decimal(c.width) + " cooked=" + decimal(c.cooked) +
                        " tpm=" + decimal(c.density(c.width)) +
                        " cooked_tpm=" + decimal(c.density(c.cooked)) +
                        " packing=" + field(c.packing, 48, cut) +
                        " precision=" + field(c.precision, 30, cut);
            if (line.size() + 16 >= maxReply || cut)
                return "v2 error response_too_large\n";
            auto name = field(c.name, maxReply - line.size() - 16, cut);
            return line + (cut ? " cut=1 name=" : " cut=0 name=") + name + "\n";
        }
        auto line = prefix + " source=" + decimal(v->source) +
                    " source_pitch=" + decimal(v->sourcePitch) + " width=" + decimal(v->width) +
                    " pitch=" + decimal(v->pitch) + " metres=" + decimal(v->world) +
                    " target_metres=" + decimal(v->targetMetres) +
                    " masks=" + decimal(v->maskWidth) + " filter=" + v->filter +
                    " cooked=" + decimal(v->cooked) + " dirty=" + std::to_string(v->dirty) +
                    " job=" + v->job;
        constexpr const char* names[] = {
            "world", "height", "ecotope", "density", "coverage", "nav"};
        for (size_t i = 0; i < v->divisors.size(); ++i)
            line += " " + std::string(names[i]) + "=" + decimal(v->divisors[i]);
        if (!v->terrain.empty())
            return prefix + " job=" + v->job + " asset=" + v->terrain +
                   " scene_asset=" + v->sceneAsset + "\n";
        return line + "\n";
    }
    if (auto* v = std::get_if<PageInfo>(&r.data)) {
        if (!v->folder.empty())
            return prefix + " published=" + std::to_string(v->published) + " folder=" + v->folder +
                   "\n";
        return prefix + " pages=" + std::to_string(v->count) + " add=" + std::to_string(v->added) +
               " slots=" + std::to_string(v->slots) + " bytes=" + std::to_string(v->bytes) +
               " keys=" + std::to_string(v->keys) + " clear=" + std::to_string(v->weather[0]) +
               " storm=" + std::to_string(v->weather[1]) +
               " heavy=" + std::to_string(v->weather[2]) +
               " total=" + std::to_string(v->registered) +
               " pending=" + std::to_string(v->pending) +
               " published=" + std::to_string(v->published) + " key=" + std::to_string(v->key) +
               " running=" + std::to_string(v->running) + " rt=" + std::to_string(v->ready) +
               " hour=" + decimal(v->hour) + " issue=" + (v->issue ? v->issue : "none") + "\n";
    }
    if (auto* v = std::get_if<ProbeInfo>(&r.data)) {
        auto line = prefix + " armed=" + std::to_string(v->armed) +
                    " count=" + std::to_string(v->count) + " lift=" + decimal(v->lift) +
                    " radius=" + decimal(v->radius);
        if (v->selected != UINT32_MAX)
            line += " selected=" + std::to_string(v->selected) + " position=" + vec(v->position) +
                    " influence=" + decimal(v->influence);
        return line + "\n";
    }
    if (auto* v = std::get_if<LayerInfo>(&r.data))
        return prefix + " on=" + decimal(int(v->on)) + " layer=" + decimal(v->layer) +
               " radius=" + std::to_string(v->radius) + " strength=" + std::to_string(v->strength) +
               " changed=" + decimal(v->changed) + " undo=" + decimal(v->undo) +
               " redo=" + decimal(v->redo) + " dirty=" + decimal(int(v->dirty)) + "\n";
    if (auto* v = std::get_if<ConsoleInfo>(&r.data)) {
        auto line = prefix + " level=" + std::string(console::name(v->level)) +
                    " first=" + decimal(v->first) + " last=" + decimal(v->last);
        if (!v->query)
            return line + " shown=" + decimal(v->shown) + " retained=" + decimal(v->retained) +
                   "\n";
        line += " id=" + decimal(v->id);
        bool truncated = false;
        auto escaped = field(v->text, 255 - line.size() - 12, truncated);
        return line + " cut=" + (truncated ? "1" : "0") + " text=" + escaped + "\n";
    }
    if (auto* v = std::get_if<SelectionInfo>(&r.data)) {
        constexpr const char* names[] = {"status", "mesh", "face", "vertex", "cycle"};
        return prefix + " mode=" + names[int(v->selection)] + "\n";
    }
    if (auto* v = std::get_if<LightingInfo>(&r.data)) {
        const auto id = [](uint32_t x) {
            return x == UINT32_MAX ? std::string("none") : decimal(x);
        };
        auto line = prefix + " view=" + v->view + " node=" + id(v->node) + " type=" + v->type;
        using L = Lighting;
        line += " readback=" + decimal(unsigned(v->readback));
        if (v->op == L::Status || v->op == L::Bounce)
            line += " bounce=" + decimal(unsigned(v->ddgiBounce));
        if (v->type == "point" &&
            (v->op == L::Status || v->op == L::Point || v->op == L::ShadowFaces))
            line += " faces=" + decimal(v->shadowFaces);
        if (v->op == L::Bounce || v->op == L::ShadowFaces)
            return line + "\n";
        if (v->op == L::Lens || v->op == L::Face) {
            line += " dual=" + decimal(unsigned(v->dual)) +
                    " valid=" + decimal(unsigned(v->valid)) + " face=" + decimal(v->face);
            if (v->valid)
                line += " eye=" + vec(v->eye) + " forward=" + vec(v->forward) +
                        " fov=" + decimal(v->fov);
            return line + "\n";
        }
        if (v->op == L::Paths) {
            line += " frame=" + decimal(v->frame);
            if (!v->frame)
                return line + " paths=unavailable\n";
            auto counts =
                [&](std::string name, tour::ProceduralPaths::Count count, const char* other) {
                    line += " " + name + "_mesh=" + decimal(count.mesh) + " " + name + other +
                            decimal(count.fallback);
                };
            counts("trees", v->paths.trees, "_indexed=");
            counts("cards", v->paths.cards, "_indexed=");
            counts("opaque", v->paths.opaque, "_indexed=");
            counts("scatter", v->paths.scatter, "_vertex=");
            return line + "\n";
        }
        if (v->op == L::Performance) {
            line += " enabled=" + decimal(unsigned(v->detailed)) + " frame=" + decimal(v->frame) +
                    " samples=" + decimal(v->samples);
            const std::string timer = v->passTiming ? " pass" : " gpu";
            if (!v->samples)
                return line + timer + "=unavailable\n";
            return line + timer + "_p50=" + decimal(v->gpuMedian) + timer +
                   "_p95=" + decimal(v->gpuP95) + "\n";
        }
        if (v->op == L::Point || v->op == L::Spot || v->op == L::Range || v->op == L::Inner ||
            v->op == L::Outer)
            return line + " range=" + decimal(v->range) + " inner=" + decimal(v->inner) +
                   " outer=" + decimal(v->outer) + "\n";
        line += " frame=" + decimal(v->frame) + " sorted=" + id(v->sorted);
        if (v->op == L::Tile)
            return line + " approximate=" + decimal(v->approximate) +
                   " accurate=" + decimal(v->accurate) + " final=" + decimal(v->final) +
                   " difference=" + decimal(int(v->approximate) - int(v->accurate)) + " member=" +
                   (v->sorted == UINT32_MAX ? "na"
                    : v->member             ? "yes"
                                            : "no") +
                   "\n";
        if (!v->frame)
            return line + "\n";
        line += " size=" + decimal(v->width) + "x" + decimal(v->height) +
                " tiles=" + decimal(v->tiles) + " pairs=" + decimal(v->pairs) +
                " p95=" + decimal(v->p95) + " peak=" + decimal(v->peak);
        if (v->sorted != UINT32_MAX)
            line += " affected=" + decimal(v->affected) + " overlap=" + decimal(v->overlap);
        if (v->baseline)
            line += " baseline=" + decimal(v->baseline) + " added=" + decimal(v->added) +
                    " removed=" + decimal(v->removed) + " retained=" + decimal(v->retained);
        return line + "\n";
    }
    if (auto* v = std::get_if<LayoutInfo>(&r.data))
        return prefix + " layout=" +
               (v->light  ? "light"
                : v->quad ? "quad"
                          : "single") +
               " panels=" + std::to_string(v->panels) + " active=" + std::to_string(v->active) +
               " helpers=" + (v->helpersMain ? "main" : "all") + "\n";
    if (auto* m = std::get_if<MapInfo>(&r.data))
        return prefix + " visible=" + std::to_string(m->visible) +
               " source=" + (m->channels ? "channels" : "scene") +
               " terrain=" + std::to_string(m->terrain) + " follow=" + std::to_string(m->follow) +
               " pending=" + std::to_string(m->pending) + " tool=" + m->tool +
               " x=" + decimal(m->x) + " z=" + decimal(m->z) + " scale=" + decimal(m->scale) +
               (m->channels ? " opacity=" + decimal(m->opacity) : "") + "\n";
    if (auto* p = std::get_if<PanelInfo>(&r.data))
        return prefix + " panel=" + p->key + " open=" + std::to_string(p->open) +
               " visible=" + std::to_string(p->visible) + " pending=" + std::to_string(p->pending) +
               " separate=" + std::to_string(p->separate) + "\n";
    if (auto* t = std::get_if<ThemeInfo>(&r.data))
        return prefix + " theme=" + std::string(themeNames.at(t->index)) +
               " icons=" + std::to_string(t->loaded) + " total=" + std::to_string(t->total) + "\n";
    if (auto* w = std::get_if<WorkspaceInfo>(&r.data)) {
        return prefix + " workspace=" + std::string(workspaceNames[size_t(w->mode)]) +
               " world=" + std::to_string(w->world) + " prefab=" + std::to_string(w->prefab) +
               " graph_dirty=" + std::to_string(w->graphDirty) +
               " asset=" + (w->selected[0] ? w->selected.data() : "none") + "\n";
    }
    if (auto* asset = std::get_if<AssetInfo>(&r.data)) {
        auto line = prefix + " next=" + std::to_string(asset->next);
        if (!asset->guid[0])
            return line + " guid=none\n";
        bool cut = asset->truncated;
        auto kind = field(asset->kind.data(), 24, cut);
        auto name = field(asset->name.data(), 100, cut);
        return line + " guid=" + asset->guid.data() + " kind=" + kind + " name=" + name +
               " truncated=" + std::to_string(cut) + "\n";
    }
    return prefix + " selected_nodes=" + std::to_string(r.selected) +
           " primary=" + (r.primary == UINT32_MAX ? "none" : std::to_string(r.primary)) +
           " inspector=" + r.inspector + " tool=" + std::string(tools[size_t(r.tool)]) +
           " tour_undo=" + std::to_string(r.undo) + " tour_redo=" + std::to_string(r.redo) +
           " heights=" + std::to_string(r.heights) + " stamps=" + std::to_string(r.stamps) +
           " masks=" + std::to_string(r.masks) + " tour_dirty=" + std::to_string(r.tourDirty) +
           (r.changed ? " changed=" + std::to_string(*r.changed) : "") +
           (r.raised && r.changed ? " raised=" + std::to_string(*r.raised) +
                                        " lowered=" + std::to_string(*r.changed - *r.raised)
                                  : "") +
           "\n";
}

Sample Bridge::read() {
    std::lock_guard lock(mutex);
    return sample;
}
void Bridge::publish(Status status,
                     std::optional<Result> result,
                     Time now,
                     std::optional<Result> clipResult) {
    // Only the editor thread writes completed. Preserve both replies if the
    // socket worker owns the lock during this publication.
    if (result)
        live.completed = std::move(result);
    if (clipResult)
        clip.completed = std::move(clipResult);
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock)
        return;
    sample = {sample.number + 1, now, status};
    for (auto* s : {&live, &clip}) {
        if (!s->completed)
            continue;
        if (s->executing && s->executing == s->ticket) {
            const auto& a = s->pending;
            if (!s->completed->error && a.verb == Verb::Start && a.mode == WorkMode::Active)
                active = a.session;
            if (a.session && active == a.session) {
                idleUntil = now + workIdle;
                if (a.verb == Verb::End && !s->completed->error)
                    active = 0;
            }
            s->reply = std::move(s->completed);
        }
        s->executing = 0;
        s->completed.reset();
    }
}
uint64_t Bridge::submit(const Action& action, Time now) {
    std::lock_guard lock(mutex);
    auto& s = action.verb == Verb::AnimationAsset ? clip : live;
    if (s.ticket || s.executing)
        return 0;
    s.ticket = ++next;
    s.pending = action;
    s.deadline = now + 5s;
    return s.ticket;
}
void Bridge::cancelLocked(uint64_t id) {
    if (!id)
        return;
    for (auto* s : {&live, &clip}) {
        if (s->ticket == id) {
            s->ticket = 0;
            s->reply.reset();
        }
    }
}
void Bridge::cancel(uint64_t id) {
    std::lock_guard lock(mutex);
    cancelLocked(id);
}
void Bridge::disconnect(uint64_t session, uint64_t id) {
    std::lock_guard lock(mutex);
    if (session && active == session)
        active = 0;
    cancelLocked(id);
}

std::optional<Action> Bridge::take(Time now, bool interrupt) {
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock)
        return {};
    if (active && (interrupt || now >= idleUntil))
        active = 0;
    // Start at most one action per frame in ticket order. A running clip
    // parse never blocks a user takeover or a request on the live editor.
    auto& s = clip.ready(now) && (!live.ready(now) || clip.ticket < live.ticket) ? clip : live;
    if (!s.ready(now))
        return {};
    if (s.pending.mode == WorkMode::Active && s.pending.verb != Verb::Start &&
        s.pending.session != active) {
        s.reply = Result{"work_lost"};
        return {};
    }
    s.executing = s.ticket;
    return s.pending;
}
std::optional<Result> Bridge::receive(uint64_t id, Time now) {
    std::lock_guard lock(mutex);
    auto& s = clip.ticket == id ? clip : live;
    if (!id || s.ticket != id)
        return Result{"cancelled"};
    if (!s.executing && !s.reply && now >= s.deadline)
        s.reply = Result{"timeout"};
    if (!s.reply)
        return {};
    auto result = std::move(s.reply);
    s.reply.reset();
    s.ticket = 0;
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
           std::memchr(input.data(), '\n', used);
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
const char* Client::prepare(Action& a, uint64_t owner) const {
    a.session = session;
    if (mode == WorkMode::Active && owner != session)
        return "work_lost"; // reconnect explicitly, never continue unlocked
    if (a.verb == Verb::Start) {
        if (mode != WorkMode::None)
            return "already_started";
        if (!session)
            return "not_ready";
        return a.mode == WorkMode::Active && owner ? "locked" : nullptr;
    }
    a.mode = mode;
    a.project = project;
    if (a.verb == Verb::End)
        return mode == WorkMode::None ? "no_work" : nullptr;
    if (a.verb == Verb::State)
        return nullptr;
    if (mode == WorkMode::Background) {
        if (a.verb != Verb::Asset && a.verb != Verb::AssetId && a.verb != Verb::Changes &&
            a.verb != Verb::AnimationAsset)
            return "background_only";
    } else {
        if (owner && owner != session)
            return "locked";
        if (a.verb == Verb::AnimationAsset)
            return "background_required";
    }
    return nullptr;
}

bool Client::parse(Bridge& bridge, Text token, Time now, unsigned& lines) {
    if (ticket) {
        if (auto r = bridge.receive(ticket, now)) {
            ticket = 0;
            if (const auto* work = std::get_if<WorkInfo>(&r->data); work && !r->error) {
                mode = work->mode;
                project = work->project;
            }
            append(format(*r), now);
        }
    }
    while (used) {
        const auto* lf = static_cast<const char*>(std::memchr(input.data(), '\n', used));
        const size_t count = lf ? size_t(lf - input.data()) : used;
        // Long gestures are allowed only after authentication. Check the
        // prefix of this line, even for partial reads or pipelined input.
        const Text line(input.data(), count);
        if (count > maxLine) {
            const bool path = line.starts_with("v2 paint ") || line.starts_with("v2 stroke ");
            // 127 bytes can expand to 381 percent-encoded characters.
            const bool preset = line.starts_with("v2 brush ") && count <= 448 &&
                                line.find(" preset ") != Text::npos;
            const bool search =
                line.starts_with("v2 asset ") && count <= 256 && line.find(" text ") != Text::npos;
            const bool animation = line.starts_with("v2 anim ") && count <= 896;
            const bool note = line.starts_with("v2 notes ") && count <= 1408;
            if (!authorized || count > maxBrushLine ||
                !(path || preset || search || animation || note))
                return false;
        }
        if (!lf) {
            if (!partial)
                partial = now;
            break;
        }
        if (!lines || ticket || output.size() - (end - offset) < maxReply)
            break;
        --lines;
        partial.reset();
        const auto sample = line.starts_with("v1 editor.status") ? bridge.read() : Sample{};
        auto request = decode(line, sample, now, token, authorized);
        if (authorized && preferName) {
            if (request.affinity)
                session = preferName(*request.affinity);
            preferName = {};
        }
        if (!authorized && mode != WorkMode::None)
            return false;
        if (request.action) {
            const auto owner = bridge.owner();
            if (request.action->verb == Verb::Work) {
                const auto scope = mode == WorkMode::Background ? "background"
                                   : mode != WorkMode::Active   ? "none"
                                   : session == owner           ? "active"
                                                                : "lost";
                append(std::string("v2 ok mode=") + scope + " session=" + decimal(session) +
                           " owner=" + decimal(owner) + " name=" + displayName(session) +
                           " owner_name=" + displayName(owner) + "\n",
                       now);
            } else if (const auto* error = prepare(*request.action, owner))
                append(std::string("v2 error ") + error + "\n", now);
            else if (!(ticket = bridge.submit(*request.action, now)))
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
