// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/RHI/swapchain.h>
#include <Engine/Renderer/Renderer.h>
#include <Engine/Renderer/renderview.h>
#include <Engine/Rendergraph/rendergraph.h>
#include <Engine/WorldFields/SurfaceCompression.h>

namespace tour {
// Each renderer imports the shared physical field into its own frame graph.
// The field is an independent opaque mesh. It never duplicates GPU Scene
// instances or mutates the static mesh heaps.
class SurfaceCompressionGpu {
  public:
    enum class Pass { Depth, Gbuffer, Main, Shadow, Velocity, Reflection };
    bool Prepare(smvk::ResourceManager&,
                 smvk::RenderGraph&,
                 smvk::Framebuffer&,
                 SurfaceCompression*,
                 const smvk::ShaderProgram& lit,
                 const smvk::ShaderProgram& gbuffer,
                 const smvk::ShaderProgram& reflection,
                 const smvk::RenderView& mainView,
                 bool compatible,
                 bool historyValid,
                 bool castShadows);
    void Hint(smvk::RenderPass&, Pass) const;
    void Draw(smvk::CommandBuffer&, const IRenderer::PushConstants&, Pass, smvk::MSAASettings = {});
    bool Active() const {
        return active_;
    }
    bool HasStorage() const {
        return bool(storage_);
    }
    bool Visible() const {
        return visible_;
    }
    bool Intersects(const smvk::RenderView& view, bool shadow = false) const;
    uint64_t ShadowRevision() const {
        return shadowRevision_;
    }
    bool ShadowChanged() const {
        return shadowChanged_;
    }
    bool NeedsMotion() const {
        return changed_ || !previousValid_;
    }
    bool ReadDepths(smvk::ResourceManager&, std::span<float>) const;

  private:
    void ReleaseImports(smvk::RenderGraph&);
    bool InitPrograms(smvk::ResourceManager&);
    std::shared_ptr<SurfaceCompressionStorage> storage_;
    std::shared_ptr<const bool> lastWrite_;
    std::array<smvk::LogicalBufferHandle, 2> depthLogical_{};
    smvk::LogicalBufferHandle indexLogical_{};
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight> contacts_;
    std::array<smvk::LogicalBufferHandle, smvk::limits::MaxFramesInFlight> contactLogical_{};
    smvk::Holder<smvk::ShaderModuleHandle> vs_, cs_, motion_;
    smvk::ShaderProgram writer_, depth_, lit_, gbuffer_, velocity_, reflection_;
    SurfaceCompressionDesc desc_;
    uint64_t address_[2]{};
    uint64_t version_ = 0, epoch_ = 0, shadowRevision_ = 0;
    uint32_t current_ = 0, previous_ = 0;
    bool active_ = false, visible_ = false, previousValid_ = false, casts_ = false;
    bool shadowChanged_ = false, changed_ = false;
};
} // namespace tour
