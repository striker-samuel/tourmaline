// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/RHI/swapchain.h>
#include <Engine/Renderer/Renderer.h>
#include <Engine/Renderer/renderview.h>
#include <Engine/Rendergraph/forwardplus.h>
#include <Engine/Rendergraph/rendergraph.h>
#include <Engine/WorldFields/StampDecals.h>
#include <Engine/WorldFields/SurfaceCompression.h>
#include <optional>
#include <vector>

namespace tour {
struct CompressionPrograms;
class StampDecalView {
  public:
    size_t Append(smvk::ResourceManager&,
                  smvk::RenderGraph&,
                  const StampDecals*,
                  std::span<smvk::ForwardPlusDecal>);
    void Hint(smvk::RenderPass&) const;

  private:
    std::shared_ptr<StampPaletteStorage> atlas_;
    smvk::LogicalBufferHandle logical_{};
};
// Each renderer imports the shared physical field into its own frame graph.
// The field is an independent opaque mesh. An optional BLAS owns a reserved
// position and index range for ray queries and DDGI hit-normal reconstruction.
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
    friend class CompressionViews;
    bool Attach(smvk::ResourceManager&, smvk::RenderGraph&, SurfaceCompression&, bool ray);
    bool replaced_ = false, ray_ = false;
    void ReleaseImports(smvk::RenderGraph&);
    std::shared_ptr<SurfaceCompressionStorage> storage_;
    std::shared_ptr<StampPaletteStorage> atlas_;
    smvk::LogicalBufferHandle atlasLogical_{};
    std::shared_ptr<const bool> lastWrite_;
    std::array<smvk::LogicalBufferHandle, 2> depthLogical_{};
    smvk::LogicalBufferHandle indexLogical_{}, positionsLogical_{};
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight> contacts_;
    std::array<smvk::LogicalBufferHandle, smvk::limits::MaxFramesInFlight> contactLogical_{};
    std::shared_ptr<CompressionPrograms> programs_;
    smvk::ShaderProgram lit_, gbuffer_, reflection_, depth_, velocity_;
    SurfaceCompressionDesc desc_;
    uint64_t address_[2]{};
    uint64_t version_ = 0, epoch_ = 0, shadowRevision_ = 0;
    uint32_t current_ = 0, previous_ = 0;
    bool active_ = false, visible_ = false, previousValid_ = false, casts_ = false;
    bool shadowChanged_ = false, changed_ = false;
};

struct World;
struct TerrainGeometry;
class CompressionViews {
  public:
    using Pass = SurfaceCompressionGpu::Pass;
    void Sync(smvk::ResourceManager&, smvk::RenderGraph&, const World*, bool eligible, bool ray);
    bool Prepare(smvk::ResourceManager&,
                 smvk::RenderGraph&,
                 smvk::Framebuffer&,
                 const smvk::ShaderProgram&,
                 const smvk::ShaderProgram&,
                 const smvk::ShaderProgram&,
                 const smvk::RenderView&,
                 bool compatible,
                 bool historyValid);
    void Hint(smvk::RenderPass&, Pass) const;
    void BindTerrain(smvk::ResourceManager&, smvk::RenderGraph&, uint32_t flight, TerrainGeometry&);
    void HintTerrain(smvk::RenderPass&) const;
    void Draw(smvk::CommandBuffer&,
              const IRenderer::PushConstants&,
              Pass,
              smvk::MSAASettings = {},
              const smvk::RenderView* = nullptr);
    bool ReadDepths(smvk::ResourceManager&, std::span<float>) const;
    void AuditRay(smvk::ResourceManager&, smvk::RenderGraph&);
    std::optional<float> ReadRay(smvk::ResourceManager&) const;
    bool Active() const {
        return !views_.empty();
    }
    bool Visible() const {
        return visible_;
    }
    bool NeedsMotion() const {
        return needsMotion_;
    }
    uint64_t ShadowRevision() const {
        return shadowRevision_;
    }
    uint64_t RayRevision() const {
        return rayRevision_;
    }
    bool ShadowChanged() const {
        return shadowChanged_;
    }
    template <class F> void ForEachRay(F&& f) const {
        for (const auto& [id, entry] : views_)
            if (entry.hasRay)
                f(entry.ray, entry.material);
    }

  private:
    struct Entry {
        SurfaceCompressionGpu gpu;
        SurfaceCompression* field = nullptr;
        smvk::RayTracingInstance ray{};
        uint32_t material = 0;
        bool attached = false, casts = false, hasRay = false;
    };
    std::map<worldchannels::ChannelId, Entry> views_;
    struct TerrainTable {
        smvk::Holder<smvk::BufferHandle> gpu;
        smvk::LogicalBufferHandle logical{};
        size_t capacity = 0;
    };
    std::array<TerrainTable, smvk::limits::MaxFramesInFlight> terrainTables_{};
    std::vector<smvk::LogicalBufferHandle> terrainReads_;
    std::vector<std::byte> terrainBytes_;
    std::shared_ptr<CompressionPrograms> programs_;
    smvk::Holder<smvk::ShaderModuleHandle> auditCs_;
    smvk::ShaderProgram auditProgram_;
    smvk::Holder<smvk::BufferHandle> auditResult_;
    smvk::LogicalBufferHandle auditLogical_{};
    uint64_t shadowRevision_ = 0, rayRevision_ = 0;
    bool shadowChanged_ = false, visible_ = false, needsMotion_ = false;
};
} // namespace tour
