// SPDX-License-Identifier: MIT
#define CONTACT_SHADOW_PASS
#include "ssprobes_cache.hlsli"

[[vk::binding(2, 0)]]
RWTexture2D<float4> ssProbesStorage[];

// The clear, request and resolve phases are separate render graph passes.
// Nobody reads modified directory keys until all trace groups have finished.
void SsRequestAt(uint index, int2 p, float d, float3 pos, Texture2D depthTex,
                 FrameUniforms frame, out float3 normal) {
    const float2 invExtent = float2(sp.invDepthW, sp.invDepthH);
    const float3 dx = SsDerivative(depthTex, p, int2(1,0), d, pos, invExtent, frame.invViewProj);
    const float3 dy = SsDerivative(depthTex, p, int2(0,1), d, pos, invExtent, frame.invViewProj);
    const float3 eye = frame.cameraPos - pos;
    normal = cross(dx, dy);
    const float n2 = dot(normal, normal);
    normal = n2 > 1e-20f ? normal * rsqrt(n2) : normalize(eye);
    if (dot(normal, eye) < 0.0f)
        normal = -normal;

    // Use the same quantized normal for request, trace and lookup, including
    // the dominant-axis decision at a diagonal.
    const uint packed = uint(SsPackNormal(normal));
    normal = SsUnpackNormal(float(packed));
    const int4 key = SsKey(pos, normal, frame.cameraPos);
    const uint hash = SsHash(key);
    const uint start = SsBucket(key);
    uint chosen = start;
    uint oldest = 0u;
    bool matched = false;
    [loop] for (uint j = 0; j < SS_WAYS; ++j) {
        const uint slot = start + ((j + (hash >> 16)) & (SS_WAYS - 1u));
        const uint code = sp.cache.Get().entries[slot].normal;
        const uint age = sp.updateIndex - sp.cache.Get().entries[slot].seen;
        if (code != 0u && age <= 120u && all(sp.cache.Get().entries[slot].key == key) &&
            SsCompatible(pos, normal, sp.cache.Get().entries[slot].anchor, code, SsSpacing(key))) {
            chosen = slot;
            matched = true;
            break;
        }
        // Choose an empty way first. Ties use a cell-dependent permutation.
        const uint priority = code == 0u ? 0xffffffffu : age;
        if (j == 0u || priority > oldest) {
            oldest = priority;
            chosen = slot;
        }
    }
    SsRequest request = (SsRequest)0;
    request.pos = pos;
    request.normal = packed;
    request.slot = chosen | (matched ? 0x80000000u : 0u);
    sp.requests.Get().tiles[index] = request;
    // A hit outranks any eviction request, then the lowest tile wins.
    // The following dispatch sees the same winner on every GPU.
    InterlockedMin(sp.claims.Get().owner[chosen], index | (matched ? 0u : 0x80000000u));
}

// One extra surface per tile at most. Test distance to the centre's
// tangent plane in world units: a sloping floor has a large depth range
// without necessarily containing a silhouette.
void SsActivate(uint2 tile, uint index, FrameUniforms frame) {
    const uint edge = index + sp.outWidth * sp.outHeight;
    sp.requests.Get().tiles[edge] = (SsRequest)0;
    const float2 invExtent = float2(sp.invDepthW, sp.invDepthH);
    const float2 pitch = rcp(float2(sp.outWidth, sp.outHeight) * invExtent);
    const float2 centre = (float2(tile) + 0.5f) * pitch;
    const int2 p = int2(centre);
    Texture2D depthTex = textures[NonUniformResourceIndex(sp.depthTextureIndex)];
    const float d = depthTex.Load(int3(p, 0)).r;
    const bool valid = !DofIsBackgroundOrGarbage(d);
    float3 pos = 0.0f;
    float3 normal = 0.0f;
    if (valid) {
        pos = SsUnproject(frame.invViewProj, p, invExtent, d);
        SsRequestAt(index, p, d, pos, depthTex, frame, normal);
    } else {
        sp.requests.Get().tiles[index] = (SsRequest)0;
    }

    // Sample a ring at the centres of the eight outer thirds. Prefer a
    // supported depth layer over a lone outlier. Fixed order breaks ties
    // independently of the ray rotation and update schedule.
    const int2 ring[8] = {
        int2(-1,0), int2(-1,-1), int2(0,-1), int2(1,-1),
        int2(1,0), int2(1,1), int2(0,1), int2(-1,1)
    };
    float depth[8];
    [unroll] for (int i = 0; i < 8; ++i)
        depth[i] = depthTex.Load(int3(int2(centre + ring[i] * (pitch / 3.0f)), 0)).r;

    float best = 0.0f;
    int2 chosen = p;
    float chosenDepth = 0.0f;
    float3 chosenPos = 0.0f;
    [unroll] for (int j = 0; j < 8; ++j) {
        const float z = depth[j];
        if (DofIsBackgroundOrGarbage(z))
            continue;
        const int2 q = int2(centre + ring[j] * (pitch / 3.0f));
        const float3 hit = SsUnproject(frame.invViewProj, q, invExtent, z);
        const float clipW = mul(frame.viewProj, float4(hit, 1.0f)).w;
        const float footprint = SsFootprint(clipW, frame.proj[1][1], float(sp.outHeight));
        const float error = abs(dot(hit - pos, normal));
        if (valid && error < 0.01f + 0.32f * footprint)
            continue;
        const float tolerance = 0.035f * z;
        const float support = float(abs(depth[(j + 7) & 7] - z) < tolerance)
                            + float(abs(depth[(j + 1) & 7] - z) < tolerance);
        // An isolated depth hit can appear on one jitter phase and
        // disappear on the next. Require corroboration before adding a
        // second layer. Keep a lone hit when it is the only geometry.
        if (valid && support < 1.0f)
            continue;
        // Prefer a cardinal sample within an equally coherent layer.
        const float score = 1.0f + support + ((j & 1) == 0 ? 0.25f : 0.0f);
        if (score > best) {
            best = score;
            chosen = q;
            chosenDepth = z;
            chosenPos = hit;
        }
    }
    // A tile centred on sky can still contain a thin opaque surface.
    if (best > 0.0f) {
        float3 extraNormal;
        SsRequestAt(valid ? edge : index, chosen, chosenDepth, chosenPos, depthTex, frame, extraNormal);
    }
}

// Query directional irradiance and directional distance moments with
// DDGI's seam-aware octahedral taps and variance visibility estimator.
float SsSample(uint slot, float3 pos, float3 normal, float spacing,
               uint bins[4], float weights[4], out float3 E) {
    E = 0.0f;
    const uint code = sp.cache.Get().entries[slot].normal;
    const float3 anchor = sp.cache.Get().entries[slot].anchor;
    if (!SsCompatible(pos, normal, anchor, code, spacing))
        return 0.0f;
    const float3 delta = pos - anchor;
    const float3 an = SsUnpackNormal(float(code));
    const float3 receiver = delta + an * (0.03f * spacing);
    const float distance = max(length(receiver), 1e-5f);
    uint momentBins[4];
    float momentW[4];
    DdgiOctBilinearTaps(receiver / distance, SS_RES, momentBins, momentW);
    float2 moments = 0.0f;
    [unroll] for (uint i = 0u; i < 4u; ++i) {
        moments += sp.cache.Get().entries[slot].moments[momentBins[i]] * momentW[i];
        E += sp.cache.Get().entries[slot].irradiance[bins[i]].rgb * weights[i];
    }
    const float visibility = DdgiVisibility(moments, distance);
    const float freshness = 1.0f - smoothstep(32.0f, 120.0f,
        float(sp.updateIndex - sp.cache.Get().entries[slot].seen));
    return visibility * freshness * exp2(-2.0f * dot(delta, delta) / (spacing * spacing));
}

void SsResolve(uint2 tile, uint index, FrameUniforms frame) {
    const SsRequest request = sp.requests.Get().tiles[index];
    if (request.normal == 0u) {
        ssProbesStorage[sp.outImageIndex][tile] = 0.0f;
        ssProbesStorage[sp.outWorldPosIndex][tile] = float4(0, 0, 0, -1);
        return;
    }
    const float3 pos = request.pos;
    const float3 normal = SsUnpackNormal(float(request.normal));
    const int4 key = SsKey(pos, normal, frame.cameraPos);
    const float spacing = SsSpacing(key);
    uint bins[4];
    float weights[4];
    DdgiOctBilinearTaps(normal, SS_RES, bins, weights);
    float3 sum = 0.0f;
    float weight = 0.0f;
    float traceAge = 0.0f;
    const float3 gridPos = pos / spacing;
    const int3 base = int3(floor(gridPos));
    const float3 f = frac(gridPos);
    [loop] for (uint i = 0u; i < 8u; ++i) {
        const int3 off = int3(i & 1u, (i >> 1u) & 1u, i >> 2u);
        const int4 wanted = int4(base + off, key.w);
        const bool centre = all(wanted == key);
        const uint start = centre ? (request.slot & sp.slotMask) : SsBucket(wanted);
        const float3 tri = lerp(1.0f - f, f, float3(off));
        [loop] for (uint j = 0u; j < (centre ? 1u : SS_WAYS); ++j) {
            const uint slot = start + j;
            if (sp.cache.Get().entries[slot].normal == 0u ||
                !all(sp.cache.Get().entries[slot].key == wanted))
                continue;
            float3 E;
            const float w = SsSample(slot, pos, normal, spacing, bins, weights, E);
            if (w <= 0.0f)
                continue;
            const float contribution = w * tri.x * tri.y * tri.z;
            sum += E * contribution;
            weight += contribution;
            if (centre)
                traceAge = float(sp.updateIndex - sp.cache.Get().entries[slot].traced);
            break;
        }
    }
    // A hash loser with no compatible neighbours uses its own trace.
    // Avoid dividing by a vanishing weight at the edge of a cell.
    const float3 estimate = lerp(request.fallback, sum / max(weight, 1e-6f),
                                 smoothstep(0.0f, 0.002f, weight));
    const float2 grid = float2(sp.outWidth, sp.outHeight);
    // Integer loads keep age, normal and irradiance from the same surface.
    // Never read uninitialized history after a resize, camera cut or mode switch.
    float3 history = 0.0f;
    float confidence = 0.0f;
    const float4 prev = mul(frame.prevViewProj, float4(pos, 1.0f));
    if (sp.resetHistory == 0u && prev.w > 1e-6f) {
        const float2 uv = prev.xy / prev.w * 0.5f + 0.5f;
        if (all(uv >= 0.0f) && all(uv < 1.0f)) {
            const float2 g = uv * grid - 0.5f;
            const float step = SsFootprint(prev.w, frame.proj[1][1], grid.y);
            float total = 0.0f;
            // The same surface may switch between centre and edge slots.
            [unroll] for (int i = 0; i < 8; ++i) {
                const int2 offset = int2(i & 1, (i >> 1) & 1);
                const int2 t = int2(floor(g)) + offset;
                if (any(t < 0) || any(t >= int2(grid)))
                    continue;
                const int3 coord = int3(t.x, t.y + (i >> 2) * int(sp.outHeight), 0);
                const float4 old = textures[NonUniformResourceIndex(sp.prevImageIndex)].Load(coord);
                const float4 surface = textures[NonUniformResourceIndex(sp.prevWorldPosIndex)].Load(coord);
                const float3 delta = surface.xyz - pos;
                if (old.w > 0.0f && surface.w >= 0.0f && all(isfinite(old))) {
                    // A grazing tread can lose its last previous tap in one
                    // frame. Fade at the rejection limits instead of toggling
                    // between fully trusted history and a single new sample.
                    const float cosine = dot(normal, SsUnpackNormal(old.a));
                    const float plane = abs(dot(delta, normal)) / (0.005f + 0.15f * step);
                    const float d2 = dot(delta, delta) / (step * step);
                    const float2 f = lerp(1.0f - frac(g), frac(g), float2(offset));
                    const float w = f.x * f.y * smoothstep(0.80f, 0.95f, cosine)
                        * (1.0f - smoothstep(0.65f, 1.25f, plane))
                        * (1.0f - smoothstep(2.25f, 6.25f, d2));
                    history += old.rgb * w;
                    total += w;
                }
            }
            history /= max(total, 1e-6f);
            confidence = smoothstep(0.0f, 0.25f, total);
        }
    }

    // A short final surface history softens changes in the set of active
    // neighbours. The directional cache itself never follows the camera.
    const float3 filtered = lerp(estimate, history, 0.88f * confidence);
    ssProbesStorage[sp.outImageIndex][tile] = float4(filtered, float(request.normal));
    // Keep an unconfirmed edge in history, but wait for a compatible
    // reprojection before publishing it. A cut has no history to check.
    const float metadata = tile.y < sp.outHeight ? traceAge :
        (sp.resetHistory != 0u ? 1.0f : confidence);
    ssProbesStorage[sp.outWorldPosIndex][tile] = float4(pos, metadata);
}

[numthreads(8, 8, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    if (sp.phase == 0u) {
        const uint slot = tid.x + tid.y * 256u;
        if (slot > sp.slotMask)
            return;
        sp.claims.Get().owner[slot] = 0xffffffffu;
        if (sp.updateIndex == 0u) {
            sp.cache.Get().entries[slot].normal = 0u;
            sp.cache.Get().entries[slot].seen = 0u;
        }
        return;
    }
    const uint rows = sp.phase == 1u ? sp.outHeight : 2u * sp.outHeight;
    if (tid.x >= sp.outWidth || tid.y >= rows)
        return;
    const uint index = tid.y * sp.outWidth + tid.x;
    if (sp.phase == 1u)
        SsActivate(tid.xy, index, sp.frameUniforms.Get());
    else
        SsResolve(tid.xy, index, sp.frameUniforms.Get());
}
