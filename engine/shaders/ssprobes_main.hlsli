// SPDX-License-Identifier: MIT
#include "ssprobes_cache.hlsli"

// One group per activation. Requests sharing a compatible anchor reuse the
// elected group's result. A hash collision can cost one transient trace but
// can never replace a visible hit or borrow another surface's radiance.
static const uint SS_RAYS = 32;
groupshared float3 directions[SS_RAYS];
groupshared float3 radiances[SS_RAYS];
groupshared float distances[SS_RAYS];

[numthreads(SS_RAYS, 1, 1)]
void mainCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    const uint index = group.y * sp.outWidth + group.x;
    const SsRequest request = sp.requests.Get().tiles[index];
    if (request.normal == 0u)
        return;

    const FrameUniforms frame = sp.frameUniforms.Get();
    const uint slot = request.slot & sp.slotMask;
    const uint claim = sp.claims.Get().owner[slot];
    const uint owner = claim & 0x7fffffffu;
    const bool resident = (claim & 0x80000000u) == 0u;
    const float3 normal = SsUnpackNormal(float(request.normal));
    const int4 key = SsKey(request.pos, normal, frame.cameraPos);
    const float spacing = SsSpacing(key);
    const bool store = owner == index;
    if (!store) {
        const SsRequest chosen = sp.requests.Get().tiles[owner];
        const float3 other = SsUnpackNormal(float(chosen.normal));
        // A losing miss can share the winner's new anchor only if the
        // planes agree. Two parallel surfaces can occupy the same cell.
        const bool sameResident = (request.slot & 0x80000000u) != 0u;
        if (sameResident || (!resident && all(SsKey(chosen.pos, other, frame.cameraPos) == key) &&
            SsCompatible(request.pos, normal, chosen.pos, chosen.normal, spacing)))
            return;
    }

    // Retain the first actual surface hit. Snapping to a cell centre can
    // put the ray origin behind a wall. Moving it with the tile swims.
    const bool reuse = store && resident;
    float3 anchor = request.pos;
    uint code = request.normal;
    uint samples = 0u;
    if (reuse) {
        const uint elapsed = sp.updateIndex - sp.cache.Get().entries[slot].traced;
        const uint mask = sp.updateDivisor - 1u;
        const bool scheduled = ((DdgiMix(slot) + sp.updateIndex) & mask) == 0u;
        if (lane == 0u)
            sp.cache.Get().entries[slot].seen = sp.updateIndex;
        if (!scheduled && elapsed < sp.updateDivisor)
            return;
        anchor = sp.cache.Get().entries[slot].anchor;
        code = sp.cache.Get().entries[slot].normal;
        if (elapsed <= max(16u, sp.updateDivisor))
            samples = sp.cache.Get().entries[slot].updates;
    }
    const float3 n = SsUnpackNormal(float(code));
    const uint seed = SsHash(key) ^ DdgiMix(sp.updateIndex);
    const float2 phase = float2(DdgiMix(seed) >> 8, DdgiMix(~seed) >> 8) / 16777216.0f;
    const float3 dir = SsDirection(n, phase, lane, SS_RAYS);
    const DdgiRay path = TraceProbePath(frame, sp.rayMaterials, sp.positions, sp.indices,
        anchor + n * 0.004f, dir, 512.0f, DdgiMix(seed + lane),
        sp.bounces, sp.indirectScale, sp.sunScale, (DdgiTerrain)0, sp.frameUniforms);
    directions[lane] = dir;
    radiances[lane] = all(isfinite(path.radiance)) ? max(path.radiance, 0.0f) : 0.0f;
    // Visibility is local to the interpolation stencil. Including a 512 m
    // miss in these moments would wash out blockers a few cm away.
    distances[lane] = clamp(path.distance, 0.0f, 2.0f * spacing);
    GroupMemoryBarrierWithGroupSync();

    if (lane >= (store ? SS_BINS : 1u))
        return;
    const float3 axis = store ? DdgiBinDirection(lane, SS_RES) : n;
    float3 sum = 0.0f;
    float2 moments = 0.0f;
    float cosineSum = 0.0f;
    float weightSum = 0.0f;
    [loop] for (uint r = 0; r < SS_RAYS; ++r) {
        const float cosine = saturate(dot(axis, directions[r]));
        sum += radiances[r] * cosine;
        cosineSum += cosine;
        const float w = pow(cosine, 16.0f);
        const float d = distances[r];
        moments += w * float2(d, d * d);
        weightSum += w;
    }
    float3 E = sum * (DDGI_PI / max(cosineSum, 1e-6f));
    if (!store) {
        sp.requests.Get().tiles[index].fallback = E;
        return;
    }
    moments /= max(weightSum, 1e-8f);
    if (samples > 0u) {
        const float alpha = max(0.20f, rcp(float(samples + 1u)));
        E = lerp(sp.cache.Get().entries[slot].irradiance[lane].rgb, E, alpha);
        moments = lerp(sp.cache.Get().entries[slot].moments[lane], moments, alpha);
    }
    sp.cache.Get().entries[slot].irradiance[lane] = float4(E, 1.0f);
    sp.cache.Get().entries[slot].moments[lane] = moments;
    if (lane == 0u) {
        sp.cache.Get().entries[slot].key = key;
        sp.cache.Get().entries[slot].anchor = anchor;
        sp.cache.Get().entries[slot].normal = code;
        sp.cache.Get().entries[slot].seen = sp.updateIndex;
        sp.cache.Get().entries[slot].traced = sp.updateIndex;
        sp.cache.Get().entries[slot].updates = min(samples + 1u, 32u);
    }
}
