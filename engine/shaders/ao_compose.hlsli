// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Vulkan dynamic rendering consumes a fixed output signature. A runtime
// branch alone cannot remove an unused location from a SPIR-V entry point.
#ifndef AO_OUTPUTS
#define AO_OUTPUTS 3
#endif
struct PSOut {
    float4 outColor : SV_Target0;
#if AO_OUTPUTS >= 2
    float4 outEnvSpec : SV_Target1;
#endif
#if AO_OUTPUTS == 3
    float4 outDiffuseAmbient : SV_Target2;
#endif
};

// Both replacement passes must subtract the *post*-AO slice of the HDR.
// Specular is present whenever the diffuse replacement is requested.
void WriteAoSlices(inout PSOut result, int2 px, uint envIndex, float3 ambient, float aoEff, bool sky) {
#if AO_OUTPUTS >= 2
    float4 spec = textures[NonUniformResourceIndex(envIndex)].Load(int3(px, 0));
    result.outEnvSpec = sky ? spec : float4(spec.rgb * aoEff, 1.0f);
#if AO_OUTPUTS == 3
    result.outDiffuseAmbient = float4(max(ambient - spec.rgb, 0.0f) * aoEff, 1.0f);
#endif
#endif
}
