// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Asset/world_notes.h>

namespace smvk::project {
// A review explicitly freezes saved notes. Normal builds never call this helper.
inline bool ReadReviewNotes(const std::filesystem::path& path, tour::notes::List& saved,
                            std::string& payload) {
    if (!tour::notes::load(path, saved) || saved.empty())
        return false;
    payload = tour::notes::serialize(saved);
    return payload.size() <= tour::notes::maxBytes;
}
} // namespace smvk::project
