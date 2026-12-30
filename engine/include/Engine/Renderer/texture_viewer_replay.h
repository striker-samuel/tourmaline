// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <optional>

namespace tour {
// Reproduce the close-button frame: the image has already contributed
// ImGui draw data when the selection is released, before submission.
class TextureViewerReplay {
  public:
    enum class Action { None, Open, Select, Drop, Skip };

    void Arm(std::optional<uint32_t> start) {
        start_ = start.value_or(0);
        phase_ = start ? Phase::Opening : Phase::Inactive;
    }

    Action BeforePreview(uint64_t frame) {
        if (phase_ == Phase::Opening && frame >= start_) {
            phase_ = Phase::Selecting;
            return Action::Open;
        }
        if (phase_ == Phase::Selecting && frame >= start_ + 2) {
            phase_ = Phase::Displaying;
            return Action::Select;
        }
        return Action::None;
    }

    Action AfterPreview(uint64_t frame, bool referenced) {
        if (phase_ != Phase::Displaying || frame < start_ + 8)
            return Action::None;
        phase_ = Phase::Inactive;
        return referenced ? Action::Drop : Action::Skip;
    }

  private:
    enum class Phase { Inactive, Opening, Selecting, Displaying };
    uint64_t start_ = 0;
    Phase phase_ = Phase::Inactive;
};
} // namespace tour
