// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <cmath>

namespace tour {

// Live, per-view settings. Game code may change these on the frame thread
// before rendering. The detail provider owns its authored geometry budget.
class WorldRendererSettings {
  public:
    [[nodiscard]] float DetailRadius() const noexcept {
        return detailRadius_;
    }
    // Horizontal distance in metres. Zero disables optional detail.
    bool SetDetailRadius(float metres) noexcept {
        if (!std::isfinite(metres) || metres < 0.0f)
            return false;
        detailRadius_ = metres;
        return true;
    }

  private:
    float detailRadius_ = 100.0f;
};

} // namespace tour
