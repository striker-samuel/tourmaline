// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include <cstddef>
#include <cstdint>
#include <glm/vec4.hpp>
#include <span>
#include <vector>

namespace tour {
struct World;

// Reflections only need a tightly packed rejection test for unchanged draws.
// Never retain a mesh pointer, a visibility result or a list of winning draws.
// A changed camera, clip plane or draw budget can expose previously unseen rows.
class PlanarDrawBounds {
  public:
    struct Key {
        const World* world = nullptr;
        uint64_t topology{}, transforms{}, bounds{}, residency{}, charts{};
        size_t drawCount{};
        bool operator==(const Key&) const = default;
    };

    // Delay allocation until consecutive captures agree. A moving or streaming
    // scene keeps the live walk without constantly rebuilding a large array.
    // The negative radius also covers untouched rows past the last draw cap.
    std::span<glm::vec4> Begin(Key key) {
        if (key != key_) {
            key_ = key;
            spheres_.clear();
            return {};
        }
        if (key.drawCount < 4096)
            return {};
        if (spheres_.empty())
            spheres_.resize(key.drawCount, glm::vec4(0.f, 0.f, 0.f, -1.f));
        return spheres_;
    }

  private:
    Key key_;
    std::vector<glm::vec4> spheres_;
};
} // namespace tour
