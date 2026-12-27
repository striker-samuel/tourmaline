// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>

namespace editor {
// Project-local, editor-thread invalidations. Identity stays in assets.db.
// Slow readers must re-query the registry after a gap, never infer deletions.
struct AssetChange {
    uint64_t next{}, latest{};
    std::array<char, 33> guid{};
    const char* kind = "none";
    const char* source = "none";
    bool reset{};
};
class AssetUpdates {
  public:
    enum class Kind { Animation, Graph, Asset };
    uint64_t cursor() const {
        return last;
    }
    void publish(std::string_view guid, Kind kind, bool background) {
        if (guid.size() != 32)
            return;
        auto& event = changes[last % changes.size()];
        event.next = ++last;
        std::copy(guid.begin(), guid.end(), event.guid.begin());
        event.kind = kind == Kind::Animation ? "animation"
                     : kind == Kind::Graph   ? "graph"
                                             : "asset";
        event.source = background ? "background" : "editor";
    }
    AssetChange after(uint64_t cursor) const {
        AssetChange event;
        event.reset = cursor > last || last - cursor > changes.size();
        if (!event.reset && cursor < last)
            event = changes[cursor % changes.size()];
        else
            event.next = last;
        event.latest = last;
        return event;
    }

  private:
    uint64_t last{};
    std::array<AssetChange, 128> changes{};
};
} // namespace editor
