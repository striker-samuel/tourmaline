// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Renderer/texture_warmup.h>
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

    // Supply an unjittered world-to-clip matrix (Vulkan depth 0..w) before
    // rendering. budgetMs limits extra CPU work per frame. A decode/upload
    // already started can finish over budget. Normal streaming has priority.
    bool WarmTextureStreaming(const glm::mat4& viewProjection,
                              float budgetMs,
                              uint32_t frames = 1) noexcept {
        return warmup_.Start(viewProjection, budgetMs, frames);
    }
    bool WarmTextureStreaming(const glm::mat4& view,
                              const glm::mat4& projection,
                              float budgetMs,
                              uint32_t frames = 1) noexcept {
        return WarmTextureStreaming(projection * view, budgetMs, frames);
    }
    void CancelTextureWarmup() noexcept {
        warmup_.framesLeft = 0;
    }
    [[nodiscard]] uint32_t TextureWarmupFramesLeft() const noexcept {
        return warmup_.framesLeft;
    }

  private:
    friend class WorldRenderer;
    TextureWarmup warmup_{};
    float detailRadius_ = 100.0f;
};

} // namespace tour
