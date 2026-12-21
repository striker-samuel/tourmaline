// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// One workgroup handles one run of up to 64 rows. Inputs and outputs
// both hold at least pc.count rows. The caller caps pc.count at 65536.
#include "gpu_table.hlsli"
#include "gpu_algorithms.hlsli"

typedef gpu::SortItem<uint,uint> Item;
typedef gpu::Table<uint2,65536> Inputs;
struct Result {
    uint2 row;
    uint begin;
    uint end;
    uint prefixSum;
    uint runSum;
};
typedef gpu::Table<Result,65536> Outputs;
struct Push {
    GPU_PTR_READ(Inputs) inputs;
    GPU_PTR_WRITE(Outputs) outputs;
    uint count;
};
GPU_PUSH(Push, pc);
groupshared Item items[64];
groupshared uint words[64];
struct ItemScratch {
    Item Load(uint i) { return items[i]; }
    void Store(uint i, Item v) { items[i] = v; }
};
struct KeySource {
    uint Load(uint i) { return items[i].key; }
};
struct WordScratch {
    uint Load(uint i) { return words[i]; }
    void Store(uint i, uint v) { words[i] = v; }
};

[numthreads(64,1,1)]
void mainCS(uint3 groupId : SV_GroupID, uint lane : SV_GroupIndex) {
    uint base = groupId.x * 64u;
    if (pc.count > 65536u || base >= pc.count) return;
    uint n = min(pc.count - base, 64u);
    uint2 inputRow = 0u;
    if (lane < n) inputRow = pc.inputs.Get().rows[base + lane];
    ItemScratch data;
    KeySource keys;
    WordScratch scratch;
    gpu::Less<uint> less;
    gpu::Plus<uint> add;
    Item sorted = gpu::GroupStableSort(lane, 64u, n, inputRow.x, inputRow.y, data, less);
    gpu::Prefix<uint> scan = gpu::GroupScan(lane, 64u, n, sorted.payload, 0u, scratch, add);
    uint sum = gpu::GroupReduce(lane, 64u, n, sorted.payload, 0u, scratch, add);
    if (lane < n) {
        Result r;
        r.row = uint2(sorted.key, sorted.payload);
        r.begin = gpu::LowerBound(keys, n, sorted.key, less);
        r.end = gpu::UpperBound(keys, n, sorted.key, less);
        r.prefixSum = scan.exclusive;
        r.runSum = sum;
        pc.outputs.Get().rows[base + lane] = r;
    }
}
