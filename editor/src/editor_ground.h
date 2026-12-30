// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace editor {

enum class GroundAnchor : uint8_t { Origin, Base, Contact };
struct GroundOptions {
    GroundAnchor anchor = GroundAnchor::Origin;
    bool rawField = false;
};

// One budget for all roots in a gesture. Reject oversized selections
// before applying any transforms, never approximate a partial contact.
struct ContactBudget {
    size_t nodes = 4096;
    size_t vertices = 65536;
    size_t indices = 393216;
    std::vector<uint8_t> seen;

    // Static triangle lists only. An unused vertex below the model must
    // not lift the object. Shared corners only need one height sample.
    template <class Inspect>
    const char* Visit(size_t count, std::span<const uint32_t> list, Inspect inspect) {
        if (!count || (list.empty() ? count : list.size()) % 3)
            return "invalid_geometry";
        if (count > vertices || list.size() > indices)
            return "contact_limit";
        vertices -= count;
        indices -= list.size();
        if (list.empty()) {
            for (size_t i = 0; i < count; ++i)
                if (auto error = inspect(i))
                    return error;
        } else {
            seen.assign(count, 0);
            for (const auto i : list) {
                if (i >= count)
                    return "invalid_geometry";
                if (seen[i])
                    continue;
                seen[i] = 1;
                if (auto error = inspect(i))
                    return error;
            }
        }
        return nullptr;
    }
};

} // namespace editor
