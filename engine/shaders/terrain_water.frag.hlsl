// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_NOPC
#define TERRAIN_WATER
#define TERRAIN_WATER_PIXEL
#include "light.hlsli"
#include "common.hlsli"
#include "surface_debug.hlsli"
#include "environment.hlsli"
#include "shadows.hlsli"
#include "terrain_push.hlsli"
#include "terrain_shadow.hlsli"
#include "terrain_swash.hlsli"
#include "terrain_water_palette.hlsli"
#include "ocean_mirror.hlsl.h"

struct WaterIn {
    float4 pos : SV_Position;
    [[vk::location(0)]] float4 worldInlet : TEXCOORD0; // world position, incoming aeration
    [[vk::location(1)]] nointerpolation float3 skyScale : TEXCOORD1;
    // At grazing angles a thin triangle may cover only one MSAA sample.
    // Keep the palette inside that triangle so extinction cannot extrapolate
    // below zero and amplify light exponentially. Leave position and its
    // derivatives at pixel centres for wave filtering.
    [[vk::location(2)]] centroid float4 deep : TEXCOORD2;
    [[vk::location(3)]] centroid float4 shallows : TEXCOORD3;
    [[vk::location(4)]] float4 river : TEXCOORD4;
    [[vk::location(5)]] float4 flow : TEXCOORD5;
};

// The detailed bed has 16 quads on each of the 8 leaves per root.
// Reconstruct its diagonal around shallow banks. Interpolating the
// atlas directly can put the foam several metres away from the shore.
float RiverBedNear(float2 uv)
{
    float grid = float(pcT.blocksPerAxis) * 128.f;
    float2 cell = uv * grid;
    float2 w = frac(cell);
    bool upper = w.x + w.y > 1.f;
    float2 a = (floor(cell) + (upper ? 1.f : 0.f)) / grid;
    float step = (upper ? -1.f : 1.f) / grid;
    w = upper ? 1.f-w : w;
    float y = TerrainHeight01(pcT.atlasSlot, a);
    float x = TerrainHeight01(pcT.atlasSlot, a + float2(step,0.f));
    float z = TerrainHeight01(pcT.atlasSlot, a + float2(0.f,step));
    return pcT.baseY + (y + dot(w, float2(x-y,z-y))) * pcT.range;
}

// Ripples animate shading on fixed geometry. By design they emit no
// wave motion vectors. Temporal passes retain the opaque prepass velocity.

// Air to fresh water. Unpolarized parallel and perpendicular components.
// The same indices determine the refracted view ray and its radiance scale.
static const float kEta = 1.0f / 1.333f;
static const float kInvPi = 1.0f / 3.14159265f;

float WaterCosT(float cosI)
{
    return sqrt(1.0f - kEta * kEta * (1.0f - cosI * cosI));
}

float WaterFresnel(float cosI)
{
    float cosT = WaterCosT(cosI);
    float rs = (kEta * cosI - cosT) / (kEta * cosI + cosT);
    float rp = (cosI - kEta * cosT) / (cosI + kEta * cosT);
    return 0.5f * (rs * rs + rp * rp);
}

// Cook-Torrance with correlated Smith masking. Include the incident cosine.
// Broadening the normalized GGX distribution preserves the sun's energy as
// the waves become subpixel. The solar disc subtends half its angle in H.
float WaterSun(float3 N, float3 V, float3 L, float NoV, float alpha2, float discCos)
{
    float NoL = saturate(dot(N, L));
    float3 H = (V + L) * rsqrt(max(dot(V + L, V + L), 1e-8f));
    float NoH = saturate(dot(N, H));
    float VoH = saturate(dot(V, H));
    float a2 = alpha2 + (discCos > 0.0f ? 0.5f * (1.0f - discCos) : 0.0f);
    float d = (1.0f - NoH * NoH) + NoH * NoH * a2;
    float D = kInvPi * a2 / (d * d);
    float gv = NoL * sqrt(NoV * NoV * (1.0f - alpha2) + alpha2);
    float gl = NoV * sqrt(NoL * NoL * (1.0f - alpha2) + alpha2);
    return WaterFresnel(VoH) * D * (0.5f * NoL / max(gv + gl, 1e-5f));
}

// A distant pixel covers many crests. Integrate their reflected sun over
// a finite disc rather than evaluating a point light on a flat mirror.
// The half-vector slope selects the facets that can reflect into the eye.
// The projected area of the disc converts its visible radiance to incident
// irradiance. The near-field BRDF still resolves individual moving waves.
float OceanGlitter(float3 V, float3 L, float discCos, float bands)
{
    float radius2 = discCos > 0.f ? 2.f * (1.f - discCos) : .000022f;
    float3 sum = V + L;
    float slope2 = dot(sum.xz, sum.xz) / max(1e-6f, sum.y * sum.y);
    float variance = .009f + .25f * radius2;
    float distribution = exp(-slope2 / variance) / variance;
    float fresnel = WaterFresnel(saturate(.5f * length(sum)));
    float response = fresnel * distribution * radius2 / max(.18f, 4.f * V.y);
    float glint = exp2(6.f * bands - .9f);
    return (1.f - exp2(-1.44f * response * glint)) * smoothstep(.01f, .067f, V.y);
}

// Long wave groups break up the reflection after individual waves filter
// away. Keep all frequencies in world metres, including in an orbit shot.
float OceanBands(float2 p, float footprint, float time)
{
    p -= time * float2(2.4f, .85f);
    return TerrainGrain(p, footprint, 190.f, float2(.96f,.28f)).x
         + TerrainGrain(p, footprint, 640.f, float2(.8f,-.6f)).x
         + TerrainGrain(p, footprint, 2030.f, float2(.28f,.96f)).x;
}

// From the mountain the footprint can be hundreds of metres along the
// view ray but only a few metres across it. Resolve the elongated wind
// streaks in their own basis. Once individual waves filter out, a small
// residual tilt changes the reflected sky without adding a solar term.
float3 OceanSwellBands(float2 p, float footprint, float time)
{
    const float2 wind = float2(.96f, .28f);
    const float2 normal = float2(-.28f, .96f);
    float2 s = p - time * float2(2.4f, .85f);
    float2 local = float2(dot(wind, s)*.43f, dot(normal, s));
    float span = max(length(ddx(local)), length(ddy(local)));
    [branch] if (footprint <= 2.f)
        return 0.f;
    float3 fetch = TerrainGrain(s, footprint, 970.f, wind);
    local.y += fetch.x * 126.f;
    float3 roll = TerrainGrain(local, span, 225.f, float2(.96f, .28f));
    float3 chop = TerrainGrain(local, span, 76.f, float2(1.f, 0.f));
    float3 group = .72f * roll + chop;
    float2 slope = .43f * group.y * wind + group.z * normal;
    return float3(group.x + .61f * fetch.x, slope + .22f * fetch.yz);
}

// The fallback sky is visible outside the mirror and behind gaps in it.
// Approximate the dome's scattering with one optical column along the
// reflected direction. Use the same transmission to the sun as the
// direct lobe below. Only the latter should reflect the solar disc.
float3 WaterSky(float3 R, float3 L, EnvironmentFrameData env, float3 skyScale,
                float4 air, float2 scaleHeight, float3 toSun, float seaMix)
{
    if (env.fogEndAndFlags.y < 0.5f)
        return 0;
    float3 skyDir = float3(R.x, abs(R.y), R.z);
    float3 base = EvaluateSkyGradient(skyDir, env);
    // Keep twilight, inland water and the zero-density sky on the
    // authored gradient. A grazing light needs a full sunset integral.
    float daylight = seaMix * smoothstep(.015f,.22f,L.y);
    [branch] if (daylight > 0.f && env.sunColor.w > 0.f && any(air.xy > 0.f))
    {
        float2 column = air.xy * AtmosphereOutwardColumn(kAtmosphereRadius + air.w,
                                                          air.w, skyDir.y, scaleHeight);
        float3 rayleigh = kAtmosphereRayleigh * column.x;
        float3 tau = rayleigh + kAtmosphereMieExtinction * column.y;
        // A rough surface spreads the narrow forward phase around the sun.
        float2 phase = AtmospherePhase(clamp(dot(skyDir, L), -1.f, 1.f), min(.62f, air.z));
        float3 scatter = rayleigh * phase.x + kAtmosphereMieScatter * column.y * phase.y;
        float3 source = max(env.sunColor.rgb, 0.f) * env.sunColor.w * toSun;
        source *= max(env.skyZenith.rgb, 0.f) / float3(.35f, .50f, .70f);
        float3 radiance = source * (max(env.skyZenith.w,0.f)/600.f)
                        * scatter * ((1.f-exp(-tau)) / max(tau,1.e-7f));
        // Seen along the horizon, successive swells hide most of the
        // reflected sky on their backs. Leave the low-frequency gradient
        // in those troughs and show scattered light on the tilted faces.
        float skyView = lerp(.083f,.28f,smoothstep(.04f,.31f,skyDir.y));
        base = lerp(base, radiance, skyView * daylight);
    }
    return base * skyScale;
}

// Gravity wave dispersion, omega^2 = g k. Cross-seas and phase modulation
// break up long regular wave trains. Fade before the wavelength aliases.
float2 Wave(float2 p, float footprint, float2 dir, float wavelength, float t, float phase)
{
    float k = 6.2831853f / wavelength;
    float a = dot(p, dir) * k - sqrt(9.81f * k) * t + phase;
    float fade = 1.0f - smoothstep(0.13f, 0.5f, footprint / wavelength);
    return dir * fade * cos(a);
}

// Advect different bands along the wind. Stretch the crests across
// the flow and rotate each lattice to break up parallel wave trains.
float2 Ripple(float2 p, float footprint, float2 wind, float spacing, float speed, float time)
{
    float2 crossWind = float2(-wind.y, wind.x);
    float2 q = float2(dot(p, wind) - time * speed, dot(p, crossWind) * 0.39f);
    float2 gradient = TerrainGrain(q, footprint, spacing, float2(0.8f, 0.6f)).yz;
    return wind * gradient.x + crossWind * (0.39f * gradient.y);
}

// A steep change in the wave normal can sweep the mirror lookup across a
// sunlit ridge in one pixel. Integrate along the projected vertical, where
// slope changes at grazing incidence stretch the reflection most. Filter
// coverage together with radiance so a gap still admits the sky.
float4 WaterMirror(uint slot, float2 uv, float2 stride, float2 across)
{
    float4 sum = 4.0f * textures[NonUniformResourceIndex(slot)].SampleLevel(
        samplers[2], uv, 0);
    [unroll]
    for (int i = 1; i <= 3; ++i)
    {
        // Reuse the same three symmetric tap pairs for the horizontal
        // spread of rough seas. The center of mass stays on the ray.
        float2 delta = float(i) * stride + (i == 2 ? -1.5f : 1.f) * across;
        sum += float(4 - i) * (
            textures[NonUniformResourceIndex(slot)].SampleLevel(samplers[2], uv - delta, 0) +
            textures[NonUniformResourceIndex(slot)].SampleLevel(samplers[2], uv + delta, 0));
    }
    return sum * (1.0f / 16.0f);
}

// Use the displaced triangle for geometry and the wave slope for shading.
float3 WaterGeometryNormal(float3 p, float3 toEye)
{
    float3 n = cross(ddx(p), ddy(p));
    n *= rsqrt(max(dot(n, n), 1.e-20f));
    return dot(n, toEye) < 0.f ? -n : n;
}

[earlydepthstencil]
float4 mainPS(WaterIn input, out float4 aoTerm : SV_Target1, out float4 envSpec : SV_Target2) : SV_Target0
{
    // Opaque water replaces the ground exports. Swash attenuates the
    // underlying exports by exactly the same coverage as the HDR target.
    aoTerm = envSpec = float4(0,0,0,1);
    FrameUniforms frame = pcT.frameUniforms.Get();
    EnvironmentFrameData env = frame.env;
    float3 P = input.worldInlet.xyz;
    float2 p = P.xz;
    float2 uv = (p - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
    const bool river = pcT.waterModel == WATER_RIVER;
    const bool ocean = pcT.waterModel == WATER_OCEAN;
    float lakeMirror = asfloat(pcT.mirrorWeightAndOcean & 0x7fffffffu);
    // The river crosses the sea as a sloping opaque ribbon. Give it the
    // plane's wave phase, optics and receiver as it approaches sea level.
    // The overlap is defined by elevation, independent of segment length.
    bool tidal = river && (pcT.mirrorWeightAndOcean & 0x80000000u) != 0u;
    float seaMix = ocean ? 1.f : 0.f;
    [branch] if (tidal && P.y - pcT.waterLevel < 2.8f)
    {
        // Tidal fingers carry the colour of the sea up the channel.
        // Keep the crossing of the two meshes exactly marine in all bands.
        float eddy = TerrainGrain(p, 0.f, 31.f, float2(.8f,.6f)).x;
        float reach = clamp(1.86f + 2.1f*eddy, .9f, 2.8f);
        seaMix = 1.f - smoothstep(.055f, reach, P.y - pcT.waterLevel);
    }
    float fresh = 1.f - seaMix;
    bool onMap = all(uv >= 0.0f) && all(uv <= 1.0f);
    float ground = pcT.baseY + TerrainHeight01(pcT.atlasSlot, saturate(uv)) * pcT.range;
    float depth = max(P.y - ground, 0.0f);
    if (ocean && !onMap)
        depth += length(uv - saturate(uv)) / pcT.invWorldSize * 0.08f;
    float distanceToEye = length(frame.cameraPos - P);
    [branch] if (river && fresh > 0.f && onMap && depth < 6.f && distanceToEye < 64.f)
    {
        float nearBed = RiverBedNear(uv);
        float blend = (1.f-smoothstep(3.f,6.f,depth)) * (1.f-smoothstep(30.f,64.f,distanceToEye));
        depth = max(P.y - lerp(ground, nearBed, blend * fresh), 0.f);
    }
    float3 V = (frame.cameraPos - P) / max(distanceToEye, 0.0001f);
    float3 L = normalize(env.sunDirection.xyz + 1e-9f);
    float t = frame.time;
    float2 dx = ddx(p), dy = ddy(p);
    float footprint = max(length(dx), length(dy));
    // A grazing ray may travel metres per pixel along the surface while
    // adjacent pixels across the current resolve millimetres. Retain the
    // cross-flow structure, but limit the anisotropy at the horizon.
    float fall = river ? fresh * smoothstep(.07f,.23f,input.flow.z) : 0.f;
    float span = sqrt(abs(dx.x*dy.y - dx.y*dy.x));
    footprint = lerp(footprint, clamp(1.35f*span, .19f*footprint, footprint), fall);
    [branch] if (pcT.waterModel == WATER_SWASH)
    {
        float2 outward = input.river.xy;
        float band = input.river.z;
        float reach = (band - SwashWaterline) * input.shallows.w;
        float bedDepth = pcT.waterLevel - ground;
        // The narrow strands tolerate less anisotropy than the broad wash.
        float strandFootprint = clamp(1.45f*span, .47f*footprint, footprint);
        footprint = clamp(1.45f*span, .26f*footprint, footprint);
        float crest = input.deep.x;
        float strength = input.deep.z;
        float runup = input.deep.w;
        float shoal = SwashShoal(bedDepth);
        SwashFoam froth = SwashFroth(p, footprint, outward, runup, input.shallows.z,
                                    input.deep.y, crest, shoal);

        // Filter the narrow leading edge at constant integrated opacity.
        // A zero contour of filtered noise would otherwise turn solid.
        float run = .24f + 1.02f*(1.f-runup) + .40f*froth.patches;
        float edge = reach - run + .74f*froth.lace + .31f*froth.bubbles + .11f*froth.fine;
        float blur = min(.66f,.46f*footprint);
        float fringe = (1.f-smoothstep(.032f,.13f+blur,abs(edge))) * (.162f/(.162f+blur));
        float web = 1.f-smoothstep(.018f,.086f,abs(froth.bubbles+.39f*froth.lace+.35f*froth.fine));
        web = lerp(web,.19f,smoothstep(.06f,.19f,footprint));
        float sheet = smoothstep(-.08f,.32f,edge) * (1.f-smoothstep(.27f,.96f,bedDepth));
        float wash = max(fringe*(.42f+.48f*froth.beads),sheet*(.045f+.38f*web+.17f*froth.beads));
        wash *= (.41f+.59f*froth.broken) * (.74f+.26f*strength);
        float rim = max(froth.lip,wash);

        // Break the cap into pockets and bright filaments using the same
        // moving fields as the spray. Widen each contour with the pixel
        // footprint and reduce its height to preserve coverage.
        float scale = rcp(1.f + 30.4f*strandFootprint);
        float cell = (froth.fine + .22f*froth.bubbles - .11f*froth.lace)*scale;
        float strand = (1.f-smoothstep(.02f,.105f,abs(cell)))*scale;
        float channels = .48f*(web-.19f) - .18f*(froth.beads-.5f);
        rim = saturate(rim + froth.lip*channels*(1.f-smoothstep(.042f,.13f,strandFootprint)));
        // Three fields compete for entrained air. The two sides of the
        // bubble field and a returning current meet at Y-shaped junctions.
        // A small gap between the top two scores marks a filament.
        float a = abs(froth.bubbles + .11f*froth.lace + .46f*froth.fine);
        float b = froth.current - .67f*froth.fine + .09f*froth.patches;
        float gap = abs(a - max(-a,b));
        float lace = (1.f-smoothstep(.008f,.099f,gap*scale))*scale;
        float cells = saturate(.04f + .77f*lace + .23f*strand + .08f*froth.beads);
        float border = fringe*(.28f + .26f*froth.beads + .52f*lace + .39f*strand);
        float returnFlow = max(sheet*cells,border)*(.51f+.49f*froth.broken)*(.78f+.22f*strength);
        float surge = froth.lip*(.61f+.63f*lace+.19f*froth.beads+.32f*strand+2.25f*froth.current);
        // Keep the established wider channels as the fine field filters away.
        float resolved = (1.f-smoothstep(.015f,.052f,strandFootprint))*(.58f+.42f*froth.broken);
        rim = saturate(lerp(rim,max(returnFlow,surge),resolved));
        // A spilling breaker entrains air in pockets along the moving lip.
        // Fine bubbles catch light in groups, leaving holes between them.
        float packet = smoothstep(-.08f,.29f,.87f*froth.lace+.53f*froth.patches+.48f*froth.bubbles);
        float spume = smoothstep(.026f,.28f,.31f*froth.bubbles+.84f*froth.fine
                                           +1.25f*froth.current+.16f*froth.lace);
        float flecks = max(strand,spume);
        float spill = froth.front * sqrt(froth.cap) * (.04f+.96f*packet) * (.28f+.72f*flecks);
        // Negative phase cosine follows the peak. Leave small rafts of
        // thinning foam in the trough before the next wave reaches the beach.
        float wake = shoal * saturate(.19f-.85f*input.shallows.z+.31f*froth.lace) * (.61f+.39f*runup);
        float rafts = wake * packet * (.11f*lace+.14f*strand+.46f*spume*froth.beads);
        float holes = (1.f-packet) * (1.f-froth.beads) * min(froth.lip,rim);
        float air = .91f*max(spill,rafts)*(1.f-rim) + .28f*fringe*flecks - holes;
        rim = saturate(rim + air*(1.f-smoothstep(.045f,.15f,strandFootprint)));
        float face = smoothstep(.035f,.46f,crest) * (.33f+.19f*froth.front);
        float green = face * (1.f-smoothstep(.08f,.60f,rim));
        float alpha = (rim + green) * input.river.w
                    * smoothstep(-.02f,.06f,bedDepth)
                    * smoothstep(0,.12f,band) * (1.f-smoothstep(.78f,1.f,band));
        float3 fogHdr;
        float fogDensity;
        float2 tilt = -outward * input.shallows.y;
        float3 normal = normalize(float3(tilt.x,1.f,tilt.y));
        float3 sky = EnvSurfaceLighting(P, normal, frame, fogHdr, fogDensity);
        float visibility = TerrainSunVisibility(P, normal, L, input.pos.xy);
        if (onMap && pcT.hfShadow >= 2 && L.y > 0 && visibility > 0)
            visibility = min(visibility, TerrainRaymarchShadow(uv, P.y, L, distanceToEye, TerrainProxyWeight(P)));
        float wrap = saturate(dot(normal,L) + .12f*froth.cap);
        float3 light = sky + env.sunColor.rgb * (max(env.sunColor.w,0) * wrap * visibility * kInvPi);
        float fog = ComputeFogFactorDensity(distanceToEye, P.y, env, fogDensity);
        aoTerm.a = envSpec.a = saturate(alpha);
        // A translucent face shows through breaks in the thin white cap.
        float3 tint = (input.flow.rgb * float3(.55f,.59f,.61f) * rim +
                       float3(.021f,.081f,.098f) * (.73f+.41f*crest+.67f*froth.bubbles+.25f*froth.fine) * green) / max(.001f, rim + green);
        float3 debugColor;
        if (DebugSurfaceColor(frame.surfaceDebugView, tint, WaterGeometryNormal(P, V),
                              normal, frame.exposure, debugColor))
            return float4(debugColor, saturate(alpha));
        return float4(SanitizeHdr(lerp(tint * light, fogHdr, fog)), saturate(alpha));
    }
    // Ribbon corners can lie hundreds of metres inland. Sample at the
    // actual water position, including over a blended ecotope boundary.
    float4 deep = input.deep, shallows = input.shallows;
    [branch] if (river && (pcT.waterCells & 65535u) != 0u)
        WaterPalette(PaletteWeights(ShorePaint(uv).rb), P.y, deep, shallows);
    float2 slope = 0;
    float2 swellSlope = 0;
    float foam = 0;
    float2 baseSlope = 0;
    float3 swellBands = 0;
    float capCoverage = 0.f;
    float lake = 0;
    float riverBed = 0;
    float clearRun = 0.f;
    [branch]
    if (river && fresh > 0.f)
    {
        float2 downstream = normalize(input.flow.xy);
        float2 across = float2(-downstream.y, downstream.x);
        float halfWidth = max(.001f, input.flow.w);
        lake = smoothstep(155.f, 380.f, halfWidth) * (1.f - smoothstep(.001f, .045f, abs(input.flow.z)));
        float2 st = input.river.xy;
        // Advect with the constant speed of the ribbon. Multiplying
        // elapsed time by the changing lake weight compresses the waves
        // more every minute. Fade amplitude into wind chop below instead.
        st.y -= t * input.river.z;
        // Stretch foam filaments along the stream. Broad, slowly turning
        // eddies warp the smaller bands instead of a regular noise grid.
        float3 swell = TerrainGrain(st * float2(1.0f,0.42f), footprint, 3.2f, float2(0.8f,0.6f));
        st += 0.39f * swell.yz;
        float3 current = TerrainGrain(st * float2(1.35f, 0.50f), footprint, 0.89f, float2(0.6f,-0.8f));
        float3 eddies = TerrainGrain(st + float2(0, 0.38f * t), footprint, 0.34f, float2(0.8f,0.6f));
        float3 spray = TerrainGrain(st * float2(1.3f, 1.0f), footprint, 0.095f, float2(0.6f,-0.8f));
        float grade = input.flow.z;
        baseSlope = downstream * grade;
        float2 wave = swell.yz * 0.055f + current.yz * 0.11f + eddies.yz * 0.082f + spray.yz * 0.066f;
        wave += 0.038f * Wave(st, footprint * 1.6f, float2(0.28f, -0.96f), 1.18f, t,
                               current.x * 3.8f + swell.x * 5.2f);
        slope = across * wave.x + downstream * wave.y;
        float bank = smoothstep(0.60f, 1.0f, abs(input.river.x) / halfWidth);
        float aeration = saturate(0.05f + bank * 0.20f + max(grade, 0.0f) * 2.1f);
        float crests = 0.43f * swell.x + 0.55f * current.x + 0.46f * eddies.x + 0.37f * spray.x;
        float streaks = 1.0f - smoothstep(0.005f, 0.11f, abs(current.x + 0.18f * eddies.x + 0.09f * spray.x));
        float bubbles = smoothstep(0.42f, 0.78f, crests + aeration)
                      + 0.55f * streaks * smoothstep(0.24f, 0.55f, aeration + crests);
        bubbles *= saturate(0.74f + 0.72f * spray.x + 0.35f * eddies.x);
        // Coherent eddies and shoals survive the fine ripple cutoff.
        // On a lake the wind replaces the downstream current.
        float3 ripples = TerrainGrain(p - t * float2(.9f, .44f), footprint, 24.f, float2(.8f, -.6f));
        float3 flow = TerrainGrain(st * float2(1.f,.33f), footprint, 14.f, float2(.96f,.28f));
        riverBed = TerrainGrain(p, footprint, 127.f, float2(.6f, .8f)).x + .48f * ripples.x;
        float3 lakeSwell = TerrainGrain(p - t * float2(.45f,.73f), footprint, 6.f, float2(.6f,.8f));
        // A broad, filtered normal for reflected banks. Fine ripples
        // still shape the Fresnel response and the direct sun lobe.
        swellSlope = .017f * lakeSwell.yz + .010f * ripples.yz;
        float2 lakeWind = Ripple(p, footprint, float2(.8f, .6f), .46f, .35f, t);
        slope = lerp(slope + .034f * (across * flow.y + downstream * flow.z),
                     .021f * lakeSwell.yz + .053f * lakeWind, lake) + .019f * ripples.yz;
        // Break up the long downstream streak on broad water with
        // short cross-wind wave trains. Fade unresolved chop by footprint.
        float2 crossWind = Ripple(p + lakeSwell.yz * .19f, footprint,
                                  float2(-.28f, .96f), .22f, .53f, t);
        slope += .052f * lakeWind + .057f * crossWind;
        // Wind-driven catspaws on level reaches. Two crossing spacings
        // carry the surface to grazing views where capillaries alias.
        // Warp their phase with the slow swell, keeping each patch in
        // world space across river-segment and bank material changes.
        [branch] if (lake > 0.f && footprint < 1.4f)
        {
            float gust = saturate(.59f + .86f*ripples.x + .55f*lakeSwell.x);
            float2 wind = float2(.6f, .8f);
            float2 q = p + .29f*lakeSwell.yz;
            float2 lines = Wave(q, footprint, wind, .57f, t, 3.2f*lakeSwell.x);
            float2 swellWind = Ripple(q, footprint, float2(.28f,.96f), 1.48f, 1.22f, t);
            float2 ruffle = Ripple(p, footprint, wind, .124f, .32f, t);
            // The broad crests carry the reflected bank at grazing angles.
            // Keep the fine wavelets strongest in the gusts. Both bands
            // are footprint-filtered before their variance reaches the BRDF.
            slope += lake * ((.53f + .47f*gust) * (.063f*lines + .114f*swellWind)
                           + (.28f + .72f*gust) * (.133f*ruffle + .097f*lakeWind + .046f*crossWind));
        }
        float rapids = aeration * (.25f + .46f * flow.x + .21f * ripples.x);
        foam = (1.f - lake) * saturate(input.river.w * lerp(bubbles, rapids, smoothstep(.05f, .5f, footprint)));
        // A standing wave breaks at a shallow ledge. The bed stays
        // world anchored while the small bubbles run down the chute.
        // Test a point upstream to carry the wake past the obstruction.
        float chute = fall;
        [branch] if (chute > 0.f && onMap)
        {
            // Shallow banks do not all break at once. A tongue of foam
            // trails an exposed obstruction into deeper water, whereas
            // a ripple over a shallow shelf breaks only at its crest.
            float reach = 7.f + 5.2f * ripples.x;
            float2 upstream = uv - downstream * (reach * pcT.invWorldSize);
            float sill = pcT.baseY + TerrainHeight01(pcT.atlasSlot, saturate(upstream)) * pcT.range;
            float approach = P.y + reach * grade - sill;
            float wake = (1.f - smoothstep(-1.4f, 1.3f, approach)) * smoothstep(.16f, 2.8f, depth);
            float breaking = 1.f - smoothstep(.18f, 4.2f, depth + 2.1f*flow.x);
            float3 bore = RiverBore(input.river.xy, footprint, t*input.river.z);
            float crest = smoothstep(.045f, .53f, bore.x + .41f*swell.x);
            // Shelves are fixed in the world. The froth moves down the
            // stream, and the long, aerated tails stretch with the flow.
            float3 scour = TerrainGrain(p + 3.f*ripples.yz, footprint, 9.3f, float2(.28f,-.96f));
            // Break the back of a wave into strings of bubbles. Keep the
            // large wake tied to the bed, with finer threads moving down it.
            float2 tailUV = st*float2(1.f,.31f) + .29f*swell.yz;
            tailUV.x += .20f*current.x + .14f*eddies.x;
            float3 thread = TerrainGrain(tailUV, footprint, .26f, float2(.8f,.6f));
            float2 churn = st + .061f*thread.yz + .024f*eddies.yz;
            float3 lace = TerrainGrain(churn, footprint, .037f, float2(.96f,-.28f));
            float boreMask = smoothstep(-.26f, .43f, scour.x + .49f*flow.x + .34f*bore.x);
            float energy = saturate(.11f + .62f*crest + .67f*wake + .23f*breaking
                                  + .48f*scour.x + .35f*flow.x + .24f*ripples.x);
            float fine = 1.07f*thread.x + .89f*spray.x + 1.48f*lace.x + .26f*dot(lace.yz,spray.yz) + .43f*eddies.x;
            float threads = current.x + .32f*eddies.x + .21f*spray.x;
            float white = smoothstep(.44f,1.08f,energy + 1.07f*crests + .31f*lakeSwell.x);
            float braid = 1.f - smoothstep(.014f,.081f,abs(threads));
            float streak = (.17f + .79f*braid + .31f*spray.x + .17f*eddies.x) * energy;
            float froth = lerp(.62f*white + streak, .50f*energy, smoothstep(.085f,.63f,footprint));
            float gaps = smoothstep(-.23f,.23f,fine+.17f*current.x-.06f);
            float afloat = smoothstep(.08f, 1.04f, depth + .64f*swell.x);
            float tear = smoothstep(.16f,.93f, froth + .24f*streaks);
            float coverage = lerp(.30f*froth, tear, .44f + .56f*boreMask);
            coverage *= .085f + .915f*afloat;
            float strings = (1.f-smoothstep(.02f,.09f,abs(thread.x+.39f*current.x))) * energy;
            float band = 1.f-smoothstep(.082f,.31f,footprint);
            coverage *= lerp(.74f,.067f+.86f*gaps,band);
            coverage += band * .29f*strings * afloat * smoothstep(.07f,.27f,abs(flow.x)+.31f*energy);
            // Flow over thin sheets picks up air at protruding ledges.
            // Use depth and grade to leave the quiet pools transparent.
            float shelf = (1.f-smoothstep(.33f,2.2f,depth+.44f*scour.x+.18f*threads))
                        * smoothstep(.19f,.42f,grade) * band;
            float contact = 1.f-smoothstep(.08f,.50f,depth+.07f*current.x);
            float run = saturate(.10f + .46f*crest + .28f*breaking + .25f*wake + .38f*thread.x
                               + .24f*current.x - .23f*scour.x + .21f*contact);
            float flecks = smoothstep(-.12f,.29f, fine - .18f*threads);
            float frothLine = run*(.03f+.75f*flecks+.15f*braid) * saturate(.66f + .91f*scour.x+.34f*current.x);
            coverage += (1.f-saturate(coverage))*shelf*frothLine;
            // Small bubbles follow each curling crest. Filter both
            // bands before combining their gradients with the glare.
            float breakingEdge = saturate(.27f + 1.15f*(abs(lace.y)+abs(lace.z))-.54f*thread.x);
            coverage *= lerp(1.f,.28f+1.18f*breakingEdge,1.f-smoothstep(.008f,.025f,footprint));
            // Air rolls over the descending face of the bore. It persists
            // in the lee of a ledge even as the fine bubble pattern changes.
            float face = smoothstep(.04f, .40f, -bore.z + .16f*scour.x + .08f*flow.x);
            float lip = smoothstep(-.13f, .37f, bore.x + .24f*swell.x + .21f*current.x);
            float roller = saturate(lip * (.32f + .92f*face) + wake);
            float tongue = smoothstep(.15f,.83f, roller + .18f*breaking + .26f*scour.x + .14f*flow.x);
            float spill = smoothstep(.15f,.32f,grade) * (1.f - smoothstep(.28f,.65f,footprint));
            float frothFill = lerp(.64f, .41f + .33f*flecks + .26f*white, band);
            coverage += (1.f - saturate(coverage)) * spill * tongue * afloat * frothFill;
            // Keep the deeper flow between rollers closer to its deep
            // palette colour. Shallow shelves retain their bed response.
            clearRun = chute * spill * smoothstep(.5f,2.4f,depth)
                     * saturate(.62f - .46f*roller - .48f*scour.x - .32f*flow.x);
            foam = lerp(foam, saturate(coverage * input.river.w * 1.53f), chute);
            slope += chute * (-across*bore.y - downstream*bore.z
                            + .154f*lace.yz + .097f*spray.yz
                            + (.13f + .13f*energy) * (thread.y*across + .41f*thread.z*downstream)
                            + (.091f+.21f*energy) * (across*current.y + downstream*current.z)
                            + .128f * scour.yz + .104f*eddies.yz);
        }
        // A ragged tail of bubbles follows the last rapid. Let
        // the smaller eddies break up crests even in the outer band.
        [branch] if (input.worldInlet.w > 0.f)
        {
            float front = grade * (1.f + .56f*ripples.x + .26f*lakeSwell.x);
            float runout = saturate(input.worldInlet.w) * (1.f - lake)
                         * smoothstep(90.f, 155.f, halfWidth)
                         * smoothstep(.005f, .036f, front) * (1.f - smoothstep(.048f, .15f, grade));
            float strands = smoothstep(.21f, .52f, .78f*swell.x + .65f*current.x
                + .42f*flow.x + .31f*eddies.x - .16f*dot(lakeSwell.yz, across));
            foam = max(foam, saturate(.34f * input.river.w * runout * strands));
        }
        // Turbulent streaks ride the last reach. Use the same current
        // basis as the stream and consume the same foam and chop knobs.
        [branch] if (tidal && P.y-pcT.waterLevel < 11.f && footprint < 1.65f)
        {
            float rip = (1.f-smoothstep(5.f,11.f,P.y-pcT.waterLevel)) *
                        (1.f-smoothstep(.35f,1.65f,footprint)) * (1.f-lake);
            float turbulence = saturate(.62f+.66f*swell.x+.74f*flow.x-.38f*lakeSwell.x);
            float3 tongue = TerrainGrain(float2(st.x+.84f*flow.y,.59f*st.y+.51f*swell.z),
                                         footprint,1.68f,float2(.96f,.28f));
            float core = .69f*tongue.x+.41f*swell.y+.52f*current.x+.33f*flow.z;
            float lace = smoothstep(-.24f,.27f,.67f*current.y+.6f*spray.x+.71f*eddies.x);
            float aerated = smoothstep(.24f,.61f,core+.14f*tongue.z)*(.16f+.84f*lace);
            // Along the edge of a shallow bar, let the thin line of
            // white water drain away rather than drawing a solid fringe.
            float rim = (1.f-smoothstep(.06f,.61f,depth)) *
                        smoothstep(-.25f,.31f,flow.x+.35f*swell.y+.82f*current.x);
            float patches = .83f*aerated*turbulence + rim*(.08f+.32f*lace);
            foam = max(foam, saturate(rip * input.river.w * patches));
            slope += (.095f * rip * turbulence) * (across*tongue.y+downstream*(.59f*tongue.z));
        }
        // A thin advancing front with holes and receding streaks.
        // Depth is measured against the local ribbon, including lakes
        // where there is no white water in the middle of the channel.
        [branch] if (depth < .58f && footprint < .28f)
        {
            float pulse = sin(1.86f*t + .44f*st.y + .16f*st.x + 3.6f*lakeSwell.x);
            float front = .127f + .055f*pulse + .116f*current.x + .066f*eddies.x;
            float seam = 1.f - smoothstep(.015f,.074f,abs(depth - front));
            float cap = 1.f - smoothstep(.04f, .35f, depth);
            float lace = smoothstep(-.19f, .19f, spray.x + .52f*eddies.x);
            float gaps = smoothstep(-.31f,.24f,lakeSwell.x + .64f*swell.x + .14f*pulse);
            foam = max(foam, (.58f*seam+.17f*cap) * gaps * (1.f - .75f*chute) * (.27f+.73f*lace)
                       * (1.f-smoothstep(.095f,.28f,footprint)) * saturate(shallows.a) * (1.f - .58f*lake));
        }
    }
    float seaMotion = 0.f;
    [branch] if (seaMix > 0.f)
    {
        float2 current = slope;
        float2 broadCurrent = swellSlope;
        float bubbles = foam;
        float4 waves = asfloat(pcT.reliefSettings);
        seaMotion = seaMix * saturate(.60f*waves.y + .40f*waves.z);
        t *= waves.x;
        float3 wind = TerrainGrain(p - t * float2(1.7f, 3.8f), footprint, 94.0f, float2(0.96f,0.28f));
        float3 swell = TerrainGrain(p - t * float2(3.2f, 2.4f), footprint, 19.0f, float2(0.8f,0.6f));
        float3 chop = TerrainGrain(p - t * float2(0.7f, 1.5f), footprint, 1.35f, float2(0.6f,-0.8f));
        float2 sea = p + 8.0f * wind.yz + 2.1f * swell.yz;
        swellSlope = 0.018f * wind.yz + 0.068f * swell.yz
              + 0.045f * Wave(sea, footprint * 1.6f, float2(0.6f,0.8f), 29.5f, t, 3.5f * swell.x)
              + 0.039f * Wave(sea, footprint * 1.7f, float2(0.28f,0.96f), 9.7f, t, 4.2f * swell.x);
        slope = swellSlope + 0.044f * chop.yz
              + 0.032f * Wave(sea, footprint * 2.1f, float2(-0.6f,0.8f), 4.3f, t, 2.4f * chop.x)
              + 0.068f * Ripple(p, footprint, float2(0.12, 0.99), 0.73f, 0.81f, t)
              + 0.065f * Ripple(p, footprint, float2(0.87, 0.49), 0.22f, 0.53f, t);
        slope = waves.y * swellSlope + waves.z * (slope - swellSlope);
        swellSlope *= waves.y;
        // Cross seas at grazing incidence. A pixel can span a long stretch
        // down a wave train and still resolve short breaks across the crest.
        // Project both differentials onto the wind basis before filtering.
        float2 flow = float2(.8f, .6f);
        float2 side = float2(-.6f, .8f);
        float2 packets = float2(dot(p, flow) - t * 1.94f, dot(p, side) * .54f);
        float2 u = float2(dot(dx, flow), dot(dx, side) * .54f);
        float2 v = float2(dot(dy, flow), dot(dy, side) * .54f);
        float bandwidth = max(length(u), length(v));
        float3 front = TerrainGrain(packets + .65f * swell.yz, bandwidth, 1.65f, float2(.96f,.28f));
        float impulse = saturate(.53f + .93f*swell.x - .86f*wind.x);
        slope += waves.z * (.062f + .08f*impulse) * (flow * front.y + side * (.54f*front.z));
        // A little entrained air at steep, windward crests. The wave shape
        // and subpixel coverage attenuate together towards the horizon.
        float steep = .72f*front.y + .58f*front.x + .43f*chop.z;
        float cap = smoothstep(.32f, .91f, steep) * (.49f + .51f*impulse);
        // Keep only a small, dispersed fraction of foam when the full
        // width of a breaking crest fits inside a pixel.
        [branch] if (cap > .001f)
        {
            float2 advect = p - 1.94f*t*flow + .21f*chop.yz;
            float narrow = clamp(1.48f*span, .35f*footprint, footprint);
            float3 spit = TerrainGrain(advect, narrow, .37f, float2(.28f,-.96f));
            float froth = smoothstep(-.02f, .42f, spit.x + .17f*spit.y + .23f*chop.x);
            cap *= .036f + .29f*froth;
        }
        // Short breakers remain visible across the wave after the longer
        // footprint has filtered out the fine chop. Preserve their mean
        // coverage along each crest, with a second, coarser wind band.
        float whiteWater = smoothstep(.038f,.42f,footprint) * (1.f-smoothstep(4.f,10.f,footprint));
        [branch] if (whiteWater > 0.f)
        {
            float narrow = clamp(1.7f*span, .26f*bandwidth, bandwidth);
            float3 group = TerrainGrain(packets + 1.4f*swell.yz, narrow, 4.7f, float2(.8f,-.6f));
            float3 broken = TerrainGrain(packets + .8f*group.yz, narrow, 1.18f, float2(.96f,-.28f));
            float steepFace = smoothstep(.37f,.96f,group.y+.34f*group.x+.61f*front.y+.34f*broken.z);
            float crests = smoothstep(-.12f,.44f,broken.x+.66f*broken.y-.42f*group.z);
            cap += (.044f+.54f*crests)*whiteWater*steepFace*(.27f+.73f*impulse);
            slope += .116f * whiteWater * waves.z * (flow*group.y + side*(.54f*group.z));
            slope += .079f * whiteWater * waves.z * (flow*broken.y + side*(.54f*broken.z));
        }
        cap *= smoothstep(.9f, 3.f, depth) * saturate(waves.z * waves.y);

        swellBands = OceanSwellBands(p, footprint, t) * (smoothstep(2.f, 24.f, footprint) * saturate(waves.y));
        float2 residual = swellBands.yz * .042f;
        slope += residual;
        swellSlope += residual;
        // Beyond resolved waves, use a small fraction of white water on
        // breaking crests. Suppress it toward the horizon and in calm seas.
        float breaker = swellBands.z + .54f * swellBands.x;
        capCoverage = .095f * smoothstep(.33f, 1.26f, breaker) *
                      smoothstep(.018f, .125f, V.y) * saturate(waves.w * waves.y);
        float surf = (1.0f - smoothstep(0.3f, 3.2f, depth)) * smoothstep(0.0f, 0.25f, depth);
        float crest = 0.5f * swell.x + 0.65f * chop.x + length(slope);
        float broken = smoothstep(.18f, .57f, crest);
        [branch] if (surf > .001f)
        {
            float flecks = TerrainGrain(p + .46f * chop.yz - t * float2(.21f,.15f),
                                        footprint, .26f, float2(.8f,-.6f)).x;
            broken *= .06f + .23f * smoothstep(-.24f,.27f,flecks + .42f * chop.x);
        }
        foam = saturate(waves.w * max(max(surf * broken, cap), smoothstep(.56f, .74f, crest)));
        slope = lerp(current, slope, seaMix);
        swellSlope = lerp(broadCurrent, swellSlope, seaMix);
        foam = lerp(bubbles, foam, seaMix);
        baseSlope *= fresh;
        lake *= fresh;
        capCoverage *= seaMix;
    }
    else if (!river)
    {
        float3 breeze = TerrainGrain(p - t * float2(0.24f,0.32f), footprint, 4.6f, float2(0.8f,0.6f));
        float2 pond = p + 0.43f * breeze.yz;
        swellSlope = 0.017f * breeze.yz
              + 0.010f * Wave(pond, footprint * 1.6f, float2(0.6f,0.8f), 2.4f, t, 4.8f * breeze.x);
        slope = swellSlope
              + 0.008f * Wave(pond, footprint * 1.6f, float2(-0.28f,0.96f), 0.77f, t, 3.6f * breeze.x)
              + 0.036f * Ripple(p, footprint, float2(0.6f, 0.8f), 0.37f, 0.41f, t)
              + 0.032f * Ripple(p, footprint, float2(-0.3f, 0.95f), 0.14f, 0.25f, t);
    }
    // Short lake ripples run farther over the gravel than ocean swell.
    float waveScale = shallows.a * lerp(.35f + .28f*lake, 1.f, smoothstep(0, 1.5f, depth));
    slope *= lerp(waveScale, max(1.02f, waveScale), fall);
    slope += baseSlope;
    float3 N = normalize(float3(slope.x, 1, slope.y));
    // Pull back-facing normal perturbations towards the viewer. Otherwise
    // the back of a crest reflects below the horizon at full Fresnel
    // weight. Bound the adjustment so the normal cannot collapse.
    [branch] if (fall > 0.f)
    {
        float back = max(0.f,.086f - dot(N,V));
        N = normalize(N + fall * min(back,.95f) * V);
    }
    float3 debugColor;
    if (DebugSurfaceColor(frame.surfaceDebugView, deep.rgb, WaterGeometryNormal(P, V),
                          N, frame.exposure, debugColor))
        return float4(debugColor, 1.f);
    float3 R = reflect(-V, N);

    // The projected wave variance goes into the microfacet lobe as detail
    // disappears. This also suppresses single-pixel specular flashes.
    float3 nx = ddx(N), ny = ddy(N);
    float variance = min(0.06f, 0.17f * (dot(nx, nx) + dot(ny, ny)));
    float alpha = river || ocean ? lerp(lerp(.046f, .023f, lake), .016f, seaMix) : .009f;
    alpha += .101f*fall;
    float unresolved = river || ocean ? lerp(.072f, .030f, seaMix) : .020f;
    alpha += unresolved * shallows.a * smoothstep(0.035f, 0.95f, footprint);
    // Rain roughens the air-water interface, especially in calm pools.
    float rain = frame.clouds.rain;
    alpha += .044f * rain;
    float alpha2 = alpha * alpha + variance;
    float NoV = saturate(dot(N, V));
    float NoL = saturate(dot(N, L));
    float fresnel = WaterFresnel(max(NoV, 0.50f * sqrt(alpha2)));
    float2 column = AtmosphereOutwardColumn(kAtmosphereRadius + frame.atmosphere.w,
        frame.atmosphere.w, saturate(L.y), frame.airScale.zw);
    float3 sunTransmittance = AtmosphereTransmittance(column, frame.atmosphere.xy);
    float3 reflected = WaterSky(R, L, env, input.skyScale, frame.atmosphere,
                                frame.airScale.zw, sunTransmittance, seaMix);
    // Above the tidal reach of a river, estimate the reflected
    // horizon from the heightfield so enclosed rivers reflect their banks
    // instead of an uninterrupted sky. Filter in slope space to suppress
    // glints as a ripple crosses the silhouette. No extra scene render.
    [branch] if (river && fresh > 0.f && onMap && fresnel > 0.035f)
    {
        float horizontal = max(0.001f, length(R.xz));
        float2 stepUV = R.xz * (pcT.invWorldSize / horizontal);
        float horizon = 0.0f;
        float ridgeDistance = 0.f;
        float rangeM = max(2.0f, 1.5f * pcT.invAtlasRes / pcT.invWorldSize);
        [unroll] for (int i = 0; i < 10; ++i)
        {
            float2 tap = uv + stepUV * rangeM;
            // The shadow height field includes the silhouettes of the
            // forest and static outcrops when available.
            float top = pcT.baseY + TerrainHeight01(pcT.shadowHeightSlot, saturate(tap)) * pcT.range;
            float rise = (top - P.y) / rangeM;
            if (all(saturate(tap) == tap) && rise > horizon)
            {
                horizon = rise;
                ridgeDistance = rangeM;
            }
            rangeM *= 1.75f;
        }
        float blur = lerp(.10f, .028f, lake) + sqrt(alpha2);
        float openSky = smoothstep(horizon - blur, horizon + blur, R.y / horizontal);
        float influence = smoothstep(0.035f, 0.085f, fresnel);
        float haze = smoothstep(450.f,2900.f,ridgeDistance);
        // The sky gradient misses the diffuse sky reflected back from
        // wooded slopes. Leave a cool fill in the rippled silhouette.
        float3 bankTint = lerp(float3(.12f,.15f,.13f),float3(.28f,.33f,.34f),lake);
        bankTint = lerp(bankTint, float3(.51f,.46f,.40f), haze*lake);
        reflected *= lerp(1.0f, lerp(bankTint, 1.0f, openSky), influence * fresh);
    }
    // Only the selected, level reach can see the lake mirror. Grade,
    // height and width blend it into the horizon estimate near a drop.
    // A lake capture never projects onto the sea. The main plane can
    // reflect in the tidal reach only while its capture is selected.
    bool lakeSelected = lakeMirror > 0.f;
    uint slot = (river ? (lakeSelected || tidal) : !lakeSelected)
        ? pcT.waterReflection : 0xffffffffu;
    if (slot != 0xffffffffu)
    {
        // Project the deviation from a flat mirror through the mirrored
        // camera. Blend back to the sky at the edge of the capture.
        float2 screen = input.pos.xy * frame.invViewportSize;
        // The narrow reflected features need a lower frequency normal than
        // the sun and refraction. Keep resolved ripples on close water.
        float detail = 1.0f - smoothstep(0.008f, 0.085f, footprint);
        // Chop persists after the finest ripples fade. Without this
        // intermediate band the reflected cliff stretches into flat ribbons.
        if (ocean || river)
            detail = max(detail, .49f * (1.f - smoothstep(.08f,.52f,footprint)));
        if (river)
            detail = lerp(.37f * (1.f - smoothstep(.05f, .34f, footprint)), detail, seaMix);
        // Long, resolved swells move the reflected bank further than
        // short waves. Narrow the fine ripple gain as the projection
        // opens so a capillary wave cannot swing the whole silhouette.
        float roughSea = seaMotion * saturate(waveScale) * smoothstep(.18f,1.35f,depth);
        float projection = .18f + .16f*roughSea;
        float rippleGain = (.18f - .061f*roughSea) / projection;
        float2 mirrorSlope = lerp(swellSlope * waveScale, slope, detail * rippleGain);
        float3 mirrorN = normalize(float3(mirrorSlope.x, 1, mirrorSlope.y));
        float3 delta = reflect(-V, mirrorN) - float3(-V.x, V.y, -V.z);
        float3 viewDelta = mul((float3x3)frame.view, delta * float3(1,-1,1));
        float2 focal = float2(frame.proj[0][0], frame.proj[1][1]);
        float2 ndc = screen * 2.0f - 1.0f;
        float2 offset = viewDelta.xy * focal + ndc * viewDelta.z;
        float2 tap = screen + offset * (projection * saturate(depth * 0.8f));
        // WorldRenderer widens only the automatic ocean capture. Map the
        // displaced ray before taking derivatives or measuring edge coverage.
        float captureScaleX = !lakeSelected && (ocean || tidal) ? OceanMirrorScaleX() : 1.f;
        tap.x = OceanMirrorU(tap.x, captureScaleX);
        float2 edge = min(tap, 1 - tap);
        float weight = smoothstep(0, 0.025f, min(edge.x, edge.y));
        if (river)
        {
            // Let the unresolved wave lobe scatter some light back to
            // the horizon estimate, especially in the distance and rain.
            float lakeWeight = lake * lakeMirror * (1.f - smoothstep(.015f, .20f, abs(P.y-pcT.mirrorLevel)));
            lakeWeight *= 1.f - .48f * smoothstep(.015f, .10f, sqrt(alpha2));
            weight *= lakeSelected ? lakeWeight : seaMix;
        }
        // A planar sample represents only one direction. At grazing
        // angles even a small unresolved slope spread sends many reflected
        // rays over the top of a low headland. Mix back to the sky estimate
        // as the wave lobe exceeds the angular height of the flat mirror.
        // A calm sea keeps its sharp silhouette, as do the lake captures.
        float spreadAngle = seaMix * saturate(waveScale) *
                            saturate(.24f + 5.3f*sqrt(alpha2) + .42f*smoothstep(.01f,.23f,footprint));
        float lowAngle = 1.f - smoothstep(.04f, .52f, V.y);
        weight *= 1.f - .84f * lowAngle * spreadAngle;
        // Transfer filtered-out chop into angular width. Use the smooth
        // footprint so the width stays steady over small ripples.
        float lostSlope = .033f * (1.f - detail);
        float angular = sqrt(alpha*alpha + lostSlope*lostSlope);
        float scatter = roughSea * angular / (angular + .011f);
        // Directions outside the useful seven-tap lobe see more sky.
        // Leave the Fresnel, direct sun and water transmission alone.
        weight *= 1.f - .71f * scatter;
        // Derivatives must be taken before the per-pixel decision. A
        // different reach of the same ribbon has zero mirror weight.
        float spread = length(fwidth(tap) * frame.viewportSize);
        [branch] if (weight > 0.f)
        {
            float3 down = mul((float3x3)frame.view, float3(0, -1, 0));
            float2 dir = (down.xy * focal + ndc * down.z) * frame.viewportSize;
            // Project the vertical before normalizing so all steps, including
            // the shore contact lookup, retain their widths in capture texels.
            dir.x *= captureScaleX;
            float2 axis = dir * rsqrt(max(dot(dir, dir), 1e-8f));
            float2 stepUV = frame.invViewportSize * axis;
            float contact = onMap ? 1.0f - smoothstep(0.5f, 2.0f, depth / max(footprint, 1e-4f)) : 0;
            float stride = min(3.0f, alpha * 0.04f * frame.viewportSize.y + 0.10f * spread);
            float cone = ocean || river ? smoothstep(.014f,.056f,alpha) * saturate(waveScale) : 0.f;
            if (river)
                cone = lerp(.51f * saturate(waveScale), cone, seaMix);
            float2 across = float2(stepUV.y, -stepUV.x) * (1.f - contact) * (4.f * cone);
            // The transverse cone narrows at grazing incidence. Cap both
            // radii smoothly to avoid splitting one bank into seven copies.
            float focalPixels = .5f * abs(focal.y) * frame.viewportSize.y;
            float lateral = angular * saturate(V.y);
            float2 transverse = float2(axis.y, -axis.x);
            across += frame.invViewportSize * transverse * (1.f - contact)
                    * (min(14.f, .007f * focalPixels) * roughSea * lateral / (lateral + .0042f));
            stride += min(6.f, .0029f * focalPixels) * scatter;
            // At full contact all seven taps coincide. Use one fetch and
            // keep the extra shore lookup below for uncovered geometry.
            float4 mirror;
            [branch] if (contact >= 1.f)
                mirror = textures[NonUniformResourceIndex(slot)].SampleLevel(samplers[2], tap, 0);
            else
                mirror = WaterMirror(slot, tap, stepUV * ((stride + 2.25f * cone) * (1.0f - contact)), across);
            // The clipped reduced-resolution mirror can miss the first strip of
            // shore, exposing sky or a more distant hillside. At grazing angles
            // a single water pixel spans many metres, so use its footprint.
            [branch]
            if (contact > 0)
            {
                // Step 1.5 mirror texels into the reflection along projected
                // world down. Normalize in pixels to handle aspect and roll.
                uint mirrorWidth, mirrorHeight;
                textures[NonUniformResourceIndex(slot)].GetDimensions(mirrorWidth, mirrorHeight);
                float2 mirrorStep = axis / float2(mirrorWidth, mirrorHeight);
                float4 shore = textures[NonUniformResourceIndex(slot)].SampleLevel(
                    samplers[2], saturate(tap + 1.5f * mirrorStep), 0);
                // Premultiplied "over" preserves the original tap wherever
                // the extra sample finds no geometry.
                mirror += contact * (shore - saturate(shore.a) * mirror);
            }
            // Transparent black in uncovered texels. Linear filtering returns premultiplied RGB.
            reflected = reflected * (1 - weight * saturate(mirror.a)) + weight * mirror.rgb;
        }
    }

    float3 up = float3(0, 1, 0);
    float3 surfaceN = normalize(float3(baseSlope.x, 1, baseSlope.y));
    float visibility = TerrainSunVisibility(P, surfaceN, L, input.pos.xy);
    if (onMap && pcT.hfShadow >= 2 && L.y > 0 && visibility > 0)
        visibility = min(visibility, TerrainRaymarchShadow(uv, P.y, L, distanceToEye, TerrainProxyWeight(P)));
    float3 sun = env.sunColor.rgb * max(env.sunColor.w, 0) * visibility * smoothstep(0, 0.025f, L.y);
    float3 fogHdr;
    float fogDensity;
    float3 indirect = EnvSurfaceLighting(P, up, frame, fogHdr, fogDensity);
    // Open ocean fades into the same horizon haze the sky dome converges
    // to (AtmosphereHorizonHaze), not the raw authored fog color — this
    // unifies the horizon seam and keeps sunrise/sunset coherent. The
    // physical haze dominates in daylight; the authored fog keeps the
    // night/baseline haze. Inland lakes and rivers keep the authored fog.
    // The small 0.97 keeps the water naturally a touch darker than the sky.
    [branch] if (seaMix > 0.0f)
    {
        float4 zenith = env.skyZenith;
        zenith.rgb *= input.skyScale;
        float3 physicalHaze = AtmosphereHorizonHaze(
            zenith, env.sunDirection, env.sunColor, frame.atmosphere, frame.airScale.zw);
        float daylight = smoothstep(-0.035f, 0.14f, env.sunDirection.y);
        float3 oceanHaze = lerp(fogHdr, physicalHaze, daylight) * 0.97f;
        fogHdr = lerp(fogHdr, oceanHaze, seaMix);
    }

    float incoming = saturate(dot(surfaceN, L));
    float extinction = deep.a * (pcT.waterModel == WATER_LAKE ? 0.56f : lerp(1.f,.62f,lake));
    float3 submerged = deep.rgb * 0.22f;
    if (river)
    {
        // Mineral suspension brightens freshwater over shallow shelves.
        // Keep the authored deep-water colour and the bed close to shore.
        float shelf = 1.f - smoothstep(1.f, lerp(14.f, 39.f, lake), depth * (1.f + .52f * riverBed));
        float sediment = (.46f - .24f * lake) * shelf * (1.f - .8f*clearRun);
        float3 suspended = lerp(deep.rgb, shallows.rgb, sediment) *
                    ((.66f + .35f * shelf) * (1.f + .24f * riverBed) * (1.f - .30f * lake));
        submerged = lerp(submerged, suspended, fresh);
    }
    submerged *= lerp(1.f, float3(.31f,.43f,.55f), fall);
    // At depth >= 16 m there is no bed correction. Both refracted legs
    // are at least the vertical depth. Even blue transmits at most
    // exp(-2 * 0.16 * 30) < 0.00007 here. Clear water stays on the full path.
    [branch]
    if (depth < 16.0f || depth * extinction < 30.0f)
    {
        // Refract onto the local heightfield, then correct the path once for
        // sloping beds. No sampling Main attachments during their write.
        float3 T = -kEta * V + (kEta * NoV - WaterCosT(NoV)) * N;
        float invDown = rcp(max(-T.y, 0.25f));
        float2 bedPos = p + T.xz * (min(depth, 16.0f) * invDown);
        float bedGrain = 0;
        [branch]
        if (onMap && depth < 16.0f)
        {
            float2 bedUV = (bedPos - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
            float bedY = pcT.baseY + TerrainHeight01(pcT.atlasSlot, saturate(bedUV)) * pcT.range;
            float bedDepth = clamp(P.y - bedY, depth * 0.5f, depth * 2.0f);
            float fade = smoothstep(10.0f, 16.0f, depth);
            depth = lerp(bedDepth, depth, fade);
            bedGrain = TerrainGrain(bedPos, footprint, 0.85f, float2(0.8f,0.6f)).x
                     + TerrainGrain(bedPos, footprint, 0.17f, float2(0.6f,-0.8f)).x;
            bedGrain *= 1.0f - fade;
        }
        // Beer-Lambert attenuation for both the downward illumination and
        // the return path. Palette RGB tints the wet bed and the asymptotic
        // in-scattered light. Only transmitted energy crosses the interface.
        float path = depth * (invDown + rcp(WaterCosT(incoming)));
        float3 trans = exp(-path * extinction * float3(0.475f, 0.245f, 0.16f));
        float3 bed = shallows.rgb * (0.28f + 0.10f * bedGrain);
        [branch] if ((river || (onMap && (pcT.waterCells & 65535u) != 0u)) && pcT.bankSlots != 0xffffffffu && depth < 8.f)
        {
            float amount = 1.f - smoothstep(2.f,8.f,depth);
            [branch] if (!river || seaMix > 0.f)
            {
                float2 bedUV = (bedPos - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
                float gravelWeight = (pcT.waterCells & 65535u) != 0u
                    ? CoastalGravel(bedPos, footprint, ShorePaint(bedUV).r, -depth) : 0.f;
                amount *= lerp(gravelWeight, 1.f, river ? fresh : 0.f);
            }
            float2 bedST = GravelUV(bedPos);
            float mip = GravelMip(footprint);
            float3 gravel = textures[NonUniformResourceIndex(pcT.bankSlots >> 16)]
                            .SampleLevel(samplers[0], bedST, mip).rgb;
            float cavity = textures[NonUniformResourceIndex(pcT.bankSlots & 65535u)]
                            .SampleLevel(samplers[0], bedST, mip).a;
            float3 mineral = gravel * (cavity * (.8f + .33f * bedGrain)) * float3(.77f,.94f,.99f);
            bed = lerp(bed, mineral, amount);
        }
        submerged = lerp(submerged, bed, trans);
    }
    float3 inWater = indirect + sun * (incoming * (1.0f - WaterFresnel(incoming)) * kInvPi);
    // Suspended bubbles below a crest return some of the incident
    // light from within the water, especially in the wake of a drop.
    float3 body = submerged * (kEta * kEta) * inWater;
    body = lerp(body, float3(.12f,.15f,.17f)*inWater, .17f*foam*fall);
    float3 color = lerp(body, reflected, fresnel);
    // Attenuate the reflected solar beam through the same air column
    // used for the visible sun disc, including at a low sun elevation.
    float3 beam = sun * sunTransmittance;
    float specular = WaterSun(N, V, L, NoV, alpha2, env.sunDirection.w);
    [branch] if (seaMix > 0.f && footprint > 1.f)
    {
        float fade = seaMix * smoothstep(1.f, 18.f, footprint);
        float bands = OceanBands(p, footprint, t);
        color *= 1.f + .14f * fade * bands + .40f * seaMix * swellBands.x * saturate(waveScale);
        specular = lerp(specular, OceanGlitter(V, L, env.sunDirection.w, bands), fade);
    }
    color += beam * specular;
    float3 foamLight = indirect + sun * (kInvPi * lerp(incoming, NoL, 0.25f));
    foam = max(foam, capCoverage * saturate(waveScale));
    // A turbulent sheet carries air just under the surface. The sparser
    // bubbles transmit some light into the water rather than returning
    // all of it at the interface. Preserve the separate swash and lake.
    foamLight *= 1.f - fall*(.38f - .21f*foam);
    color = lerp(color, foamLight * float3(0.52f, 0.56f, 0.55f), foam);
    float fog = ComputeFogFactorDensity(distanceToEye, P.y, env, fogDensity);
    return float4(SanitizeHdr(lerp(color, fogHdr, fog)), 1);
}
