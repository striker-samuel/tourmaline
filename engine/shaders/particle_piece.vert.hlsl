// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "meshparticles.hlsli"

struct PieceVertex { float4 position; float4 normal; };
struct PieceMesh { PieceVertex v[65536]; };
struct PiecePush {
    GPU_PTR_READ(MeshParticleBuffer) particles;
    GPU_PTR_READ(PlacementVisibleBuffer) visible;
    GPU_PTR_READ(PieceMesh) mesh;
    GPU_PTR_READ(RenderViewBuffer) camera;
};
GPU_PUSH(PiecePush, pc);
struct Vertex { float4 clip : SV_Position; float3 color : COLOR0; };
Vertex mainVS(uint vertex : SV_VertexID, uint instance : SV_InstanceID) {
    MeshParticleGpu p = pc.particles.Get().p[pc.visible.Get().v[instance]];
    PieceVertex v = pc.mesh.Get().v[vertex];
    float3x3 R = MeshParticleQuatMatrix(p.rot);
    float3 world = mul(R,v.position.xyz)*p.velSize.w + p.posLife.xyz;
    float3 n = mul(R,v.normal.xyz);
    Vertex o;
    o.clip=mul(pc.camera.Get().views[0].m_viewProjectionMatrix,float4(world,1));
    float diffuse = saturate(dot(n,normalize(float3(0.35,0.8,0.55))));
    o.color = p.colorEmit.rgb * (0.25 + 0.9*diffuse + p.colorEmit.w);
    return o;
}
