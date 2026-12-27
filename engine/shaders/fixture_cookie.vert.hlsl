// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Positive-height Vulkan viewport: +up maps to increasing V, as in SpotConeUV.
struct CookiePush { float invTanOuter; float nearPlane; };
[[vk::push_constant]] ConstantBuffer<CookiePush> cookie;
float4 mainVS([[vk::location(0)]] float3 p : POSITION) : SV_Position
{
    return float4(p.xy * cookie.invTanOuter, cookie.nearPlane, p.z);
}
