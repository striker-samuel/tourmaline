// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
//
// RhiUploadBarrierGpuTests: the DEVICE-level regression for the
// split-writer upload hazard (todo.txt's stranded-upload-write class,
// retired from production placement by PR1 and reproduced here
// INTENTIONALLY, independent of the placement renderer - the PR2 spec):
//
//   * a BufferType_Indirect command buffer whose STATIC halves
//     (indexCount/firstIndex/vertexOffset) come from UploadDataToBuffer
//     in the SAME FRAME a compute pass rewrites the DYNAMIC halves
//     (instanceCount/firstInstance) - the exact two-writer shape,
//   * an immediate DrawIndexedIndirect that consumes BOTH halves, into
//     a small offscreen color target,
//   * readback of the command AND the pixels.
//
// The upload declares its FIRST consumer (the compute rewrite:
// Compute / ShaderRead|ShaderWrite) - the placement seed's exact hint
// shape. The draw's hint uses the production pairing (IndirectCommandRead
// @ PipelineStageBit_DrawIndirect - gfx_types' AddConsumeHints rule;
// the engine's AllGraphics maps to the shader-stage union ONLY and never
// covers the fixed-function command fetch). With correct hints the test
// asks the ENGINE question PR2 exists for: does the frame's
// synchronization (the draw's COMPUTE-src barrier + the frame submit's
// transfer-timeline wait) deliver the UPLOAD's bytes to the DRAW_INDIRECT
// fetch on the FIRST frame?
//
//   Failure of "first-frame" checks = a stale static half at the draw
//   (a silent no-op draw - zero pixels) or a stale dynamic half (zero
//   instances) - either way the first-frame draw did not see the
//   complete command. The command readback distinguishes which half
//   (the bytes land eventually; the draw's fetch is the question).
//
// The second frame is the stability leg (the next frame's ALL_COMMANDS
// timeline wait always heals stranded writes - the historical one-frame
// lag; a first-frame PASS + second-frame PASS is the healthy shape, a
// first-frame FAIL + second-frame PASS is the stranded write).
//
// Bootstrap mirrors test_placement_gpu.cpp (hidden window + RM +
// swapchain + heap-allocated graph). CI-excluded like the other GPU
// tests (hosted runners lack a display/ICD).

#include <Engine/Renderer/vertex_layouts.h>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <memory>
#include <vector>

#include <SDL3/SDL.h>
#include <volk.h>

#include <Engine/RHI/resource_manager.h>
#include <Engine/RHI/swapchain.h>
#include <Engine/Rendergraph/renderer.h>
#include <Engine/Rendergraph/rendergraph.h>
#include <Engine/Utils/shader_library.h> // the unified shader reader (dev trees + engine-shaders.pak)
#include <Engine/platform.h>             // readFile (the exe-relative fallback)

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const char* name) {
    if (++g_checks, cond)
        std::cout << "PASS " << name << "\n";
    else {
        ++g_failures;
        std::cout << "FAIL " << name << "\n";
    }
}

// The command ABI (VkDrawIndexedIndirectCommand, 20 bytes - the same
// shape tour::PlacementIndirectCmd pins with its own
// static_assert).
struct IndirectCmd {
    uint32_t indexCount = 0;
    uint32_t instanceCount = 0;
    uint32_t firstIndex = 0;
    int32_t vertexOffset = 0;
    uint32_t firstInstance = 0;
};
static_assert(sizeof(IndirectCmd) == 20);

// Mirrors rhitest_indirect_write.cs.hlsl RhiTestIndirectWritePush
// (16 bytes).
struct IndirectWritePush {
    uint64_t indirect = 0;
    uint32_t instanceCount = 1;
    uint32_t firstInstance = 0;
};
static_assert(sizeof(IndirectWritePush) == 16);

struct IndirectWriteFrame {
    smvk::ShaderProgram* program = nullptr;
    IndirectWritePush push{};
};
void RecordIndirectWrite(smvk::CommandBuffer& cmd,
                         const smvk::FrameContext& fc,
                         const smvk::PassData& pd) {
    const IndirectWriteFrame& f = fc.rg->FrameData().Get<IndirectWriteFrame>(pd.frameSlot);
    cmd.BindComputePipeline(*f.program);
    cmd.PushConstants(0, sizeof(f.push), &f.push, smvk::ShaderStage::Compute);
    cmd.Dispatch(1, 1, 1);
}
struct IndirectDrawFrame {
    smvk::ShaderProgram* program = nullptr;
    smvk::BufferHandle cmd{};
    smvk::BufferHandle idx{};
};
void RecordIndirectDraw(smvk::CommandBuffer& cmd,
                        const smvk::FrameContext& fc,
                        const smvk::PassData& pd) {
    const IndirectDrawFrame& f = fc.rg->FrameData().Get<IndirectDrawFrame>(pd.frameSlot);
    cmd.BindIndexBuffer(f.idx, 0);
    cmd.BindRenderPipeline(*f.program,
                           ::tour::Empty,
                           smvk::DepthSettings{.depthFunc = smvk::CompareOp::Always,
                                               .writeEnable = false,
                                               .depthTestEnable = false},
                           smvk::StencilSettings{},
                           smvk::BlendSettings{},
                           smvk::MSAASettings{},
                           smvk::RasterSettings{.cullMode = smvk::CullMode::None});
    cmd.DrawIndexedIndirect(f.cmd, 0, 1, sizeof(IndirectCmd));
}

} // namespace

int main() {
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    std::fprintf(stderr, "[rhi-gpu] stage: SDL window...\n");
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "[rhi-gpu] SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Window* window =
        SDL_CreateWindow("rhi upload gpu", 64, 64, SDL_WINDOW_VULKAN | SDL_WINDOW_HIDDEN);
    if (!window) {
        std::fprintf(stderr, "[rhi-gpu] window failed: %s\n", SDL_GetError());
        return 1;
    }
    if (volkInitialize() != VK_SUCCESS) {
        std::fprintf(stderr, "[rhi-gpu] volkInitialize failed\n");
        return 1;
    }
    std::fprintf(stderr, "[rhi-gpu] stage: ResourceManager + swapchain...\n");
    smvk::ResourceManager rm(window);
    smvk::Swapchain swap(rm, window);
    auto rgPtr = std::make_unique<smvk::RenderGraph>(rm);
    smvk::RenderGraph& rg = *rgPtr;
    std::fprintf(stderr, "[rhi-gpu] stage: host up\n");

    // ---- the programs (the three include-free test shaders). ----
    smvk::Holder<smvk::ShaderModuleHandle> csModule, vsModule, psModule;
    smvk::ShaderProgram csProgram{}, drawProgram{};
    {
        std::vector<char> code = tour::Read("content/shaders/rhitest_indirect_write.cs.hlsl.spv");
        Check(!code.empty(), "rhi.shader.cs.present");
        if (code.empty())
            return 1;
        csModule = rm.CreateShaderModule(code, "rhiTestIndirectCS");
        smvk::Shader cs{
            .module = csModule, .entryPoint = "mainCS", .stage = smvk::ShaderStage::Compute};
        csProgram = {.shaders = {cs}, .shaderCount = 1};

        code = tour::Read("content/shaders/rhitest_triangle.vert.hlsl.spv");
        Check(!code.empty(), "rhi.shader.vs.present");
        if (code.empty())
            return 1;
        vsModule = rm.CreateShaderModule(code, "rhiTestTriVS");
        code = tour::Read("content/shaders/rhitest_triangle.frag.hlsl.spv");
        Check(!code.empty(), "rhi.shader.ps.present");
        if (code.empty())
            return 1;
        psModule = rm.CreateShaderModule(code, "rhiTestTriPS");
        smvk::Shader vs{
            .module = vsModule, .entryPoint = "mainVS", .stage = smvk::ShaderStage::Vertex};
        smvk::Shader ps{
            .module = psModule, .entryPoint = "mainPS", .stage = smvk::ShaderStage::Fragment};
        drawProgram = {.shaders = {vs, ps}, .shaderCount = 2};
    }

    // ---- the indirect command buffer: the SPLIT WRITER. ----
    // Static halves: the UPLOAD, declared for its FIRST consumer (the
    // compute rewrite - the placement seed's exact hint shape). Dynamic
    // halves: the same-frame compute pass. One 20-byte command.
    smvk::Holder<smvk::BufferHandle> indirectBuf;
    smvk::LogicalBufferHandle indirectL{};
    {
        indirectBuf =
            rm.CreateBuffer(sizeof(IndirectCmd), smvk::BufferType_Indirect, "rhi test indirect");
        Check(!indirectBuf.empty(), "rhi.indirect.buffer");
        indirectL = rg.AddExternalBuffer(indirectBuf, "rhi test indirect");
        Check(!indirectL.empty(), "rhi.indirect.logical");
        IndirectCmd statics{};
        statics.indexCount = 3; // the triangle
        statics.firstIndex = 0;
        statics.vertexOffset = 0;
        statics.instanceCount = 0; // the compute pass owns these...
        statics.firstInstance = 0; // ...(rewritten same-frame)
        rm.UploadDataToBuffer(indirectBuf,
                              &statics,
                              sizeof(statics),
                              smvk::PipelineStageBit_Compute,
                              smvk::AccessFlags::ShaderRead | smvk::AccessFlags::ShaderWrite,
                              0,
                              0);
    }

    // Two uploads to the same storage range before one flush. The final
    // indices must win over the degenerate triangle and feed the draw
    // without an intervening graphics acquire.
    smvk::Holder<smvk::BufferHandle> indexBuf;
    smvk::LogicalBufferHandle indexL{};
    {
        indexBuf =
            rm.CreateBuffer(sizeof(uint32_t) * 3, smvk::BufferType_Storage, "rhi test indices");
        Check(!indexBuf.empty(), "rhi.index.buffer");
        indexL = rg.AddExternalBuffer(indexBuf, "rhi test indices");
        Check(!indexL.empty(), "rhi.index.logical");
        const uint32_t initial[3] = {0, 0, 0};
        rm.UploadDataToBuffer(indexBuf,
                              initial,
                              sizeof(initial),
                              smvk::PipelineStageBit_AllGraphics,
                              smvk::AccessFlags::IndexRead,
                              0,
                              0);
        const uint32_t indices[3] = {0, 1, 2};
        rm.UploadDataToBuffer(indexBuf,
                              indices,
                              sizeof(indices),
                              smvk::PipelineStageBit_AllGraphics,
                              smvk::AccessFlags::IndexRead,
                              0,
                              0);
    }

    // ---- the offscreen color target (the readback proof surface). ----
    const uint32_t targetW = 256, targetH = 256;
    smvk::Holder<smvk::ImageHandle> target;
    smvk::Holder<smvk::ImageViewHandle> targetView; // test-scope: the
    // graph's external-view handle must outlive every frame that uses it
    // (a block-scoped Holder retires the view at the closing brace and
    // the attachment silently stops resolving).
    smvk::LogicalImageViewHandle targetL{};
    {
        smvk::ImageCreateInfo ci{};
        ci.extent = {targetW, targetH, 1};
        ci.format = smvk::Format::RGBA8_UNorm;
        ci.usage = smvk::ImageUsage::ColorAttachment | smvk::ImageUsage::TransferSrc;
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.name = "rhi test draw target";
        target = rm.CreateImage(ci, nullptr);
        Check(!target.empty(), "rhi.target.image");
        const smvk::ImageViewCreateInfo vci{
            .viewType = smvk::ImageViewType::View2D,
            .format = smvk::Format::RGBA8_UNorm,
            .subresourceRange = {smvk::ImageAspect::Color, 0, 1, 0, 1},
            .name = "rhi test draw target view",
        };
        targetView = rm.CreateImageView(target, vci);
        Check(!targetView.empty(), "rhi.target.view");
        targetL = rg.AddExternalImageView(
            targetView, smvk::Format::RGBA8_UNorm, "rhi test draw target logical");
        Check(!targetL.empty(), "rhi.target.logical");
    }

    // ---- the frame record: compute (dynamic halves) + draw, one frame,
    // the SAME buffers. ----
    const auto recordFrame = [&](smvk::RenderGraph& g, uint32_t instanceCount) {
        rg.NewFrame();
        {
            smvk::RenderPass& cs = g.AddComputePass("RhiTestIndirectWrite");
            smvk::BufferSyncRequest write{};
            write.barrierMasks.accessMask = smvk::AccessFlags::ShaderWrite;
            write.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
            cs.AddBufferHint(indirectL, write);
            const IndirectWritePush push{rm.GetBufferDeviceAddress(indirectBuf), instanceCount, 0u};
            IndirectWriteFrame& frame = g.PassFrameData<IndirectWriteFrame>(cs);
            frame.program = &csProgram;
            frame.push = push;
            cs.SetRecordFn(&RecordIndirectWrite);
        }
        {
            smvk::RenderPass& draw = g.AddPass("RhiTestDraw");
            draw.SetOffset(0, 0);
            draw.SetExtent({targetW, targetH});
            draw.SetColor({targetL},
                          smvk::AttachmentLoadOp::Clear,
                          smvk::AttachmentStoreOp::Store,
                          smvk::ClearColor(0.1f, 0.2f, 0.3f, 1.0f));
            // The PRODUCTION pairing rule (gfx_types' AddConsumeHints):
            // the indirect command fetch runs at the fixed-function
            // DRAW_INDIRECT stage - the engine's AllGraphics maps to the
            // shader-stage union ONLY, so IndirectCommandRead MUST pair
            // with PipelineStageBit_DrawIndirect. The index fetch is
            // IndexRead at the graphics stages.
            smvk::BufferSyncRequest indirectRead{};
            indirectRead.barrierMasks.accessMask = smvk::AccessFlags::IndirectCommandRead;
            indirectRead.barrierMasks.stageMask = smvk::PipelineStageBit_DrawIndirect;
            draw.AddBufferHint(indirectL, indirectRead);
            smvk::BufferSyncRequest indexRead{};
            indexRead.barrierMasks.accessMask = smvk::AccessFlags::IndexRead;
            indexRead.barrierMasks.stageMask = smvk::PipelineStageBit_AllGraphics;
            draw.AddBufferHint(indexL, indexRead);
            IndirectDrawFrame& frame = g.PassFrameData<IndirectDrawFrame>(draw);
            frame.program = &drawProgram;
            frame.cmd = indirectBuf;
            frame.idx = indexBuf;
            draw.SetRecordFn(&RecordIndirectDraw);
        }
        smvk::Framebuffer fb = swap.AcquireFramebuffer();
        rm.UpdateDescriptors(fb.frameIndex);
        smvk::FrameContext fc{};
        fc.rg = &rg;
        rg.Execute(fb, &fc);
        swap.EndAndPresentFramebuffer(fb);
    };

    // ---- FRAME 1: the split-writer frame (the whole point). ----
    std::fprintf(stderr, "[rhi-gpu] stage: frame 1 (split writer)\n");
    recordFrame(rg, 1);
    rm.FlushUploads();
    rm.WaitForUploads();

    // The command readback: which halves landed in the buffer (the bytes
    // always land eventually - the quiescent-device readback says which
    // half a same-frame draw could have trusted only if BOTH are here).
    IndirectCmd cmds[2] = {};
    {
        const bool ok = rm.DownloadDataFromBuffer(indirectBuf, cmds, sizeof(IndirectCmd));
        Check(ok, "rhi.frame1.cmd.readback");
    }
    Check(cmds[0].indexCount == 3 && cmds[0].firstIndex == 0 && cmds[0].vertexOffset == 0,
          "rhi.frame1.cmd.static.halves");
    Check(cmds[0].instanceCount == 1 && cmds[0].firstInstance == 0,
          "rhi.frame1.cmd.dynamic.halves");
    std::fprintf(stderr,
                 "[rhi-gpu] frame1 cmd {idx=%u inst=%u fi=%u vo=%d"
                 " firstInstance=%u}\n",
                 cmds[0].indexCount,
                 cmds[0].instanceCount,
                 cmds[0].firstIndex,
                 cmds[0].vertexOffset,
                 cmds[0].firstInstance);

    // The pixels: the FIRST-frame draw must see the COMPLETE command
    // (both halves) - a stale static half reads indexCount 0 (a silent
    // no-op draw, zero pixels), a stale dynamic half reads instanceCount
    // 0 (same). THE regression.
    std::vector<uint8_t> px(size_t(targetW) * targetH * 4, 0);
    {
        const bool ok = rm.DownloadDataFromImage(
            target, smvk::ImageLayout::ColorAttachmentOptimal, px.data(), px.size());
        Check(ok, "rhi.frame1.target.readback");
        size_t lit = 0;
        for (size_t i = 0; i + 3 < px.size(); i += 4)
            if (px[i] > 100)
                ++lit; // clear is (25,51,76); the tri is white
        Check(lit > 10000, "rhi.frame1.pixels.first-frame-draw");
        std::fprintf(stderr, "[rhi-gpu] frame1: %zu/%zu pixels lit\n", lit, px.size() / 4);
    }

    // A subrect crossing the triangle edge has distinct rows. Check the
    // packed stride, allocation bounds and the layout handoff to frame 2.
    {
        constexpr auto layout = smvk::ImageLayout::ColorAttachmentOptimal;
        smvk::ImageRegion3D area{0, 0, {31, 73, 0}, {193, 103, 1}};
        constexpr size_t stride = 193 * 4, bytes = stride * 103;
        std::vector<uint8_t> region(bytes + 1, 0x7d);
        bool match = rm.DownloadImageRegion(target, layout, area, region);
        for (size_t y = 0; y < area.extent.height; ++y)
            match &= std::memcmp(region.data() + y * stride,
                                 px.data() + ((73 + y) * targetW + 31) * 4,
                                 stride) == 0;
        Check(match && region.back() == 0x7d, "rhi.region.packed-subrect");
        auto last = std::span(region).first(4);
        area = {0, 0, {int32_t(targetW - 1), int32_t(targetH - 1), 0}, {1, 1, 1}};
        Check(rm.DownloadImageRegion(target, layout, area, last) &&
                  std::memcmp(last.data(), px.data() + px.size() - 4, 4) == 0,
              "rhi.region.last-texel");
        const auto saved = region;
        Check(!rm.DownloadImageRegion(target, layout, area, last.first(3)) &&
                  !rm.DownloadDataFromImage(target, layout, last.data(), last.size()) &&
                  !rm.DownloadImageRegion(target, smvk::ImageLayout::Undefined, area, last),
              "rhi.region.reject-short-or-undefined");
        for (const smvk::ImageRegion3D bad :
             {smvk::ImageRegion3D{0, 0, {-1, 0, 0}, {1, 1, 1}},
              smvk::ImageRegion3D{0, 0, {255, 255, 0}, {2, 1, 1}},
              smvk::ImageRegion3D{0, 0, {1, 0, 0}, {UINT32_MAX, 1, 1}},
              smvk::ImageRegion3D{0, 0, {}, {0, 1, 1}},
              smvk::ImageRegion3D{0, 0, {0, 0, 1}, {1, 1, 1}},
              smvk::ImageRegion3D{1, 0, {}, {1, 1, 1}},
              smvk::ImageRegion3D{0, 1, {}, {1, 1, 1}}})
            Check(!rm.DownloadImageRegion(target, layout, bad, region), "rhi.region.reject-bounds");
        Check(region == saved, "rhi.region.invalid-keeps-output");
    }

    // ---- FRAME 2: the stability leg (the historical healing frame). ----
    std::fprintf(stderr, "[rhi-gpu] stage: frame 2 (stability)\n");
    recordFrame(rg, 1);
    rm.FlushUploads();
    rm.WaitForUploads();
    {
        const bool ok = rm.DownloadDataFromImage(
            target, smvk::ImageLayout::ColorAttachmentOptimal, px.data(), px.size());
        Check(ok, "rhi.frame2.target.readback");
        size_t lit = 0;
        for (size_t i = 0; i + 3 < px.size(); i += 4)
            if (px[i] > 100)
                ++lit;
        Check(lit > 10000, "rhi.frame2.pixels.stability");
        std::fprintf(stderr, "[rhi-gpu] frame2: %zu/%zu pixels lit\n", lit, px.size() / 4);
    }

    // A non-square BC1 array has 5x3 blocks per layer at mip 0 and
    // 3x2 at mip 1. The bottom-right crop at mip 1 covers two blocks
    // even though the last one has only one visible texel.
    {
        smvk::ImageCreateInfo ci{};
        ci.extent = {18, 10, 1};
        ci.mipLevels = 2;
        ci.arrayLayers = 2;
        ci.usage |= smvk::ImageUsage::TransferSrc;
        ci.format = smvk::Format::BC1_RGBA_UNorm;
        ci.name = "rhi test readback blocks";
        std::vector<uint8_t> blocks((5 * 3 + 3 * 2) * 2 * 8);
        for (size_t i = 0; i < blocks.size(); ++i)
            blocks[i] = uint8_t(i * 83);
        auto texture = rm.CreateTexture(ci, blocks.data());
        Check(!texture.empty(), "rhi.region.bc1-array");
        if (!texture.empty()) {
            rm.FlushUploads();
            rm.WaitForUploads();
            const auto image = rm.GetTextureImageHandle(texture);
            constexpr auto layout = smvk::ImageLayout::ShaderReadOnlyOptimal;
            std::vector<uint8_t> result(16);
            smvk::ImageRegion3D area{1, 1, {4, 4, 0}, {5, 1, 1}};
            Check(rm.DownloadImageRegion(image, layout, area, result) &&
                      std::memcmp(result.data(), blocks.data() + blocks.size() - 16, 16) == 0,
                  "rhi.region.bc1-mip-layer-edge");
            area.extent.width = 3;
            Check(!rm.DownloadImageRegion(image, layout, area, result),
                  "rhi.region.bc1-unaligned-end");
            area.offset.x = 6;
            Check(!rm.DownloadImageRegion(image, layout, area, result),
                  "rhi.region.bc1-unaligned-start");
            area = {0, 0, {}, {4, 4, 1}};
            Check(rm.DownloadImageRegion(image, layout, area, result) &&
                      std::memcmp(result.data(), blocks.data(), 8) == 0,
                  "rhi.region.bc1-other-subresource");
        }
    }

    // Force host-visible memory even on a discrete GPU without a large BAR.
    // The first consumer is a GPU copy. No intermediate upload flush or
    // ticketed write should be necessary to publish the ordinary writes.
    {
        uint32_t expected[32]{}, actual[32]{};
        auto mapped = rm.CreateBuffer(sizeof(expected), smvk::BufferType_Staging, "mapped writes");
        Check(!mapped.empty(), "rhi.mapped.create");
        if (!mapped.empty()) {
            constexpr auto stage = smvk::PipelineStageBit_Transfer;
            constexpr auto access = smvk::AccessFlags::TransferRead;
            for (uint32_t i = 0; i < 32; ++i) {
                expected[i] = 0xbada0000u + i;
                rm.UploadDataToBuffer(
                    mapped, expected + i, sizeof(uint32_t), stage, access, 0, i * sizeof(uint32_t));
            }
            Check(rm.DownloadDataFromBuffer(mapped, actual, sizeof(actual)) &&
                      std::memcmp(actual, expected, sizeof(actual)) == 0,
                  "rhi.mapped.first-consumer");
            expected[7] = 42;
            const auto request = rm.RequestBufferUpload(
                mapped, expected + 7, sizeof(uint32_t), stage, access, 7 * sizeof(uint32_t));
            Check(request.status == smvk::UploadStatus::Submitted && request.ticket,
                  "rhi.mapped.ticket-submitted");
            rm.WaitForUploads();
            Check(rm.PollUpload(request.ticket) == smvk::UploadStatus::Completed,
                  "rhi.mapped.ticket-completed");
            Check(rm.DownloadDataFromBuffer(mapped, actual, sizeof(actual)) &&
                      std::memcmp(actual, expected, sizeof(actual)) == 0,
                  "rhi.mapped.ticket-offset");
        }
    }

    std::cout << g_checks - g_failures << "/" << g_checks << " checks passed\n";
    return g_failures == 0 ? 0 : 1;
}
