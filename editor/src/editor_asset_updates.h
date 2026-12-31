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
    uint64_t next{}, latest{}, version{};
    std::array<char, 33> guid{};
    const char* kind = "none";
    const char* source = "none";
    bool reset{};
    uint64_t session{};
};
class AssetUpdates {
  public:
    enum class Kind { Animation, Graph, Effect, Texture, Asset };
    enum class Source { Editor, Background, Watcher };
    // Opaque revision of the complete animation or graph source, including comments.
    static uint64_t revision(std::string_view bytes) {
        uint64_t version = 14695981039346656037ull;
        for (unsigned char c : bytes)
            version = (version ^ c) * 1099511628211ull;
        return version;
    }
    uint64_t cursor() const {
        return last;
    }
    size_t size() const {
        return size_t(std::min<uint64_t>(last, changes.size()));
    }
    AssetChange newest(size_t index) const {
        return after(index < size() ? last - 1 - index : last);
    }
    bool publish(std::string_view guid,
                 Kind kind,
                 Source source,
                 uint64_t version = 0,
                 uint64_t session = 0) {
        if (guid.size() != 32)
            return false;
        // A self-save can return via the settled watcher much later. Compare
        // only the latest revision of this GUID so undoing a change still emits.
        if (source == Source::Watcher && version) {
            for (size_t i = 0; i < changes.size() && i < last; ++i) {
                const auto& prior = changes[(last - 1 - i) % changes.size()];
                if (guid != prior.guid.data())
                    continue;
                if (prior.version == version)
                    return false;
                break;
            }
        }
        auto& event = changes[last % changes.size()];
        event.next = ++last;
        std::copy(guid.begin(), guid.end(), event.guid.begin());
        event.kind = kind == Kind::Animation ? "animation"
                     : kind == Kind::Graph   ? "graph"
                     : kind == Kind::Effect  ? "effect"
                     : kind == Kind::Texture ? "texture"
                                             : "asset";
        event.version = version;
        event.session = session;
        event.source = source == Source::Background ? "background"
                       : source == Source::Watcher  ? "watcher"
                                                    : "editor";
        return true;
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
