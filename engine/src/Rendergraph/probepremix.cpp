// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/Rendergraph/probepremix.h>
#include <Engine/Rendergraph/renderer.h>
#include <Engine/Utils/shader_library.h> // the unified shader reader (dev trees + engine-shaders.pak)

#include <algorithm>

namespace smvk::probepremix {

namespace {

// The shader payloads (paths ride the App content dir like every other
// module; entry points mainCS by the .cs.hlsl convention). readFile
// (platform.h) carries the exe-relative fallback - a bare ifstream here
// stranded the module whenever CWD != the exe dir (the ctest runs:
// tests spawn with the caller's CWD, and the module silently failed
// Ensure with "shader missing" while every readFile-based module kept
// working).
inline constexpr const char* kWeightsCsPath = "content/shaders/probepremix_weights.cs.hlsl.spv";
inline constexpr const char* kMixCsPath = "content/shaders/probepremix_mix.cs.hlsl.spv";

// Per-flight slots + non-capturing record functions (static compiled ABI).
struct WeightsFrame {
    ShaderProgram* program = nullptr;
    WeightsPush push{};
};
struct MixFrame {
    ShaderProgram* program = nullptr;
    std::span<const uint32_t> dstIndices;
    uint32_t mipCount = 0;
    uint32_t size = 0;
    uint64_t selBda = 0;
    uint32_t samplerIndex = 0;
    uint32_t localSize = 8;
};

void RecordWeights(CommandBuffer& cmd, const FrameContext& fc, const PassData& pd) {
    const WeightsFrame& f = fc.rg->FrameData().Get<WeightsFrame>(pd.frameSlot);
    cmd.BindComputePipeline(*f.program);
    cmd.PushConstants(0, sizeof(f.push), &f.push, ShaderStage::Compute);
    cmd.Dispatch(1, 1, 1);
}

void RecordMix(CommandBuffer& cmd, const FrameContext& fc, const PassData& pd) {
    const MixFrame& f = fc.rg->FrameData().Get<MixFrame>(pd.frameSlot);
    cmd.BindComputePipeline(*f.program);
    for (uint32_t m = 0; m < f.mipCount; ++m) {
        const uint32_t faceSize = std::max(f.size >> m, 1u);
        MixPush push{};
        push.selection = f.selBda;
        push.dstIndex = f.dstIndices[m];
        push.mip = m;
        push.faceSize = faceSize;
        push.samplerIndex = f.samplerIndex;
        push.mipCount = f.mipCount;
        cmd.PushConstants(0, sizeof(push), &push, ShaderStage::Compute);
        const uint32_t groups = (faceSize + f.localSize - 1) / f.localSize;
        // z = the face layer (6) - one dispatch per mip covers every
        // (face, texel) of the level.
        cmd.Dispatch(groups, groups, kCubemapFaceCount);
    }
}

} // namespace

bool ProbePremix::Ensure(ResourceManager& ctx,
                         RenderGraph& rg,
                         uint32_t faceSizeIn,
                         uint32_t mipCountIn) {
    if (valid && size == faceSizeIn && mipCount == mipCountIn)
        return true;
    Destroy(rg);

    size = std::max(faceSizeIn, 4u);
    mipCount = std::max(mipCountIn, 1u);

    // The blended cubemap image: cube-compatible, all mips + 6 faces.
    // Storage (the mix pass writes through the bindless storage array,
    // binding 2) + Sampled (the material reads through the cube view,
    // binding 5). RGBA16F matches the HDR half-float radiance of the
    // baked chains.
    {
        ImageCreateInfo ci{};
        ci.type = ImageType::Image2D;
        ci.extent = {size, size, 1};
        ci.format = Format::RGBA16_Float;
        ci.usage = ImageUsage::Sampled | ImageUsage::Storage;
        ci.mipLevels = mipCount;
        ci.arrayLayers = smvk::kCubemapFaceCount;
        ci.isCubemap = true;
        ci.name = "premix blended cubemap";
        Holder<ImageHandle> image = ctx.CreateImage(ci, nullptr);
        if (image.empty())
            return false;

        // Sampled cube view: the full chain (all faces, all mips) for the
        // material's roughness-LOD fetches.
        {
            ImageViewCreateInfo vci{};
            vci.viewType = ImageViewType::ViewCube;
            vci.format = Format::Undefined; // inherit
            vci.subresourceRange = {ImageAspect::Color, 0, mipCount, 0, smvk::kCubemapFaceCount};
            vci.name = "premix blended cube view";
            Holder<ImageViewHandle> view = ctx.CreateImageView(image, vci);
            if (view.empty())
                return false;
            Holder<BindlessImageHandle> bindless =
                ctx.CreateBindlessImage(view, ImageLayout::ShaderReadOnlyOptimal);
            if (bindless.empty())
                return false;
            cubeView = std::move(view);
            cubeBindless = std::move(bindless);
            cubeBindlessIndex = ctx.GetBindlessIndex(cubeBindless);
            // Persistent logical alias for the sampled cube view: the
            // material pass (Main) hints its fragment read on THIS handle
            // (created once here, freed in Destroy - the same discipline
            // as the per-mip storage handles below; per-frame re-minting
            // would leak graph pool entries).
            cubeLogical =
                rg.AddExternalImageView(cubeView, Format::RGBA16_Float, "premix cube logical");
            if (cubeLogical.empty())
                return false;
        }

        // Per-mip storage views: 2D-array over the 6 face layers at ONE
        // mip level each (storage image views must be single-level). These
        // register in the shared bindless storage array's slot space
        // (binding 2, the evsmStorage/spdImages space) - the mix pass
        // imageStores through them.
        mipStorageViews.resize(mipCount);
        mipStorageBindless.resize(mipCount);
        mipStorageIndex.resize(mipCount);
        for (uint32_t m = 0; m < mipCount; ++m) {
            ImageViewCreateInfo vci{};
            vci.viewType = ImageViewType::View2DArray;
            vci.format = Format::Undefined;
            vci.subresourceRange = {ImageAspect::Color, m, 1, 0, smvk::kCubemapFaceCount};
            vci.name = "premix blended mip storage view";
            Holder<ImageViewHandle> view = ctx.CreateImageView(image, vci);
            if (view.empty())
                return false;
            Holder<BindlessImageHandle> bindless =
                ctx.CreateBindlessImage(view, ImageLayout::General);
            if (bindless.empty())
                return false;
            mipStorageViews[m] = std::move(view);
            mipStorageBindless[m] = std::move(bindless);
            mipStorageIndex[m] = ctx.GetBindlessIndex(mipStorageBindless[m]);
            // Graph barrier handle: the mix pass writes this mip's layers
            // (General read-write), the material pass reads the CUBE view.
            // The cube view and the per-mip storage views alias the same
            // image - the graph resolves the barriers per logical view, and
            // both are registered so the write->read edge exists.
            mipLogical.push_back(
                rg.AddExternalImageView(mipStorageViews[m],
                                        Format::RGBA16_Float,
                                        ("premix mip logical " + std::to_string(m)).c_str()));
        }

        blendedImage = std::move(image);
    }

    // Selection buffer (GPU-owned, rewritten each frame by the weights
    // pass; the mix pass reads it by BDA - no CPU readback anywhere).
    {
        Holder<BufferHandle> sel =
            ctx.CreateBuffer(sizeof(BlendSelectionGpu), BufferType_Storage, "premix selection");
        if (sel.empty())
            return false;
        // Creation-zero-fill (the GPU-counter convention): the mix pass
        // AND the material's single-fetch branch read sel.count off this
        // buffer BEFORE the weights pass ever writes it - a frame with the
        // module valid but the probe tail empty (AppendPasses skipped)
        // still publishes probePremixIndex, and fresh DEVICE_LOCAL
        // allocations recycle freed pages, so an unfilled count can
        // start from garbage and the consumers would dereference
        // garbage cubemap indices.
        const BlendSelectionGpu zeroSelection{};
        ctx.UploadDataToBuffer(sel,
                               &zeroSelection,
                               sizeof(zeroSelection),
                               PipelineStageBit_All,
                               AccessFlags::ShaderRead,
                               0,
                               0);
        selectionBuffer = std::move(sel);
        selectionBda = ctx.GetBufferDeviceAddress(selectionBuffer);
        // The ONE logical alias for the module's lifetime: both
        // AppendPasses hints reuse this handle (per-call minting
        // allocated a fresh logical buffer per pass per frame - the
        // graph's logical pools are never cleared by NewFrame).
        selectionLogical = rg.AddExternalBuffer(selectionBuffer, "premix selection");
    }

    // Programs.
    {
        std::vector<char> code = tour::Read(kWeightsCsPath);
        if (code.empty()) {
            std::cerr << "[ProbePremix] weights shader missing: " << kWeightsCsPath << "\n";
            return false;
        }
        weightsModule = ctx.CreateShaderModule(code, "premixWeightsCS");
        weightsProgram = {.shaders = {smvk::Shader{.module = weightsModule,
                                                   .entryPoint = "mainCS",
                                                   .stage = smvk::ShaderStage::Compute}},
                          .shaderCount = 1};
    }
    {
        std::vector<char> code = tour::Read(kMixCsPath);
        if (code.empty()) {
            std::cerr << "[ProbePremix] mix shader missing: " << kMixCsPath << "\n";
            return false;
        }
        mixModule = ctx.CreateShaderModule(code, "premixMixCS");
        mixProgram = {.shaders = {smvk::Shader{.module = mixModule,
                                               .entryPoint = "mainCS",
                                               .stage = smvk::ShaderStage::Compute}},
                      .shaderCount = 1};
    }

    valid = true;
    return true;
}

void ProbePremix::Destroy(RenderGraph& rg) {
    for (auto& logical : mipLogical)
        if (!logical.empty())
            rg.FreeImageView(logical);
    mipLogical.clear();
    if (!cubeLogical.empty())
        rg.FreeImageView(cubeLogical);
    cubeLogical = {};
    if (!selectionLogical.empty())
        rg.FreeBuffer(selectionLogical);
    selectionLogical = {};
    mipStorageIndex.clear();
    mipStorageBindless.clear();
    mipStorageViews.clear();
    cubeBindlessIndex = UINT32_MAX;
    cubeBindless = {};
    cubeView = {};
    blendedImage = {};
    selectionBda = 0;
    selectionBuffer = {};
    weightsProgram = ShaderProgram();
    weightsModule = {};
    mixProgram = ShaderProgram();
    mixModule = {};
    size = 0;
    mipCount = 0;
    valid = false;
}

bool ProbePremix::ReloadShaders(ResourceManager& ctx,
                                RenderGraph& rg,
                                std::vector<ShaderModuleHandle>& retired) {
    (void)rg;
    if (!valid)
        return false; // nothing standing: the next Ensure builds fresh
    bool any = false;
    any |= SwapShaderModule(ctx, kWeightsCsPath, "premixWeightsCS", weightsModule, retired);
    any |= SwapShaderModule(ctx, kMixCsPath, "premixMixCS", mixModule, retired);
    if (!any)
        return false;
    // The inline forge (Ensure's shape gate would SKIP the rebuild —
    // valid already true and the buffers stand; the programs re-forge
    // over the CURRENT modules, the per-module last-known-good mix).
    weightsProgram = ShaderProgram();
    mixProgram = ShaderProgram();
    if (!weightsModule.empty()) {
        weightsProgram = {.shaders = {smvk::Shader{.module = weightsModule,
                                                   .entryPoint = "mainCS",
                                                   .stage = smvk::ShaderStage::Compute}},
                          .shaderCount = 1};
    }
    if (!mixModule.empty()) {
        mixProgram = {.shaders = {smvk::Shader{.module = mixModule,
                                               .entryPoint = "mainCS",
                                               .stage = smvk::ShaderStage::Compute}},
                      .shaderCount = 1};
    }
    return true;
}

bool ProbePremix::AppendPasses(RenderGraph& rg,
                               uint64_t lightsBda,
                               uint32_t lightCount,
                               uint32_t probeCount,
                               const glm::vec3& poi,
                               uint32_t samplerIndex,
                               bool smoothBlend) {
    if (!valid || probeCount == 0)
        return false;

    // ---- Pass A: weights (one group; deterministic selection) ----
    {
        // Graph buffer handle for the selection write: the module's ONE
        // persistent alias (Ensure minted it; sharing it across both
        // passes is what builds the same-frame write->read edge, and
        // re-minting it here would leak a logical entry per frame).
        WeightsPush push{};
        push.lights = lightsBda;
        push.selection = selectionBda;
        push.poiX = poi.x;
        push.poiY = poi.y;
        push.poiZ = poi.z;
        push.smoothBlend = smoothBlend;
        push.lightCount = lightCount;
        push.probeCount = probeCount;
        RenderPass& pass = rg.AddComputePass("ProbePremixWeights");
        BufferSyncRequest selWrite{};
        selWrite.barrierMasks.accessMask = AccessFlags::ShaderRead | AccessFlags::ShaderWrite;
        selWrite.barrierMasks.stageMask = PipelineStageBit_Compute;
        pass.AddBufferHint(selectionLogical, selWrite);
        WeightsFrame& frame = rg.PassFrameData<WeightsFrame>(pass);
        frame.program = &weightsProgram;
        frame.push = push;
        pass.SetRecordFn(&RecordWeights);
    }

    // ---- Pass B: mix (one dispatch per mip; groups cover face*8x8) ----
    {
        // Graph buffer handle for the selection read: the SAME alias as
        // the weights pass hinted (the shared handle is the same-frame
        // write->read edge).
        RenderPass& pass = rg.AddComputePass("ProbePremixMix");
        // Selection read (the weights pass wrote it; same-frame edge).
        BufferSyncRequest selRead{};
        selRead.barrierMasks.accessMask = AccessFlags::ShaderRead;
        selRead.barrierMasks.stageMask = PipelineStageBit_Compute;
        pass.AddBufferHint(selectionLogical, selRead);
        // Every mip's storage view is written (General read-write: the
        // storage write + the next pass's cube-view read resolve through
        // the graph's external-view aliasing).
        for (auto& logical : mipLogical) {
            ImageSyncRequest write{};
            write.barrierMasks.accessMask = AccessFlags::ShaderRead | AccessFlags::ShaderWrite;
            write.barrierMasks.stageMask = PipelineStageBit_Compute;
            write.layout = ImageLayout::General;
            pass.AddImageHint(logical, write);
        }
        smvk::ShaderProgram* prog = &mixProgram;
        const uint32_t localSize = 8;
        const uint32_t mipCountLocal = mipCount;
        const uint32_t sizeLocal = size;
        const uint64_t selBda = selectionBda;
        const uint32_t samplerLocal = samplerIndex;
        MixFrame& frame = rg.PassFrameData<MixFrame>(pass);
        frame.program = prog;
        frame.dstIndices = mipStorageIndex; // stable member: no copy needed
        frame.mipCount = mipCountLocal;
        frame.size = sizeLocal;
        frame.selBda = selBda;
        frame.samplerIndex = samplerLocal;
        frame.localSize = localSize;
        pass.SetRecordFn(&RecordMix);
    }
    return true;
}

} // namespace smvk::probepremix
