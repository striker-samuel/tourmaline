// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// HDR -> LDR tonemapper (fullscreen triangle, ACES / Reinhard / Uncharted2 / GT7).
//
// Ports the pattern used by BloomChain / CascadedShadowAtlas into one place:
// default shader program ownership + push layout + rendergraph pass setup.
// Sampling is bindless (textures[] indexed by push), barriers come from
// SetColor (write) + SetInputImages (read).
//
// Composite: HDR bloom + optional lens flare (pre-tonemap), then Tonemap(hdr * exposure)
// then optional artistic LUT (TPP-style 32^3 strip, linear) then straight
// linear LDR into the sRGB swapchain (the hardware encodes on store).
// gammaEncode=1 is the exception: the pass then writes sRGB-encoded
// bytes itself, for a UNORM LDR intermediate (the SMAA chain - see smaa.h) or
// when the surface fell back to a non-sRGB format. Bloom disabled when
// bloomTextureIndex == UINT32_MAX.
//
// Usage (app/src/main.cpp):
//   smvk::Tonemapper tonemap;
//   tonemap.Ensure(ctx, desc);                        // default programs
//   tonemap.AddTonemapPass(rg, hdrView, hdrBindless,  // HDR + optional bloom
//                          bloomView, bloomBindless, bloomIntensity,
//                          linearSampler, swapViews, swapExtent);

#include <Engine/RHI/resource_manager.h>
#include <Engine/Renderer/vertex_layouts.h>
#include <Engine/Rendergraph/ShaderSwap.h>
#include <Engine/Rendergraph/lens_flare_tex.h>
#include <Engine/Rendergraph/renderer.h>
#include <Engine/Rendergraph/rendergraph.h>
#include <Engine/platform.h>
#include <glm/vec2.hpp>

#include <cassert>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace smvk {

// Must match tonemap.frag.hlsl TonemapPush (192 bytes).
struct TonemapPush {
    uint32_t hdrTextureIndex = UINT32_MAX;
    uint32_t samplerIndex = 0;
    float exposure = 0.02f;
    uint32_t tonemapMode = 1;                // 0=Reinhard, 1=ACES, 2=Uncharted2, 3=GT7
    uint32_t bloomTextureIndex = UINT32_MAX; // UINT32_MAX = disabled
    float bloomIntensity = 0.0f;
    uint32_t debugView = 0; // 0=scene, 1=motion, 2..4=clipping, 5=linear, 6=depth, 7=ray world
    uint32_t debugTextureIndex = UINT32_MAX; // UINT32_MAX = disabled
    float motionDebugScale = 16.0f;          // velocity amplification for debugView 1
    uint32_t gammaEncode =
        0; // 1 = write encoded bytes (UNORM LDR target), 0 = linear into the sRGB swapchain
    // Half-res SSAO composite (pre-bloom, pre-tonemap):
    // hdr *= lerp(1, ao, aoIntensity). UINT32_MAX = disabled.
    uint32_t aoTextureIndex = UINT32_MAX;
    float aoIntensity = 0.0f;
    // Artistic grading: TPP-style 32^3 LUT strip (1024x32) sampled in
    // linear post-tonemap, pre-encode. UINT32_MAX = disabled.
    uint32_t lutTextureIndex = UINT32_MAX;
    float lutIntensity = 0.0f;
    // debugView 1 only: jitter component of the motion vectors
    // ((prevJitter - currJitter) in UV), stripped so the view shows TRUE
    // motion - with temporal jitter the raw vectors are non-zero on a
    // still camera (they must carry the offset for SMAA T2x / DLSS).
    float jitterDeltaX = 0.0f;
    float jitterDeltaY = 0.0f;
    // Sub-rect source window (element stacking): the HDR image can be
    // larger than this pass's rect (a shared full-window HDR with
    // per-viewport layers); xy = min uv, zw = max uv - the fullscreen
    // triangle's 0..1 uv remaps into this window before every sample.
    // Default (0,0,1,1) = the full image (identity). Callers pass TEXEL
    // CENTERS of the source rect so linear taps never bleed the content
    // just outside the rect: (x + 0.5)/W .. (x + w - 0.5)/W etc.
    float srcUvMinX = 0.0f;
    float srcUvMinY = 0.0f;
    float srcUvMaxX = 1.0f;
    float srcUvMaxY = 1.0f;
    // Clipping debug views (debugView 2..4): the display-encoded SDR luma
    // thresholds — shadow at/below, highlight at/above. Must stay
    // layout-identical to the HLSL mirror (the appended tail).
    float shadowClipThreshold = 0.01f;
    float highlightClipThreshold = 0.99f;
    // Optional SDR display trims (linear output, before sRGB encoding).
    float displayRedGain = 1.0f;
    float displayGreenGain = 1.0f;
    float displayBlueGain = 1.0f;
    float displayBrightness = 1.0f;
    uint32_t displayTestPattern = 0; // 0=scene, 1=calibration bars
    // Nearest/clamp sampler for motion and depth debug views
    // (a velocity buffer must be point-sampled, not linearly filtered) and
    // the motion image's size in texels (to scale UV-delta vectors to
    // screen pixels for a readable magnitude ramp).
    uint32_t pointSamplerIndex = 0;
    float motionTexelSizeX = 0.0f;
    float motionTexelSizeY = 0.0f;
    uint32_t lensFlareTextureIndex = UINT32_MAX; // immutable optical lookup atlas
    float lensFlareIntensity = 0.0f;
    glm::vec2 sunUv{-1.f};
    struct TileInputs {
        uint64_t counts = 0, indices = 0, lights = 0, frame = 0;
        uint32_t width = 0, height = 0, tileSize = 0, columns = 0, capacity = 0, lightCount = 0;
    } tiles{};
};
static_assert(sizeof(TonemapPush) == 192 && offsetof(TonemapPush, sunUv) == 128);
static_assert(offsetof(TonemapPush, tiles) == 136 &&
              offsetof(TonemapPush::TileInputs, width) == 32);

inline constexpr uint32_t kTonemapReinhard = 0;
inline constexpr uint32_t kTonemapACES = 1;
inline constexpr uint32_t kTonemapUncharted2 = 2;
inline constexpr uint32_t kTonemapGT7 = 3;

struct TonemapDesc {
    float exposure = 0.02f;
    uint32_t tonemapMode = kTonemapACES;
    // Clipping debug views (debugView 2..4): display-encoded SDR luma
    // thresholds, carried into the push by AddTonemapPass.
    float shadowClipThreshold = 0.01f;
    float highlightClipThreshold = 0.99f;
    float displayRedGain = 1.0f;
    float displayGreenGain = 1.0f;
    float displayBlueGain = 1.0f;
    float displayBrightness = 1.0f;
    bool displayTestPattern = false;
    const char* name = "Tonemap";
    // Local to the source window. An offscreen sun disables all optical taps.
    glm::vec2 sunUv{-1.f};
    float lensFlareIntensity = 0.0f;
    TonemapPush::TileInputs tiles{};
    LogicalBufferHandle tileCounts{}, tileIndices{}, tileLights{};
};

// Default SPVs (fullscreen-triangle VS + tonemap PS).
inline constexpr const char* kTonemapVsPath = "content/shaders/tonemap.vert.hlsl.spv";
inline constexpr const char* kTonemapPsPath = "content/shaders/tonemap.frag.hlsl.spv";

struct Tonemapper {
    // Default program (tonemap.vert mainVS + tonemap.frag mainPS). Created by
    // EnsureShaders/Ensure so apps don't own tonemap modules.
    Holder<ShaderModuleHandle> vsModule;
    Holder<ShaderModuleHandle> fragModule;
    ShaderProgram program{};
    TonemapDesc desc{};
    Holder<TextureHandle> lensFlareTexture;
    uint32_t lensFlareTextureIndex = UINT32_MAX;

    // Like the immutable SMAA LUTs, upload once during shader setup, before
    // the normal staged upload flush. Failure is non-fatal: no flare sampling.
    void EnsureLensFlareTexture(ResourceManager& ctx) {
        if (!lensFlareTexture.empty())
            return;
        try {
            ImageCreateInfo ci{};
            ci.mipLevels = 1;
            ci.arrayLayers = 1;
            ci.usage = ImageUsage::Sampled | ImageUsage::TransferDst;
            ci.format = Format::RGBA8_UNorm; // linear optical coefficients
            ci.extent = {lensflare::kWidth, lensflare::kHeight, 1};
            ci.name = "lensFlareOpticalLut";
            auto texture = ctx.CreateTexture(ci, lensflare::kTexels);
            if (texture.empty())
                return;
            const uint32_t index = ctx.GetTextureBindlessIndex(texture);
            if (index == UINT32_MAX)
                return;
            lensFlareTexture = std::move(texture);
            lensFlareTextureIndex = index;
        } catch (...) {
            // Optional effect: keep the existing tonemapper usable.
        }
    }

    struct Frame {
        ShaderProgram* program = nullptr;
        TonemapPush push{};
    };
    static void Record(CommandBuffer& cmd, const FrameContext& fc, const PassData& pd) {
        const Frame& f = fc.rg->FrameData().Get<Frame>(pd.frameSlot);
        cmd.BindRenderPipeline(*f.program,
                               ::tour::Empty,
                               DepthSettings::Disabled(),
                               StencilSettings::DefaultDisabled(),
                               BlendSettings::Opaque(),
                               MSAASettings::Count1(),
                               RasterSettings{.cullMode = CullMode::None});
        cmd.PushConstants(0, sizeof(TonemapPush), &f.push, ShaderStage::All);
        cmd.Draw(3, 1, 0, 0); // fullscreen triangle
    }

    [[nodiscard]] bool ShadersValid() const {
        return program.shaderCount != 0 && !vsModule.empty() && !fragModule.empty();
    }

    // Idempotent default program creation. Returns true when ready afterwards.
    bool EnsureShaders(ResourceManager& ctx,
                       const char* vsPath = kTonemapVsPath,
                       const char* psPath = kTonemapPsPath) {
        if (ShadersValid())
            return true;
        try {
            const std::string vs = vsPath ? vsPath : kTonemapVsPath;
            const std::string ps = psPath ? psPath : kTonemapPsPath;
            if (vsModule.empty())
                vsModule = ctx.CreateShaderModule(readFile(vs), "tonemapVert");
            if (fragModule.empty())
                fragModule = ctx.CreateShaderModule(readFile(ps), "tonemapFrag");
        } catch (...) {
            return false;
        }
        if (vsModule.empty() || fragModule.empty())
            return false;
        Shader vs{.module = vsModule, .entryPoint = "mainVS", .stage = ShaderStage::Vertex};
        Shader ps{.module = fragModule, .entryPoint = "mainPS", .stage = ShaderStage::Fragment};
        program = {.shaders = {vs, ps}, .shaderCount = 2};
        EnsureLensFlareTexture(ctx);
        return true;
    }

    void DestroyShaders() {
        program = ShaderProgram();
        vsModule = {};
        fragModule = {};
        lensFlareTextureIndex = UINT32_MAX;
        lensFlareTexture = {};
    }

    // HOT-RELOAD consumer leg (Rendergraph/ShaderSwap.h): fresh-first
    // module swap (a failed read keeps the standing module), zero the
    // program, re-Ensure. Returns true when anything moved; the released
    // old handles ride `retired` for the caller's retirement pass.
    [[nodiscard]] bool ReloadShaders(ResourceManager& ctx,
                                     std::vector<ShaderModuleHandle>& retired) {
        bool any = false;
        any |= SwapShaderModule(ctx, kTonemapVsPath, "tonemapVert", vsModule, retired);
        any |= SwapShaderModule(ctx, kTonemapPsPath, "tonemapFrag", fragModule, retired);
        if (!any)
            return false;
        program = ShaderProgram();
        EnsureShaders(ctx);
        return true;
    }

    // No viewport resources – just stores desc + internalizes EnsureShaders.
    bool Ensure(ResourceManager& ctx,
                const TonemapDesc& d,
                const char* vsPath = kTonemapVsPath,
                const char* psPath = kTonemapPsPath) {
        desc = d;
        return EnsureShaders(ctx, vsPath, psPath);
    }

    // Emits the HDR -> swapchain pass with recording. Captures only copyable
    // handles/indices, so the pass is safe once this call returns.
    // bloomView may be empty (or bloomBindless UINT32_MAX) to disable bloom.
    // Modes 1 (motion) and 6 (depth) replace the scene with the supplied
    // debug texture. Modes 2..4 are the
    // CLIPPING views: the scene composites NORMALLY (exposure/bloom/
    // tonemap/LUT all live) and the final mapped color is annotated —
    // 2 = combined (blue shadows + red highlights), 3 = shadows only,
    // 4 = highlights only; the thresholds ride the desc.
    // gammaEncodeOutput: set when the color targets are NOT hardware-sRGB
    // (the SMAA ldr intermediate, or a non-sRGB surface fallback) - the
    // shader then writes sRGB-encoded bytes itself.
    // lutBindlessIndex: bindless slot of a 1024x32 LUT strip (32^3, RGBA8,
    // sRGB view) applied in linear post-tonemap when lutIntensity > 0. The
    // strip is immutable (like the SMAA area/search LUTs), so it needs no
    // input-image barrier declaration.
    // jitterDeltaX/Y: the jitter component of the motion vectors in UV,
    // stripped by the debugView 1 motion visualizer so it shows TRUE
    // motion (zero when no temporal jitter is active).
    // Layer sub-rect (nvpro-style element stacking): offsetX/Y + the
    // swapExtent above confine the write to the element's rect of the swap
    // image. Full-swap layers keep offset 0,0 + Clear (today's behavior);
    // sub-rect layers MUST pass Load so sibling layers outside the rect
    // survive (Clear would wipe the whole attachment).
    // srcUv window (sub-rect SOURCE sampling): the matching sub-rect of the
    // HDR image when the HDR is larger than this pass's rect (a shared
    // full-window HDR with per-rect layers) - texel centers, min/max uv.
    // Default (0,0,1,1) samples the full image (the HDR == the pass rect,
    // today's behavior). Must stay layout-identical to the HLSL mirror
    // (tonemap.frag.hlsl TonemapPush srcUvWindow).
    RenderPass& AddTonemapPass(RenderGraph& rg,
                               LogicalImageViewHandle hdrView,
                               uint32_t hdrBindlessIndex,
                               LogicalImageViewHandle bloomView,
                               uint32_t bloomBindlessIndex,
                               float bloomIntensity,
                               uint32_t linearSamplerIndex,
                               uint32_t pointSamplerIndex,
                               float motionTexelSizeX,
                               float motionTexelSizeY,
                               std::span<const LogicalImageViewHandle> swapViews,
                               Extent2D swapExtent,
                               const TonemapDesc& overrideDesc,
                               const char* name = nullptr,
                               LogicalImageViewHandle debugTextureView = {},
                               uint32_t debugBindlessIndex = UINT32_MAX,
                               uint32_t debugView = 0,
                               float motionDebugScale = 16.0f,
                               LogicalImageViewHandle aoView = {},
                               uint32_t aoBindlessIndex = UINT32_MAX,
                               float aoIntensity = 0.0f,
                               bool gammaEncodeOutput = false,
                               uint32_t lutBindlessIndex = UINT32_MAX,
                               float lutIntensity = 0.0f,
                               float jitterDeltaX = 0.0f,
                               float jitterDeltaY = 0.0f,
                               uint32_t offsetX = 0,
                               uint32_t offsetY = 0,
                               AttachmentLoadOp colorLoad = AttachmentLoadOp::Clear,
                               float srcUvMinX = 0.0f,
                               float srcUvMinY = 0.0f,
                               float srcUvMaxX = 1.0f,
                               float srcUvMaxY = 1.0f) const {
        assert(ShadersValid());
        assert(!hdrView.empty());
        assert(!swapViews.empty());

        const bool bloomOn =
            !bloomView.empty() && bloomBindlessIndex != UINT32_MAX && bloomIntensity > 0.0f;
        // Motion and depth share one slot. Clipping and linear capture need no extra image.
        const bool needsDebugTexture = debugView == 1u || (debugView >= 6u && debugView <= 10u);
        const bool hasDebugTexture =
            needsDebugTexture && !debugTextureView.empty() && debugBindlessIndex != UINT32_MAX;
        const bool aoOn = !aoView.empty() && aoBindlessIndex != UINT32_MAX && aoIntensity > 0.0f;
        TonemapPush push{};
        push.hdrTextureIndex = hdrBindlessIndex;
        push.samplerIndex = linearSamplerIndex;
        push.pointSamplerIndex = pointSamplerIndex;
        push.motionTexelSizeX = motionTexelSizeX;
        push.motionTexelSizeY = motionTexelSizeY;
        push.exposure = overrideDesc.exposure;
        if (debugView == 10u || debugView == 11u)
            push.tiles = overrideDesc.tiles;
        push.tonemapMode = overrideDesc.tonemapMode;
        push.bloomTextureIndex = bloomOn ? bloomBindlessIndex : UINT32_MAX;
        push.bloomIntensity = bloomOn ? bloomIntensity : 0.0f;
        const bool flareOn = bloomOn && lensFlareTextureIndex != UINT32_MAX &&
                             overrideDesc.lensFlareIntensity > 0.0f && overrideDesc.sunUv.x > 0 &&
                             overrideDesc.sunUv.x < 1 && overrideDesc.sunUv.y > 0 &&
                             overrideDesc.sunUv.y < 1;
        push.sunUv = overrideDesc.sunUv;
        push.lensFlareTextureIndex = flareOn ? lensFlareTextureIndex : UINT32_MAX;
        push.lensFlareIntensity = flareOn ? overrideDesc.lensFlareIntensity : 0.0f;
        push.debugView = needsDebugTexture && !hasDebugTexture ? 0u : debugView;
        push.debugTextureIndex = hasDebugTexture ? debugBindlessIndex : UINT32_MAX;
        push.motionDebugScale = motionDebugScale;
        push.gammaEncode = gammaEncodeOutput ? 1u : 0u;
        push.aoTextureIndex = aoOn ? aoBindlessIndex : UINT32_MAX;
        push.aoIntensity = aoOn ? aoIntensity : 0.0f;
        const bool lutOn = lutBindlessIndex != UINT32_MAX && lutIntensity > 0.0f;
        push.lutTextureIndex = lutOn ? lutBindlessIndex : UINT32_MAX;
        push.lutIntensity = lutOn ? lutIntensity : 0.0f;
        push.jitterDeltaX = jitterDeltaX;
        push.jitterDeltaY = jitterDeltaY;
        push.srcUvMinX = srcUvMinX;
        push.srcUvMinY = srcUvMinY;
        push.srcUvMaxX = srcUvMaxX;
        push.srcUvMaxY = srcUvMaxY;
        push.shadowClipThreshold = overrideDesc.shadowClipThreshold;
        push.highlightClipThreshold = overrideDesc.highlightClipThreshold;
        push.displayRedGain = overrideDesc.displayRedGain;
        push.displayGreenGain = overrideDesc.displayGreenGain;
        push.displayBlueGain = overrideDesc.displayBlueGain;
        push.displayBrightness = overrideDesc.displayBrightness;
        push.displayTestPattern = overrideDesc.displayTestPattern ? 1u : 0u;

        std::vector<LogicalImageViewHandle> inputs;
        inputs.reserve((bloomOn ? 1 : 0) + (hasDebugTexture ? 1 : 0) + (aoOn ? 1 : 0) + 1);
        inputs.push_back(hdrView);
        if (bloomOn)
            inputs.push_back(bloomView);
        if (hasDebugTexture)
            inputs.push_back(debugTextureView);
        if (aoOn)
            inputs.push_back(aoView);

        RenderPass& pass = rg.AddPass(name ? name : overrideDesc.name);
        pass.SetOffset(offsetX, offsetY)
            .SetExtent(swapExtent)
            .SetInputImages(inputs)
            .SetColor(swapViews, colorLoad, AttachmentStoreOp::Store, ClearColor(0, 0, 0, 1));
        // Include both the screen and capture consumers in the graph even
        // when the scene's lighting backend itself skips surface lists.
        if (push.tiles.counts) {
            BufferSyncRequest read{};
            read.barrierMasks.accessMask = AccessFlags::ShaderRead;
            read.barrierMasks.stageMask = PipelineStageBit_Fragment;
            pass.AddBufferHint(overrideDesc.tileCounts, read);
            if (debugView == 10u) {
                pass.AddBufferHint(overrideDesc.tileIndices, read);
                pass.AddBufferHint(overrideDesc.tileLights, read);
            }
        }
        Frame& frame = rg.PassFrameData<Frame>(pass);
        frame.program = const_cast<ShaderProgram*>(&program);
        frame.push = push;
        pass.SetRecordFn(&Record);
        return pass;
    }

    // Uses the stored desc from Ensure().
    RenderPass& AddTonemapPass(RenderGraph& rg,
                               LogicalImageViewHandle hdrView,
                               uint32_t hdrBindlessIndex,
                               LogicalImageViewHandle bloomView,
                               uint32_t bloomBindlessIndex,
                               float bloomIntensity,
                               uint32_t linearSamplerIndex,
                               uint32_t pointSamplerIndex,
                               float motionTexelSizeX,
                               float motionTexelSizeY,
                               std::span<const LogicalImageViewHandle> swapViews,
                               Extent2D swapExtent,
                               const char* name = nullptr,
                               LogicalImageViewHandle debugTextureView = {},
                               uint32_t debugBindlessIndex = UINT32_MAX,
                               uint32_t debugView = 0,
                               float motionDebugScale = 16.0f,
                               LogicalImageViewHandle aoView = {},
                               uint32_t aoBindlessIndex = UINT32_MAX,
                               float aoIntensity = 0.0f,
                               bool gammaEncodeOutput = false,
                               uint32_t lutBindlessIndex = UINT32_MAX,
                               float lutIntensity = 0.0f,
                               float jitterDeltaX = 0.0f,
                               float jitterDeltaY = 0.0f) const {
        return AddTonemapPass(rg,
                              hdrView,
                              hdrBindlessIndex,
                              bloomView,
                              bloomBindlessIndex,
                              bloomIntensity,
                              linearSamplerIndex,
                              pointSamplerIndex,
                              motionTexelSizeX,
                              motionTexelSizeY,
                              swapViews,
                              swapExtent,
                              desc,
                              name,
                              debugTextureView,
                              debugBindlessIndex,
                              debugView,
                              motionDebugScale,
                              aoView,
                              aoBindlessIndex,
                              aoIntensity,
                              gammaEncodeOutput,
                              lutBindlessIndex,
                              lutIntensity,
                              jitterDeltaX,
                              jitterDeltaY);
    }
};

} // namespace smvk
