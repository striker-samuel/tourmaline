// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Constant inputs let the CPU-only test check every predicate in DXC's
// optimized SPIR-V. Invalid accesses must leave only the result store.
#include "gpu_table.hlsli"

struct Record { uint data; uint3 reserved; };
typedef gpu::Table<gpu::Row<Record>, 4u> Records;
struct Push { GPU_PTR(Records) records; };
GPU_PUSH(Push, pc);
RWStructuredBuffer<uint> results : register(u0);

[numthreads(1, 1, 1)]
void mainCS() {
    gpu::Slice slice;
    uint slot;
    Record value = (Record)0;
    value.data = 37u;
    gpu::Row<Record> row = gpu::MakeRow(value, 9u);
    uint ok = 0u;
    if (gpu::TryFrameSlice(16u, 1u, 8u, 5u, slice)) ok |= 1u;
    if (gpu::TryIndex(16u, slice, 4u, slot) && slot == 12u) ok |= 2u;
    if (!gpu::TryIndex(16u, slice, 5u, slot) && slot == 0u) ok |= 4u;
    if (gpu::Matches(row, 9u) && row.value.data == 37u) ok |= 8u;
    if (!gpu::Matches(row, 8u)) ok |= 16u;
    if (!gpu::IsLive(gpu::MakeRow(value, 0u))) ok |= 32u;
    if (!gpu::TryFrameSlice(16u, 2u, 8u, 1u, slice)) ok |= 64u;
    if (!gpu::ContainsRange(0xffffffffu, 0xfffffffeu, 8u)) ok |= 128u;
    if (gpu::ContainsRange(16u, 16u, 0u)) ok |= 256u;
    if (!gpu::TryFrameSlice(16u, 0u, 0u, 0u, slice)) ok |= 512u;
    if (!gpu::TryFrameSlice(16u, 0u, 8u, 9u, slice)) ok |= 1024u;
    row.identity = uint4(9u, 0u, 0u, 0u);
    if (!gpu::Matches(row, 9u)) ok |= 2048u;
    if (!gpu::TryStore(pc.records, 8u, 4u, row)) ok |= 4096u;
    if (!gpu::TryLoad(pc.records, 0u, 0u, row) && row.value.data == 0u) ok |= 8192u;
    gpu::Handle<Record> invalid;
    invalid.slot = 0u;
    invalid.generation = 0u;
    if (!gpu::TryResolve(pc.records, 4u, invalid, value) && value.data == 0u) ok |= 16384u;
    if (!gpu::TryLoadLive(pc.records, 3u, 3u, value) && value.data == 0u) ok |= 32768u;
    results[0] = ok;
}
