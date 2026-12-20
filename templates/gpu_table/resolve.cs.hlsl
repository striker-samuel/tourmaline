// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Copy this file into a pass and replace Item with the mirrored payload.
// The host supplies four 64-bit addresses. See docs/hlsl_gpu_tables.md.
#include "gpu_table.hlsli"

struct Item {
    float4 color;
};
typedef gpu::Row<Item> ItemRow;
typedef gpu::Table<ItemRow, 65536u> Items;
typedef gpu::Table<uint2, 4096u> Requests; // (slot, generation)
typedef gpu::Table<float4, 4096u> Results;

struct Params {
    uint itemSlots; // includes retired slots
    uint requestCount;
    uint resultSlots;
    uint reserved;
};

struct Push {
    GPU_PTR_READ(Params) params;
    GPU_PTR_READ(Items) items;
    GPU_PTR_READ(Requests) requests;
    GPU_PTR_WRITE(Results) results;
};
GPU_PUSH(Push, pc);

// Dispatch ceil(requestCount / 64) groups along X. Each lane owns its output.
// Missing or stale items produce transparent black.
[numthreads(64, 1, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    const Params params = pc.params.Get();
    uint2 key;
    if (!gpu::TryLoad(pc.requests, params.requestCount, tid.x, key))
        return;

    Item item;
    gpu::TryResolve(pc.items, params.itemSlots, gpu::MakeHandle<Item>(key), item);
    gpu::TryStore(pc.results, params.resultSlots, tid.x, item.color);
}
