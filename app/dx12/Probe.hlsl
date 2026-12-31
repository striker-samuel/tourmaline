// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Two uint4 registers keep the four 8-byte references tightly packed.
// An array of uint2 in a cbuffer would have a 16-byte stride.
cbuffer PassConstants : register(b0) {
    uint4 activeRefs;
    uint4 reservedRefs;
};
ByteAddressBuffer inputs[3] : register(t0);
RWByteAddressBuffer outputs[2] : register(u0);

uint2 MaterialRef() {
    return inputs[activeRefs.x].Load2(activeRefs.y);
}

[numthreads(1, 1, 1)]
void Generate(uint3 tid : SV_DispatchThreadID) {
    uint2 material = MaterialRef();
    uint vertices = inputs[NonUniformResourceIndex(material.x)].Load(material.y);
    outputs[activeRefs.z].Store4(activeRefs.w, uint4(vertices, 1, 0, 0));
}

float4 Vertex(uint id : SV_VertexID) : SV_Position {
    float2 positions[3] = {float2(-0.75, -0.75), float2(0, 0.75), float2(0.75, -0.75)};
    return float4(positions[id], 0, 1);
}

float4 Pixel() : SV_Target {
    uint2 material = MaterialRef();
    uint3 rgb = inputs[NonUniformResourceIndex(material.x)].Load3(material.y + 4);
    return float4(asfloat(rgb), 1);
}
