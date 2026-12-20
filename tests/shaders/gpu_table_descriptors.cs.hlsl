// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "gpu_table.hlsli"
struct Record { uint4 data; };
typedef gpu::Row<Record> RecordRow;
StructuredBuffer<RecordRow> inputs : register(t0);
RWStructuredBuffer<RecordRow> scratch : register(u1);
RWStructuredBuffer<Record> outputs : register(u2);

[numthreads(64, 1, 1)]
void mainCS(uint3 id : SV_DispatchThreadID) {
    Record base, factor;
    if (gpu::TryResolve(inputs, 64u, gpu::MakeHandle<Record>(uint2(id.x, 3u)), base) &&
        gpu::TryLoadLive(scratch, 64u, id.x, factor)) {
        base.data *= factor.data;
        gpu::TryStore(outputs, 64u, id.x, base);
    }
}
