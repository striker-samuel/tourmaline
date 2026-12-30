// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Stable compaction of fixed-stride whole-submesh bins. Sparse commands
// are still indexed by work slot during temporal classification and Hi-Z.
// Only the graphics consumers use the packed copies.
#include "gpu_table.hlsli"
#include "gpu_algorithms.hlsli"

struct Command {
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};
typedef gpu::Table<Command, 8388608u> Commands;
struct PackTable {
    uint counts[8];
    uint bases[8 * 4097];
};
struct RasterPackPush {
    GPU_PTR_READ(Commands) source;
    GPU_PTR(PackTable) table;
    GPU_PTR_WRITE(Commands) output;
    uint stride;
    uint phase;
};
GPU_PUSH(RasterPackPush, pc);

groupshared uint scratch[256];
struct ScanScratch {
    uint Load(uint i) { return scratch[i]; }
    void Store(uint i, uint value) { scratch[i] = value; }
};

[numthreads(256, 1, 1)]
void mainCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    const uint blocks = (pc.stride + 255u) / 256u;
    const uint bin = group.y;
    const uint base = bin * (blocks + 1u);
    ScanScratch data;
    gpu::Plus<uint> add;

    if (pc.phase == 1u) {
        // One group per bin. Scan contiguous chunks of at most 16 blocks.
        const uint chunk = (blocks + 255u) / 256u;
        const uint begin = lane * chunk;
        const uint end = min(begin + chunk, blocks);
        uint sum = 0u;
        for (uint j = begin; j < end; ++j)
            sum += pc.table.Get().bases[base + j];
        const gpu::Prefix<uint> scan = gpu::GroupScan(lane, 256u, 256u, sum, 0u, data, add);
        uint offset = scan.exclusive;
        for (uint k = begin; k < end; ++k) {
            const uint n = pc.table.Get().bases[base + k];
            pc.table.Get().bases[base + k] = offset;
            offset += n;
        }
        if (lane == 0u) {
            pc.table.Get().bases[base + blocks] = scan.total;
            pc.table.Get().counts[bin] = scan.total;
        }
        return;
    }

    const uint block = base + group.x;
    const uint first = bin * pc.stride;
    const uint slot = group.x * 256u + lane;
    if (pc.phase == 2u) {
        if (pc.table.Get().bases[block] == pc.table.Get().bases[block + 1u])
            return;
    }
    uint valid = 0u;
    if (slot < pc.stride) {
        const Command src = pc.source.Get().rows[first + slot];
        valid = (src.indexCount != 0u && src.instanceCount != 0u) ? 1u : 0u;
    }
    if (pc.phase == 0u) {
        const uint total = gpu::GroupReduce(lane, 256u, 256u, valid, 0u, data, add);
        if (lane == 0u)
            pc.table.Get().bases[block] = total;
        return;
    }
    // Preserve source order for depth ties and firstInstance for the VS.
    const uint rank = gpu::GroupScan(lane, 256u, 256u, valid, 0u, data, add).exclusive;
    if (valid != 0u)
        pc.output.Get().rows[first + pc.table.Get().bases[block] + rank] =
            pc.source.Get().rows[first + slot];
}
