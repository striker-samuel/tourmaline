// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "meshparticles.hlsli"

struct PieceVertex { float4 position; float4 normal; };
struct PieceMesh { PieceVertex v[65536]; };
struct PieceView {
    RenderView view;
    float4 toSun;
    float4 sun;
    float4 sky;
};
struct PiecePush {
    GPU_PTR_READ(MeshParticleBuffer) particles;
    GPU_PTR_READ(PlacementVisibleBuffer) visible;
    GPU_PTR_READ(PieceMesh) mesh;
    GPU_PTR_READ(PieceView) camera;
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
    o.clip=mul(pc.camera.Get().view.m_viewProjectionMatrix,float4(world,1));
    float diffuse = saturate(dot(n,normalize(pc.camera.Get().toSun.xyz + 1e-9)));
    o.color = p.colorEmit.rgb * (pc.camera.Get().sky.rgb +
                                 diffuse * pc.camera.Get().sun.rgb + p.colorEmit.w);
    return o;
}
