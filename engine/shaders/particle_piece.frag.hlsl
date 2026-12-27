// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
float4 mainPS(float4 clip : SV_Position, float3 color : COLOR0) : SV_Target0 {
    return float4(color,1);
}
