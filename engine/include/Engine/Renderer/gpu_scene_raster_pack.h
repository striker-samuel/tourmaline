// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <Engine/Renderer/gpu_scene_raster.h>
#include <Engine/Rendergraph/renderer.h>

namespace tour::gpu_scene {

// One rendergraph pass per input list. The graph handles producer and
// draw-indirect dependencies. Only the prefix table crosses dispatches.
struct RasterPackFrame {
    smvk::ShaderProgram* program = nullptr;
    RasterPackPush push{};
    uint32_t blocks = 0, bins = 0;
};

inline void AppendRasterPack(smvk::RenderGraph& graph,
                             const char* name,
                             smvk::ShaderProgram& program,
                             const RasterPackLayout& layout,
                             smvk::LogicalBufferHandle source,
                             uint64_t sourceAddress,
                             smvk::LogicalBufferHandle scratch,
                             uint64_t scratchAddress) {
    auto& pass = graph.AddComputePass(name);
    smvk::BufferSyncRequest access{};
    access.barrierMasks.stageMask = smvk::PipelineStageBit_Compute;
    access.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
    pass.AddBufferHint(source, access);
    access.barrierMasks.accessMask |= smvk::AccessFlags::ShaderWrite;
    pass.AddBufferHint(scratch, access);
    auto& frame = graph.PassFrameData<RasterPackFrame>(pass);
    frame.program = &program;
    frame.push = {
        sourceAddress, scratchAddress, scratchAddress + layout.commandOffset, layout.stride, 0u};
    frame.blocks = layout.blocks;
    frame.bins = layout.bins;
    pass.SetRecordFn(
        [](smvk::CommandBuffer& cmd, const smvk::FrameContext& fc, const smvk::PassData& pd) {
            const auto& f = fc.rg->FrameData().Get<RasterPackFrame>(pd.frameSlot);
            auto push = f.push;
            cmd.BindComputePipeline(*f.program);
            for (uint32_t phase = 0; phase < 3; ++phase) {
                if (phase)
                    cmd.EmitComputeMemoryBarrier(false);
                push.phase = phase;
                cmd.PushConstants(0, sizeof(push), &push, smvk::ShaderStage::Compute);
                cmd.Dispatch(phase == 1 ? 1u : f.blocks, f.bins, 1u);
            }
        });
}
} // namespace tour::gpu_scene
