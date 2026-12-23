// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define CONTACT_SHADOW_PASS
#include "common.hlsli"
#include "dof.hlsli"
#include "gpu_platform.hlsli"

// Sun contact shadows (Engine/Rendergraph/contact_shadow.h): the pre-Main
// compute raymarch through terrain-only or final opaque depth, writing
// a per-pixel visibility texture the lit body min()s with the CSM/EVSM
// factor (default_lit_body.hlsli) - the short-range sun occlusion the
// cascade texel size cannot resolve (contact hardening at centimeter
// scale: the leaf lattice over a wall, the ball in the corner, the
// awning's hairline penumbra).
//
// ONE thread per VISIBILITY texel (full or half res - the lit body
// bilinearly upsamples the half-res target, the AO-family pattern).
// Per texel:
//   1. pick the actual source texel center, including at half resolution.
//   2. recover clip coordinates with reversed-Z depth.
//   3. add the projected sun vector directly in clip space. Avoids a
//      world-space round trip when a map is many kilometers across.
//   4. compare LINEAR VIEW-SPACE distances against the scene depth -
//      never raw NDC words against world meters (reversed-Z NDC is
//      nonlinear; the hit test must live in one consistent linear unit:
//      dist = near / max(ndcZ, eps), the ao.hlsli AoViewDist identity);
//   5. accept a hit when the sampled surface sits IN FRONT of the march
//      point (delta > startBias: rejects the receiver's own plane) but
//      not far in front (delta < thickness: the thin-occluder band) -
//      write 0 (occluded) or 1 (visible, the default).
//
// Conventions (the engine standards - see ssgi_diffuse_trace.cs.hlsl's
// coordinate audit): framebuffer y-down NDC (top = -1), uv = ndc*0.5+0.5;
// reversed-Z (1 = near, 0 = far/sky, clear 0); background rejection via
// DofIsBackgroundOrGarbage (NaN fails both range tests, garbage texels
// classify as sky and never occlude).
//
// What v1 deliberately does NOT do (documented gaps, not surprises):
//   - no screen-edge FADING: a march that leaves the frustum keeps
//     visibility 1 (untestable = lit, the conservative choice);
//   - no temporal filtering or jitter. Samples are deterministic.
//   - no normal-based grazing guard: a receiver facing away from the
//     sun marches anyway - its NdotL is 0, the wasted march is the
//     cost, the result is inert.
//
// The march direction is frame.env.sunDirection (TO the sun, the same
// source the fog-shadow ortho uses), NOT lights[0].direction: the pass
// runs before the light buffer is read, and the env sun is the single
// CPU-owned sun state the frame uniforms carry.
//
// Bindless storage write (binding 2 - the shared storage array, same
// slot space as textures[], the evsm_resolve pattern): the element type
// MUST match the target's format exactly or the write is undefined for
// the whole image - the visibility target is R32_Float (see
// contact_shadow.h's format note), so the element is float. The SAME
// bindless index is then SAMPLED by Main's lit body through textures[]
// (the dual visibility evsm_blur proves: one descriptor, both arrays).
[[vk::binding(2, 0)]]
RWTexture2D<float> contactStorage[];

// Must match Engine/Rendergraph/contact_shadow.h ContactShadowPush
// (56 bytes). uint64 BDA leads, all-scalar after (the spirv-val
// straddling-vector hazard discipline).
struct ContactShadowPush
{
    GPU_PTR_READ(FrameUniforms) frameUniforms;
    uint depthTextureIndex;  // full-res opaque depth (the prepass target)
    uint outImageIndex;      // bindless storage index of the visibility
    uint outWidth;           // visibility extent (the dispatch domain)
    uint outHeight;
    float invDepthW;         // 1 / FULL-res depth extent
    float invDepthH;
    float maxDistance;       // march length (m, world units)
    float thickness;         // thin-occluder acceptance band (m)
    float startBias;         // ray start offset + self-hit delta floor (m)
    uint steps;              // march sample count (4..32)
    uint samplerIndex;       // point/clamp (hard depth taps, no filtering)
    uint continuousSurface;
};

GPU_PUSH(ContactShadowPush, sp);

[numthreads(8, 8, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x >= sp.outWidth || tid.y >= sp.outHeight)
        return;

    const FrameUniforms frame = sp.frameUniforms.Get();
    const float2 invOut = float2(1.0f / float(sp.outWidth),
        1.0f / float(sp.outHeight));

    // The receiver: visibility-texel center -> full-res uv window ->
    // y-down NDC -> world. Point tap (a hard occluder test wants exact
    // texels; a filtered depth tap blends unrelated surfaces).
    const float2 invDepth = float2(sp.invDepthW, sp.invDepthH);
    const float2 depthSize = round(rcp(invDepth));
    const float2 uv = (floor((float2(tid.xy) + 0.5f) * invOut * depthSize) + .5f) * invDepth;
    Texture2D depthTex = textures[NonUniformResourceIndex(sp.depthTextureIndex)];
    SamplerState hardSmp = samplers[NonUniformResourceIndex(sp.samplerIndex)];
    const float ndcD = depthTex.SampleLevel(hardSmp, uv, 0).r;

    // Sky/garbage receivers have nothing to shadow: fully lit (never 0 -
    // a background write of 0 would shadow the sky dome's sun glow).
    float visibility = 1.0f;
    if (DofIsBackgroundOrGarbage(ndcD))
    {
        contactStorage[sp.outImageIndex][tid.xy] = visibility;
        return;
    }

    const float2 ndc = uv * 2.0f - 1.0f;
    const float3 toSun = normalize(frame.env.sunDirection.xyz + 1e-9f);
    const float nearPlane = max(frame.nearPlane, 1e-4f);
    const float receiverZ = nearPlane / ndcD;
    const float4 origin = float4(ndc * receiverZ, nearPlane, receiverZ);
    const float4 direction = mul(frame.viewProj, float4(toSun, 0.f));
    // Stop before a contact ray collapses to a couple of screen samples.
    const float2 pixelRate = .5f * depthSize * (direction.xy - ndc * direction.w);
    const float2 rayPixels = pixelRate * (sp.maxDistance / receiverZ);
    // A thick terrain band admits separated leaves at arm's length.
    // Preserve the short, one-texel stride on the thin setting.
    float softRange = sp.continuousSurface ?
        smoothstep(.055f, .16f, sp.thickness) * (1.f - smoothstep(8.f, 16.f, receiverZ)) : 0.f;
    float weight = 1.f;
    float strideScale = 1.f;
    float planeRate = 0.f;
    float depthToSurface = 1.f;
    [branch] if (sp.continuousSurface)
    {
        float span = length(rayPixels);
        weight = smoothstep(4.f, 12.f, span);
        // Close to the ground a fixed metre step skips whole grass blades,
        // stamping their silhouettes once per tap. Bound the spacing to
        // one visibility texel for thin contacts. Broader contacts
        // integrate the gathered depth coverage over a longer footprint.
        float texels = length(rayPixels * invDepth / invOut);
        float spacing = lerp(1.f, 2.4f, softRange);
        strideScale = min(1.f, spacing * float(sp.steps) / max(texels, 1.f));
        // Skirts and silhouette discontinuities have no continuous tangent
        // plane. Reject their receivers using the second depth difference
        // (zero on a slope), converted to metres at this depth.
        const float4 a = depthTex.GatherRed(hardSmp, uv - .5f * invDepth);
        const float4 b = depthTex.GatherRed(hardSmp, uv + .5f * invDepth);
        // Reversed depth is affine on a projected triangle. The sun
        // can dip below that triangle while its smooth normal still
        // receives light. Subtract the plane's own depth excess from
        // each hit so contacts do not draw a grid on rolling terrain.
        // Projected pixel offset at time t is pixelRate * t / clip.w.
        const float2 gradient = .5f * (b.zx - a.xz);
        planeRate = max(0.f, ndcD * direction.w + dot(gradient, pixelRate));
        // Bias in metres normal to the receiver. Looking along a
        // crease magnifies a millimetre of relief into centimetres of
        // view depth. Keep the thin-occluder ceiling in view space.
        const float2 g = gradient * (.5f * depthSize / ndcD);
        const float2 focal = float2(frame.proj[0][0], frame.proj[1][1]);
        const float3 plane = float3(g * focal, 1.f - dot(g, ndc));
        depthToSurface = rsqrt(max(1.f, dot(plane, plane)));
        const float2 bend = abs(a.xz + b.zx - 2.f * ndcD) * (receiverZ / ndcD);
        weight *= 1.f - smoothstep(.5f, 1.5f, max(bend.x,bend.y) / sp.thickness);
    }
    if (weight <= 0.f)
    {
        contactStorage[sp.outImageIndex][tid.xy] = 1.f;
        return;
    }
    const float invSteps = rcp(float(max(sp.steps, 1u)));
    const float stepSize = max(sp.maxDistance, 1e-4f) * strideScale * invSteps;
    // At ground level several consecutive samples can lie within one
    // blade. Measure the blocked length against the contact thickness.
    // Farther out, still require four taps for full coverage.
    const float stepCoverage = min(.25f, stepSize / max(sp.thickness, 1e-5f));
    float coverage = 0.f;
    float foliage = 0.f;

    // The march: fixed step, IGN-free v1 (the initial tuning table - no
    // temporal accumulation to converge, so a per-pixel dither would only
    // shimmer). [loop]: steps is a push uniform, not a compile constant.
    [loop]
    for (uint i = 1u; i <= sp.steps; ++i)
    {
        const float tRay = float(i) * stepSize + sp.startBias;
        const float4 clip = origin + direction * tRay;
        // Behind the camera (w <= 0): untestable, stay lit.
        if (clip.w <= 0.0f)
            break;

        const float2 tapUv = (clip.xy / clip.w) * 0.5f + 0.5f;
        // Offscreen: untestable, stay lit (v1 has no edge fade).
        if (any(tapUv < 0.0f) || any(tapUv > 1.0f))
            break;

        float tapD;
        float support = 1.f;
        [branch] if (sp.continuousSurface)
        {
            // NDC depth is affine across a planar slope. A single nearest
            // texel can be centimetres in front of this ray. Interpolate
            // the four depths without requiring depth filter support.
            const float4 z = depthTex.GatherRed(hardSmp, tapUv);
            const float2 t = frac(tapUv * depthSize - .5f);
            tapD = lerp(lerp(z.w, z.z, t.x), lerp(z.x, z.y, t.x), t.y);
            // A depth jump across a cutout interpolates a fictitious
            // occluder. Reject the discontinuity using the departure
            // from a plane (opposing corners sum equally on slopes).
            float bend = abs((z.x + z.z) - (z.y + z.w)) * (receiverZ / ndcD);
            support = 1.f - smoothstep(.25f * sp.thickness, sp.thickness, bend);
            // A filtered depth between a blade and the ground cannot
            // determine coverage. Test all four depths independently
            // before averaging, without another texture lookup.
            [branch] if (softRange > 0.f)
            {
                float4 inverseDepth = rcp(max(kDofBackgroundEps, z));
                float4 excess = clip.w - nearPlane * inverseDepth;
                float4 above = (excess - planeRate * tRay * inverseDepth)
                             * (receiverZ / clip.w) * depthToSurface;
                float4 leaf = smoothstep(sp.startBias, sp.startBias + .022f, above)
                            * (1.f - smoothstep(.50f * sp.thickness, sp.thickness, excess));
                foliage += dot(leaf, .25f.xxxx) * (1.f - smoothstep(.55f, 1.f, float(i) * invSteps));
            }
        }
        else
            tapD = depthTex.SampleLevel(hardSmp, tapUv, 0).r;
        // Sky taps never occlude (NaN fails the range test too).
        if (DofIsBackgroundOrGarbage(tapD))
            continue;

        // LINEAR view-space distances on both sides of the comparison
        // (the reversed-Z identity dist = near / ndcZ): the march point
        // and the sampled surface measured in the same meters.
        const float rayDist = nearPlane / max(clip.z / clip.w, kDofBackgroundEps);
        const float sceneDist = nearPlane / max(tapD, kDofBackgroundEps);
        const float delta = rayDist - sceneDist;

        // In front of the march point (delta > 0), past the self-hit
        // floor, inside the thin-occluder band: the sun is blocked.
        if (delta > sp.startBias && delta < sp.thickness)
        {
            if (!sp.continuousSurface)
            {
                visibility = 0.f;
                break;
            }
            float extent = max(sp.thickness - sp.startBias, 1e-5f);
            // Excess NDC depth = planeRate * t / clip.w. The same
            // conversion as rayDist - sceneDist cancels clip.w.
            float rise = delta - planeRate * tRay / max(tapD, kDofBackgroundEps);
            // The plane equation was normalised at the receiver,
            // not the tap. Undo perspective magnification on short rays.
            float separation = rise * (receiverZ / clip.w) * depthToSurface;
            float hit = smoothstep(0.f, .5f, (separation - sp.startBias) / extent);
            // A grazing crease that quickly runs out of the thin
            // band is ambiguous. Fade its far boundary as well.
            hit *= smoothstep(0.f, .42f, (sp.thickness - delta) / extent);
            // On the shortened rays a lone thin stem covers only a
            // fraction of the footprint. A solid surface fills it in a
            // few taps. Feather the shortened endpoint as the eye moves.
            float nearWeight = 1.f - strideScale;
            float tail = smoothstep(.7f, 1.f, float(i) * invSteps);
            coverage += hit * support * (1.f - nearWeight * tail);
            float occ = lerp(hit, saturate(coverage * stepCoverage), nearWeight);
            visibility = min(visibility, 1.f - occ * weight);
            if (occ >= 1.f)
                break;
        }
    }

    // A single leaf is translucent. About five centimetres of
    // overlapping stems reach the full contact opacity.
    float tuft = saturate(foliage * min(.21f, stepSize * 21.f));
    visibility = min(visibility, 1.f - .8f * weight * softRange * tuft);
    contactStorage[sp.outImageIndex][tid.xy] = visibility;
}
