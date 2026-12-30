// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: LicenseRef-Tourmaline-Community-1.0

#pragma once

#include <cstddef>
#include <cstdint>

namespace app::audio {

enum class Operation { Post, Switch, Parameter, Stop };
enum class Outcome { Accepted, Inactive, InvalidFade, NoRoute, UnknownSwitch,
                     InvalidInput, UnknownControl };
enum class Playback { Unknown, Inactive, Stopped, Playing };

// A game-thread decision, never proof of audibility. Copy borrowed names
// into the record so temporary strings and failed lookups remain inspectable.
struct TraceEntry {
    uint64_t serial = 0;
    Operation operation{};
    Outcome outcome{};
    char name[64]{};
    char value[64]{};
    bool truncated = false;
    uint32_t cue = UINT32_MAX;
    float fadeSeconds = 0;
    float input = 0;
    uint32_t writes = 0;
};

// One optional ring per emitter. No locks, callbacks or mixer-thread work.
// Copy records out by age so callers cannot hold a recycled slot.
class EventTrace {
  public:
    static constexpr size_t capacity = 64;
    uint64_t total() const { return total_; }
    uint64_t rejected() const { return rejected_; }
    size_t size() const { return total_ < capacity ? size_t(total_) : capacity; }

    bool read(size_t age, TraceEntry& out) const {
        if (age >= size())
            return false;
        out = entries_[(total_ - 1 - age) % capacity];
        return true;
    }

    TraceEntry& record(Operation op, Outcome result, const char* name = nullptr,
                       const char* value = nullptr) {
        auto& e = entries_[total_ % capacity];
        e = TraceEntry{};
        e.serial = ++total_;
        e.operation = op;
        e.outcome = result;
        if (result != Outcome::Accepted)
            ++rejected_;
        e.truncated = copy(e.name, name);
        e.truncated |= copy(e.value, value);
        return e;
    }

  private:
    template<size_t N>
    static bool copy(char (&out)[N], const char* in) {
        if (!in)
            return false;
        size_t i = 0;
        for (; i + 1 < N && in[i]; ++i)
            out[i] = in[i];
        out[i] = '\0';
        return in[i] != '\0';
    }

    TraceEntry entries_[capacity]{};
    uint64_t total_ = 0;
    uint64_t rejected_ = 0;
};

} // namespace app::audio
