// SPDX-License-Identifier: MIT
#pragma once

// A fixed millimetre bias can round back to the receiver in world space.
// For a unit direction, the largest component is at least 1/sqrt(3).
// One relative float epsilon on that axis therefore clears half an ULP.
// Use that axis alone so a large horizontal translation doesn't inflate
// the bias for a vertical ray.
float3 OffsetRayOrigin(float3 p, float3 direction, float bias)
{
    const float3 a = abs(direction);
    const float coordinate = a.x >= max(a.y, a.z) ? p.x : (a.y >= a.z ? p.y : p.z);
    const float minimum = abs(coordinate) * 1.1920928955078125e-7f;
    return p + direction * max(bias, minimum);
}
