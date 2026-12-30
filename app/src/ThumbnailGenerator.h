// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <Engine/Rendergraph/renderer.h>
#include <vector>

namespace tour {
struct Material;
}

namespace app {

// One reusable material target per generator. Destroy after pending GPU work
// completes, before destroying the graph or context. Render thread only.
class ThumbnailGenerator {
  public:
    enum class Primitive { Sphere, Cube, Plane };
    static constexpr uint32_t Size = 256;

    ThumbnailGenerator() = default;
    ~ThumbnailGenerator();
    ThumbnailGenerator(const ThumbnailGenerator&) = delete;
    ThumbnailGenerator& operator=(const ThumbnailGenerator&) = delete;

    // Lazy setup allows a UI to register the view before recording its first frame.
    bool Prepare(smvk::ResourceManager& context, smvk::RenderGraph& graph);
    smvk::ImageViewHandle View() const {
        return m_matBallView;
    }

    // After Prepare, append once per frame before sampling View(). Material
    // texture indices must belong to this context. Lighting is scene-independent.
    bool Record(const tour::Material& material, Primitive primitive = Primitive::Sphere);

    // After submitting and completing that frame, optionally download tightly
    // packed sRGB RGBA8 pixels. Live previews never need a CPU copy.
    bool Readback(std::vector<uint8_t>& pixels) const;

  private:
    smvk::ResourceManager* m_context = nullptr;
    smvk::RenderGraph* m_rendergraph = nullptr;
    bool m_matBallReady = false;
    bool m_recorded = false;
    smvk::Holder<smvk::ImageHandle> m_matBallImage;
    smvk::Holder<smvk::ImageViewHandle> m_matBallView;
    smvk::LogicalImageViewHandle m_matBallLogical{};
    smvk::Holder<smvk::BufferHandle> m_matBallSphereVB;
    smvk::Holder<smvk::BufferHandle> m_matBallSphereIB;
    smvk::Holder<smvk::BufferHandle> m_matBallSkyVB;
    smvk::Holder<smvk::BufferHandle> m_matBallCubeVB;
    smvk::Holder<smvk::BufferHandle> m_matBallCubeIB;
    uint32_t m_matBallCubeIdx = 0;
    uint32_t m_matBallSphereIdx = 0;
    smvk::Holder<smvk::ShaderModuleHandle> m_matBallVsModule;
    smvk::Holder<smvk::ShaderModuleHandle> m_matBallFsModule;
    smvk::ShaderProgram m_matBallProgram;
    glm::mat4 m_matBallViewProj{1.0f};
    glm::vec3 m_matBallEye{0.0f};
};

} // namespace app
