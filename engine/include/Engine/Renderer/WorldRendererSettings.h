// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Renderer/texture_warmup.h>
#include <Engine/Scene/atmosphere_settings.h>
#include <Engine/Scene/day_night.h>
#include <Engine/Scene/water_settings.h>
#include <cmath>

namespace tour {

// Live, per-view settings. Game code may change these on the frame thread
// before rendering. The detail provider owns its authored geometry budget.
class WorldRendererSettings {
  public:
    WaterSettings& Water() noexcept {
        return water_;
    }
    const WaterSettings& Water() const noexcept {
        return water_;
    }
    AtmosphereSettings& Atmosphere() noexcept {
        return atmosphere_;
    }
    const AtmosphereSettings& Atmosphere() const noexcept {
        return atmosphere_;
    }

    // With blendProbes enabled bind a day/night GI pair once. The clock
    // controls its alpha in all views without changing either binding.
    daynight::Settings& TimeOfDay() noexcept {
        return clock_;
    }
    const daynight::Settings& TimeOfDay() const noexcept {
        return clock_;
    }

    // Zero fits distant terrain (half the median radius, at least 128 m).
    bool SetDiffuseProbeSpacing(float metres) noexcept {
        if (!std::isfinite(metres) || metres < 0 || metres > 4096 || (metres > 0 && metres < 0.25f))
            return false;
        diffuseProbeSpacing_ = metres;
        return true;
    }
    float DiffuseProbeSpacing() const noexcept {
        return diffuseProbeSpacing_;
    }
    void SetDiffuseProbesEnabled(bool on) noexcept {
        diffuseProbes_ = on;
    }
    bool DiffuseProbesEnabled() const noexcept {
        return diffuseProbes_;
    }

    // Enable one camera-following DDGI cascade independently of terrain SH9.
    // The explicit DDGI lighting mode still requests both cascades.
    void SetNearDdgiEnabled(bool on) noexcept {
        nearDdgi_ = on;
    }
    bool NearDdgiEnabled() const noexcept {
        return nearDdgi_;
    }

    // Diffuse sky fill outside DDGI coverage. Does not change the sky
    // traced on ray misses or the specular environment.
    void SetDdgiSkyFallback(bool enabled) noexcept {
        ddgiSkyFallback_ = enabled;
    }
    bool DdgiSkyFallback() const noexcept {
        return ddgiSkyFallback_;
    }

    // Artistic compression of dark diffuse GI. Zero retains linear transport.
    bool SetDdgiShadowLift(float amount) noexcept {
        if (!std::isfinite(amount) || amount < 0.f || amount > 1.f)
            return false;
        ddgiShadowLift_ = amount;
        return true;
    }
    float DdgiShadowLift() const noexcept {
        return ddgiShadowLift_;
    }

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
    WaterSettings water_{};
    AtmosphereSettings atmosphere_{};
    daynight::Settings clock_{};
    TextureWarmup warmup_{};
    float diffuseProbeSpacing_ = 0;
    bool diffuseProbes_ = true;
    bool nearDdgi_ = true;
    bool ddgiSkyFallback_ = true;
    float ddgiShadowLift_ = 0.0f;
    float detailRadius_ = 100.0f;
};

} // namespace tour
