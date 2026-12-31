// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Tiled terrain fragment shader (near tiles + far L3).
//
// Lambert sun and local lights + EvaluateIrradiance sky ambient + env fog — the SAME env
// block the scene reads (FrameUniforms.env), so the terrain composites
// with the world's lighting/exposure.
//
// Minimum of PCF/EVSM visibility and heightfield visibility, including
// inter-ridge shadows beyond the last cascade.
//
// Push: ONE block (DXC single-push rule) — the scene mirror + terrain tail
// in terrain_push.hlsli (TERRAIN_NOPC excludes the scene pc from this
// stage). Shadow helpers use the direct (non-FromPC) variants on pcT.
#define TERRAIN_NOPC
#include "light.hlsli"
#include "common.hlsli"
#include "surface_debug.hlsli"
#include "gpu_scene_palette.hlsli"
#include "cloud_layers.hlsli"
#include "environment.hlsli"
#include "ddgi_surface.hlsli"
#include "canopy_lighting.hlsli"
#include "local_lighting.hlsli"

// Must be defined after common.hlsli symbols.
#include "shadows.hlsli"
#include "terrain_push.hlsli"
#include "terrain_surface.hlsli"
// Only batch taps on the main terrain material. Water, mirrors and particles
// keep the small scalar loop.
#define TERRAIN_BATCH_SUN
#include "terrain_shadow.hlsli"

uint TerrainSurfaceMode()
{
#ifdef TERRAIN_SCATTER_ONLY
    return 1u;
#else
    // Mode 1 always uses the dedicated scatter shader. Keep its lighting
    // and interpolant interpretation out of the ground variant.
    return pcT.surfaceMode > 1u ? pcT.surfaceMode : 0u;
#endif
}

static const float PI = 3.14159265359f;

// Estimate the reflected skyline across three bands of the same height
// atlas used for water. A headland behind the sand hides the bright sky.
// Filter in slope space to avoid a hard edge on a rough shelf.
float TerrainFilmOpenness(float3 ray, float2 uv, float elevation, float roughness)
{
    float span = max(.001f,length(ray.xz));
    float2 stepUV = ray.xz * (pcT.invWorldSize/span);
    float reach = max(6.f,1.65f*pcT.invAtlasRes/pcT.invWorldSize);
    float horizon = 0.f;
    [unroll] for (int i=0; i<3; ++i)
    {
        float2 tap = uv + stepUV*reach;
        float top = pcT.baseY + TerrainHeight01(pcT.shadowHeightSlot,saturate(tap))*pcT.range;
        if (all(saturate(tap) == tap))
            horizon = max(horizon,(top-elevation)/reach);
        reach *= 3.f;
    }
    float blur = .045f + .32f*roughness;
    return smoothstep(-blur,blur,ray.y/span-horizon);
}

// Approximate the scattered dome in the thin film left by the surf.
// Integrate extinction over the outward column and sample the sunlight
// once near its midpoint, using the sky pass's scale heights and spectrum.
// The solar disc belongs to the direct specular lobe below.
float3 TerrainFilmSky(float3 ray, float3 L, FrameUniforms frame)
{
    EnvironmentFrameData env = frame.env;
    float3 fog;
    float3 skyScale = EnvCameraSky(frame, fog);
    float4 air = frame.atmosphere;
    float2 heights = frame.airScale.zw;
    float2 path = AtmosphereOutwardColumn(kAtmosphereRadius+air.w, air.w, ray.y, heights);
    float2 density = path*air.xy;
    float3 rayleigh = density.x*kAtmosphereRayleigh;
    float3 tau = rayleigh + density.y*kAtmosphereMieExtinction;
    float2 phase = AtmospherePhase(clamp(dot(ray,L),-1.f,1.f), air.z);
    float3 scatter = phase.x*rayleigh + phase.y*density.y*kAtmosphereMieScatter;
    float height = air.w + .5f*path.x*ray.y;
    float radius = kAtmosphereRadius + height;
    float3 sky = 0.f;
    if (!AtmosphereGroundOccludes(radius,height,L.y))
    {
        float2 column = AtmosphereLightColumn(radius,height,L.y,heights);
        float3 incident = max(0.f,env.sunColor.rgb)*max(0.f,env.sunColor.w)
                        * AtmosphereTransmittance(column,air.xy);
        float3 tint = max(0.f,env.skyZenith.rgb*skyScale) / float3(.35f,.50f,.70f);
        sky = incident*tint*(max(0.f,env.skyZenith.w)/600.f)
            * scatter*((1.f-exp(-tau))/max(1.e-7f,tau));
    }
    if (env.fogEndAndFlags.z > .5f)
        sky = lerp(sky,fog*max(0.f,env.fogColor.w),.5f*saturate(1.f-4.f*ray.y));
    return sky;
}

float TerrainLocalBed(float2 uv)
{
    return pcT.baseY + SunBedHeight01(pcT.atlasSlot, uv, pcT.invAtlasRes) * pcT.range;
}

// Trace only the relief in the smooth bed tangent frame. The first tap is
// 15 cm from the receiver, while one height texel can span ten metres.
// Differencing the atlas here makes every change in bilinear slope a hard
// shadow edge. The independent horizon ray still sees the full ridge.
float TerrainLocalSun(float2 uv, float2 xz, float rut, float3 L, float distanceToEye, float bed,
                      float2 bedSlope)
{
    float horizontal = length(L.xz);
    float limit = pcT.frameUniforms.Get().terrainLocalShadowDistance;
    float viewLimit = pcT.frameUniforms.Get().terrainShadowViewDistance;
    if (viewLimit > 0.f)
        limit = min(limit, viewLimit);
    if (!pcT.tracks || TerrainSurfaceMode() == 1u || distanceToEye >= limit ||
        horizontal < 1e-4f || L.y <= 0.f)
        return 1.f;
    float amount = vk::RawBufferLoad<float>(pcT.tracks + 8u);
    float2 dir = L.xz / horizontal;
    float rise = dot(bedSlope, dir);
    float slope = SunDetailSlope(L.y / horizontal, rise);
    // The dry noise interpolates [0,1] with cubic weights on a rotated
    // 4.6 m grid. Its maximum gradient is sqrt(2)*1.5/4.6 per metre.
    // Shore dampening can only lower a blocker above a fully dry receiver.
    // Reserve 2 cm at the first tap for world-coordinate roundoff. Stamps
    // can also raise the bed, so retain every tap for populated windows.
    bool mapped = TerrainTracksMapped(pcT.tracks);
    [branch] if (!mapped && amount >= 0.f && bed - pcT.waterLevel >= 1.3f &&
                 slope > .462f * amount + .14f)
        return 1.f;
    float receiver = TerrainBumps(xz, amount).x *
        smoothstep(.15f, 1.3f, bed - pcT.waterLevel) - rut;
    float visibility = 1.f;
    // Begin one track texel away. Farther taps cover the 4.6 m bumps
    // and overlap the first coarse heightfield samples.
    static const float taps[8] = {.15f, .32f, .65f, 1.2f, 2.f, 3.3f, 5.4f, 8.6f};
    [loop] for (uint i = 0; i < 8; ++i) {
        float t = taps[i];
        // Once the ray is above the maximum possible height, every
        // remaining sample is fully lit, even at grazing incidence.
        if (!mapped && receiver + slope*t > max(0.f,amount) + .001f)
            break;
        float2 offset = dir * t;
        float2 sampleUv = uv + offset * pcT.invWorldSize;
        if (any(sampleUv < 0.f) || any(sampleUv > 1.f))
            break;
        float2 q = xz + offset;
        float dry = smoothstep(.15f, 1.3f, bed + rise * t - pcT.waterLevel);
        float h = TerrainBumps(q, amount).x * dry - TerrainTrackSample(pcT.tracks, q).x;
        float width = .032f + .046f * t;
        visibility = min(visibility, smoothstep(-width, width, receiver + slope * t + width - h));
        if (visibility <= 0.f)
            break;
    }
    return lerp(visibility, 1.f, smoothstep(limit * (75.f / 112.f), limit, distanceToEye));
}

// Schlick with ice F0. The macro normal controls the grazing envelope,
// while the half vector below selects the individual flashing facets.
float SnowGlintGain(float NoV)
{
    float m = 1.f - saturate(NoV);
    float m2 = m * m;
    float fresnel = .018f + .982f * m2 * m2 * m;
    // Compress the near-horizon peak so a crystal cannot blow out a track.
    return 5.65f * fresnel / (.13f + fresnel);
}

// Facets are entirely local to the snow pixel shader. Each crystal has
// a fixed world orientation. Moving the view sweeps the specular lobe
// across those normals without animation, billboards or screen-space rays.
float SnowGlints(float2 xz, float2 dx, float2 dy, float3 halfVector, float pitch)
{
    float2 cell = floor(xz / pitch);
    uint2 key = asuint(int2(cell));
    uint seed = key.x * 1597334677u + key.y * 3812015801u;
    uint4 bits = seed + uint4(0, 0x9e3779b9u, 0x85ebca6bu, 0xc2b2ae35u);
    bits = (bits ^ (bits >> 16)) * 2246822519u;
    bits = (bits ^ (bits >> 13)) * 3266489917u;
    float4 h = float4(bits >> 8) * (1.f / 16777216.f);
    float2 axis;
    sincos(6.2831853f * h.w, axis.x, axis.y);
    axis *= sqrt(1.f - h.z * h.z);
    float3 crystal = float3(axis.x,h.z,axis.y);
    float flash = exp2(175.f * (dot(crystal,halfVector) - 1.f));
    float2 d = xz - (cell + .2f + .6f*h.xy) * pitch;
    float det = dx.x*dy.y - dx.y*dy.x;
    float2 pixel = abs(float2(d.x*dy.y-d.y*dy.x, dx.x*d.y-dx.y*d.x)) / max(1e-8f,abs(det));
    float footprint = max(length(dx),length(dy)) / pitch;
    float core = exp2(-1.28f*dot(pixel,pixel));
    return flash * core * (1.f-smoothstep(.08f,.23f,footprint));
}

// A procedural MatCap. Evaluate the shaded reference sphere analytically
// at the camera-space normal, before any material, sun or weather sampling.
// The two broad reflections make small changes in slope visible during a drag.
float3 TerrainMatCap(float3 normal, float2 uv, float3x3 view, uint packed)
{
    float2 axis = normalize(float2(packed & 255u, (packed >> 8u) & 255u) - 127.5f);
    float gain = float((packed >> 16u) & 255u) / 60.f;
    // Inspect the editable height samples themselves. Terrain LOD can
    // flatten small strokes. Fade the extra detail before it aliases.
    float2 texels = fwidth(uv) / pcT.invAtlasRes;
    float detail = 1.f - smoothstep(.5f, 1.5f, max(texels.x, texels.y));
    float curvature = 0.f;
    if (detail > 0.f)
    {
        // Differentiate the four corners before interpolation. Subtracting
        // filtered R16 heights on the GPU produces terraces on shallow hills.
        float2 grid = uv / pcT.invAtlasRes - .5f;
        float2 origin = floor(grid) * pcT.invAtlasRes;
        float2 offset = float2(2.f * pcT.invAtlasRes, 0.f);
        uint slot = NonUniformResourceIndex(pcT.atlasSlot);
        float4 a = textures[slot].GatherRed(samplers[2], origin);
        float4 b = textures[slot].GatherRed(samplers[2], origin + offset);
        float4 c = textures[slot].GatherRed(samplers[2], origin + offset.yx);
        float4 d = textures[slot].GatherRed(samplers[2], origin + offset.xx);
        float4 center = float4(a.y, b.x, c.z, d.w);
        float4 left = float4(a.xy, c.wz);
        float4 right = float4(b.xy, d.wz);
        float4 top = float4(a.z, b.w, a.y, b.x);
        float4 bottom = float4(c.z, d.w, c.y, d.x);
        float2 f = frac(grid);
        float4 weights = float4(1.f-f.x, f.x, 1.f-f.x, f.x) *
                         float4(1.f-f.y, 1.f-f.y, f.y, f.y);
        float scale = pcT.range * pcT.invWorldSize / pcT.invAtlasRes;
        float2 slope = .5f * float2(dot(right-left, weights), dot(bottom-top, weights)) * scale;
        normal = lerp(normal, normalize(float3(-slope.x, 1.f, -slope.y)), detail);
        curvature = detail * dot(4.f * center - left - right - top - bottom, weights) * scale;
    }
    normal.xz *= gain;
    float3 n = normalize(mul(view, normal));
    uint finish = packed >> 24u;
    bool metal = finish == 1u;
    float3 pigment = finish == 2u ? float3(.74f, .22f, .11f)
                   : metal ? float3(.39f, .45f, .52f) : float3(.58f, .53f, .47f);
    float3 key = float3(axis * .95f, .31225f);
    float diffuse = saturate((dot(n, key) + .36f) / 1.36f);
    float fill = saturate(dot(n, float3(-axis * .96f, .28f)));
    float3 reflected = 2.f * max(n.z, 0.f) * n - float3(0, 0, 1);
    float shine = saturate(dot(reflected, key));
    float specular = metal ? 1.65f * pow(shine, 18.f) : .24f * pow(shine, 6.f);
    float rim = pow(1.f - saturate(n.z), 3.f);
    float3 cool = float3(.73f, .86f, 1.f);
    float3 value = pigment * (.066f + .88f * diffuse * diffuse + .15f * fill * cool);
    if (metal)
    {
        float band = abs(dot(reflected.xy, axis) + .44f);
        value *= .42f + .85f * smoothstep(.02f, .3f, band);
        value += cool * .55f * (1.f - smoothstep(.0f, .12f, abs(band - .32f)));
    }
    // Curvature in metres per sample pitch, compressed near steep edges.
    float edge = curvature * gain * 2.4f;
    return (value + specular + cool * rim * (.04f + .2f * fill)) *
           (1.f + .75f * edge / (1.f + abs(edge)));
}

float4 mainPS(VSOut IN, out float4 aoTerm : SV_Target1, out float4 envSpec : SV_Target2) : SV_Target0
{
    aoTerm = envSpec = float4(0,0,0,1);
    float2 uv = (IN.worldPos.xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
    // Editor inspection reads the same interpolated channels as shading.
    // Keep coverage clipping and terrain relief, bypass soil/rock blending.
    const uint channel = pcT.frameUniforms.Get().surfaceDebugView == VIEW_LODS
        ? 6u : (pcT.reliefSettings.x >> 8u) & 255u;
    if (channel != 0u && TerrainSurfaceMode() != 1u)
    {
        // Preserve the actual mesh and holes. Use the authored palette
        // before any triplanar textures, parallax, wetness or lighting.
        ClipTerrain(IN.color);
        float4 mask = saturate(IN.color);
        float3 normal = normalize(IN.normal);
        if (channel == 6u)
        {
            float3 color = LodPaletteColor(uint(round(IN.crownArea.x)));
            float relief = .62f + .38f * saturate(dot(normal, normalize(float3(.45f, .8f, .35f))));
            return float4(color * relief / max(pcT.frameUniforms.Get().exposure, 1.e-6f), 1.f);
        }
        if (channel == 5u)
        {
            FrameUniforms frame = pcT.frameUniforms.Get();
            float3 clay = TerrainMatCap(normal, uv, (float3x3)frame.view, pcT.reliefSettings.w);
            return float4(clay / max(frame.exposure, 1.e-6f), 1.f);
        }
        if (channel == 4u)
        {
            float3 base = TerrainGroundMaterial(mask.rgb, normal.y, TerrainPalette(), IN.worldPos.y).rgb;
            float snow = TerrainSnowCover(pcT.frameUniforms.Get().snowLine, IN.worldPos.y, normal.y);
            base = lerp(base, TerrainPowder, snow);
            float depth = pcT.waterLevel - IN.worldPos.y;
            base = lerp(base, float3(.045f, .20f, .28f), saturate(depth * .45f) * .78f);
            return float4(base / max(pcT.frameUniforms.Get().exposure, 1e-6f), 1.f);
        }
        float3 tint;
        if (channel == 1u)
        {
            tint = float3(0.13, 0.46, 0.10) * saturate(1.0 - mask.r - mask.b)
                 + float3(0.85, 0.36, 0.06) * mask.r
                 + float3(0.065, 0.40, 0.82) * mask.b;
        }
        else
        {
            float value = channel == 2u ? mask.g : mask.a;
            tint = lerp(float3(0.02, 0.025, 0.03), float3(0.10, 0.85, 0.62), value);
        }
        float shade = 0.45 + 0.55 * saturate(dot(normal, normalize(float3(-0.4, 0.8, 0.6))));
        // Match the other debug views. The scene tonemapper applies
        // frame exposure to HDR input, including this overlay.
        return float4(tint * shade / max(pcT.frameUniforms.Get().exposure, 1e-6), 1.0);
    }
#ifdef TERRAIN_SCATTER_ONLY
    TerrainSurface ground = TerrainScatterSurface(IN);
#else
    TerrainSurface ground = TerrainGroundSurface(IN, uv);
#endif
    float3 N = ground.normal;
    float3 albedo = ground.albedo;
    FrameUniforms frame = pcT.frameUniforms.Get();
    EnvironmentFrameData env = frame.env;
    float viewDepth = length(IN.worldPos - frame.cameraPos.xyz);

    float2 crownArea = IN.crownArea;

    // Resolve subpixel groves into their mean diffuse colour at vista
    // distances. The same density and projected crown area drive placement
    // and light transmission. Leave bare scree and open snow alone.
    if (TerrainSurfaceMode() > 1u && IN.color.g > 0.f && frame.terrainGroveDistance > 0.f &&
        viewDepth > frame.terrainGroveDistance * (650.f / 2150.f))
    {
        float cover = 1.f - exp(-crownArea.x * IN.color.g);
        float3 needles = lerp(float3(.060f,.094f,.026f), float3(.021f,.046f,.038f),
                              smoothstep(350.f, 1270.f, IN.worldPos.y));
        albedo = lerp(albedo, needles, cover * smoothstep(650.f / 2150.f, 1.f, viewDepth / frame.terrainGroveDistance)
                     * (1.f - .75f * ground.snow));
    }

    // Direct sun (Lambert 1/PI, the scene convention).
    float3 L = normalize(env.sunDirection.xyz + 1e-9);
    const uint view = frame.surfaceDebugView & 255u;
    if (view != 0u)
    {
        if (view == VIEW_MESHLETS)
        {
            // Heightfield patches have no placement meshlet identity.
            uint group = TerrainSurfaceMode() == 1u ? uint(round(IN.crownArea.y)) : 0u;
            uint mode = frame.surfaceDebugView >> 8u;
            // Procedural triangle groups have no baked cone. Leave them
            // neutral in cone mode, just like the vertex fallback.
            float3 color = TerrainSurfaceMode() == 1u ? .45f : .07f;
            if (group && mode == 1u)
                color = MeshletDebugColor(group);
            if (group && mode == 4u)
                color = PsoBinColor(IN.color.a < 1.5f ? 3u : 1u);
            return float4(SanitizeHdr(color / max(frame.exposure, 1.e-6f)), 1.f);
        }
        float3 debugColor;
        float3 geometric = normalize(IN.normal);
        // The base projection of terrain is the world grid. Grass owns UVs
        // in reliefSlope. Unwrapped rocks use a triplanar projection.
        bool scatter = TerrainSurfaceMode() == 1u;
        float2 baseUv = scatter ? (IN.color.a < 1.5f ? IN.reliefSlope : IN.worldPos.xz * 1.37f) : uv;
        if (DebugResolvedMaterial(view, albedo, ground.roughness, 0.f, baseUv, frame.exposure, debugColor))
            return float4(debugColor, 1.f);
        if (DebugSurfaceColor(view, albedo, geometric, N, frame.exposure, debugColor))
            return float4(debugColor, 1.f);
        if (view == VIEW_CLAY)
            N = ground.shadowNormal;
        // TerrainGroundSurface is dielectric. Use the actual G-buffer roughness.
        float gain = 1.f / max(frame.exposure, 1.e-6f);
        if (view == VIEW_VERTEX_COLORS)
            return float4(SanitizeHdr(IN.color.rgb * gain), 1.f);
        if (view == VIEW_LODS) // Scatter has no terrain patch index.
            return float4(.18f.xxx * gain, 1.f);
        if (view == VIEW_CASCADES || view == VIEW_CONTACT_SHADOWS)
        {
            float csm = TerrainSunVisibility(IN.worldPos, ground.shadowNormal, L, IN.pos.xy);
            float3 color = .18f;
            if (view == VIEW_CASCADES && pcT.numCascades > 0u && pcT.hfShadow >= 1u)
            {
                float depth = max(-mul(frame.view, float4(IN.worldPos, 1.f)).z, 0.f);
                color = CascadeDebugColor(SelectReceiverTile(depth, IN.worldPos, pcT.cascadeBuffer, pcT.numCascades))
                      * (.3f + .7f * csm);
            }
            if (view == VIEW_CONTACT_SHADOWS && !scatter && pcT.hfShadow >= 1u)
            {
                uint slot = pcT.reliefSettings.w != 0xffffffffu ? pcT.reliefSettings.w : frame.contactShadowIndex;
                color = ContactReadout(dot(N, L), csm, slot, IN.pos.xy * frame.invViewportSize);
            }
            return float4(SanitizeHdr(color * gain), 1.f);
        }
    }
    [branch] if (frame.cubemapDebug != 0u)
    {
        float3 probe = ProbeFieldDebug(frame, IN.pos.xy, IN.worldPos, N,
            pcT.fpTileSize, pcT.fpTileCountX, pcT.fpLightCount, pcT.fpMaxPerTile,
            pcT.fpTileCounts, pcT.fpTileIndices, pcT.fpLights);
        return float4(SanitizeHdr(probe), 1.f);
    }
    float NdotL = saturate(dot(N, L));
    // Approximate short-range subsurface transport with a normalized
    // wrap around the smoother snow bed. Only the diffuse lobe spreads.
    // The visibility tests also cover the band past the local terminator.
    float3 beam = env.sunColor.rgb * max(env.sunColor.w, 0.0);
    float3 sunE = beam * NdotL;
    float wrap = 0.f;
    [branch] if (ground.scatter > 0.f)
    {
        wrap = PowderWrap(N, normalize(IN.normal), L);
    }
    // Forward transmission through cutout leaves and seed heads.
    // The existing sun, cloud and shadow terms attenuate this lobe too.
    // Solid scatter carries an alpha tag >= 2 and stays opaque.
    if (TerrainSurfaceMode() == 1u && IN.color.a < 1.5f)
    {
        float3 ray = (IN.worldPos-frame.cameraPos.xyz)/max(.001f,viewDepth);
        float forward = saturate(dot(ray,L));
        float peak = forward*forward;
        float scatter = .13f + 2.45f*peak*peak*peak;
        float tip = smoothstep(.2f,1.3f,max(IN.color.r, IN.color.g));
        float transmit = .12f + .38f*tip;
        sunE = lerp(sunE, beam * float3(1.f,.87f,.49f)*scatter, transmit);
        wrap = scatter*transmit;
    }
    // A soft rim on the lit side of the moss. Both direct terms
    // receive the same cloud, terrain and caster visibility below.
    [branch] if (ground.moss > 0.f)
    {
        float3 ray = (IN.worldPos-frame.cameraPos.xyz)/max(.001f,viewDepth);
        float rim = 1.f-saturate(dot(-ray,ground.shadowNormal));
        float forward = saturate(dot(ray,L));
        float fuzz = ground.moss*rim*rim*(.12f+.89f*forward*forward);
        sunE += beam*float3(1.f,.88f,.54f)*fuzz;
        wrap = max(wrap,fuzz);
    }
    float lit = max(NdotL, wrap);

    // Shadow: shadowmap receive (lights[0] sun convention; the numCascades
    // guard is the pass-off switch, same as the cascade debug view).
    float shadow = 1.0f;
    float crownShadow = 0.f;
    float proxy = pcT.hfShadow >= 2 ? TerrainProxyWeight(IN.worldPos) : 1.f;
    if (pcT.hfShadow >= 1)
    {
        // Bias follows the geometric surface, independent of parallax.
        shadow = TerrainSunVisibility(IN.worldPos, ground.shadowNormal, L, IN.pos.xy);
        crownShadow = 1.f - shadow;
        // Only Main has the camera depth that produced contact / RT visibility.
        // Mirrored views pass hfShadow=0 and must never sample this screen.
        uint visibilitySlot = pcT.reliefSettings.w != 0xffffffffu
            ? pcT.reliefSettings.w : frame.contactShadowIndex;
        if (visibilitySlot != 0xffffffffu && TerrainSurfaceMode() != 1u)
        {
            float2 screen = IN.pos.xy * frame.invViewportSize;
            float visibility = textures[NonUniformResourceIndex(visibilitySlot)]
                .SampleLevel(samplers[0], screen, 0).r;
            shadow = min(shadow, saturate(visibility));
        }
        // Heightfield raymarch: min() keeps the darkest occluder without
        // double-darkening where both agree.
        if (pcT.hfShadow >= 2 && lit > 0.0f && shadow > 0.0f)
        {
            float groundY = TerrainLocalBed(uv);
            shadow = min(shadow, TerrainRaymarchShadow(uv, groundY, L, viewDepth, proxy));
            [branch] if (shadow > 0.f && pcT.hfSteps > 0)
                shadow = min(shadow, TerrainLocalSun(uv, IN.worldPos.xz,
                                                     ground.trackDepth, L, viewDepth, groundY, ground.bedSlope));
        }
    }
    // Unresolved forest beyond the last directional cascade. The same
    // mask controls the GPU placement probability. Estimate projected
    // crown overlap along the light direction with a porous canopy model.
    // Use min at the handoff so real tree shadows never double-darken.
    [branch] if (TerrainSurfaceMode() > 1u && pcT.hfShadow >= 2 && IN.color.g > 0.f && L.y > 0.f)
    {
        float projected = length(crownArea * float2(1.f, length(L.xz) / max(.3f, L.y)));
        float transmittance = exp(-min(2.f, saturate(IN.color.g) * projected));
        shadow = min(shadow, lerp(1.f, transmittance, proxy));
    }
    // World-space transmittance also works in reflected views. It affects
    // the direct beam and snow glints, leaving indirect light alone.
    // Per-site canopy cover is carried in the spare fractional portion
    // of the grass/solid marker, for the same lighting at the roots.
    // Grass stores paint density, not projected crown area. Recover the
    // same units as the terrain with the view mean, avoiding a texture
    // fetch for every grass fragment.
    float cover = TerrainSurfaceMode() == 1u
        ? saturate(2.5f * (IN.color.a - (IN.color.a < 1.5f ? 1.f : 2.f)) * frame.canopyArea)
        : saturate(IN.color.g * crownArea.x);
    float bounce = CanopyShadowWeight(cover, crownShadow, viewDepth);
    float cloud = 1.f;
    [branch] if (frame.clouds.cloudUvScale > 0. && env.sunColor.w > 0. && lit * shadow + bounce > 0.)
        cloud = CloudSunVisibility(IN.worldPos, L, frame.time, frame.clouds);
    shadow *= cloud * (1.f - ground.sandShadow);
    sunE *= shadow;

    float3 fogHdr;
    float fogDensity;
    float3 skyE = EnvSurfaceLighting(IN.worldPos, N, frame, fogHdr, fogDensity);
    skyE = DistantTerrainDiffuse(frame, IN.worldPos, N, skyE);
    if (bounce > 0.f)
        skyE += CanopyScatter(beam * cloud, L, ground.shadowNormal, skyE) * bounce * env.fogEndAndFlags.w;
    // Estimate sky access beyond the range of contact shadows. Opposite
    // taps cancel the slope of a plane, leaving open ridges and sheltered
    // gullies. Use the same height source at every mesh LOD.
    [branch] if (TerrainSurfaceMode() != 1u && frame.terrainRidgeDistance > 0.f &&
        viewDepth > frame.terrainRidgeDistance * (180.f / 600.f))
    {
        float radius = max(135.f, 4.f * pcT.invAtlasRes / pcT.invWorldSize);
        float2 offset = float2(radius * pcT.invWorldSize, 0.f);
        float mean = (TerrainHeight01(pcT.atlasSlot, saturate(uv + offset))
                    + TerrainHeight01(pcT.atlasSlot, saturate(uv - offset))
                    + TerrainHeight01(pcT.atlasSlot, saturate(uv + offset.yx))
                    + TerrainHeight01(pcT.atlasSlot, saturate(uv - offset.yx))) * .25f;
        float relief = (TerrainHeight01(pcT.atlasSlot, uv) - mean) * pcT.range / radius;
        float ridge = clamp(relief * 2.4f, -1.f, 1.f);
        float fade = smoothstep(180.f / 600.f, 1.f, viewDepth / frame.terrainRidgeDistance);
        skyE *= 1.f + fade * (.34f * ridge - .22f * abs(ridge));
    }
    skyE = DdgiSurfaceDiffuse(frame, IN.worldPos, ground.shadowNormal, N, skyE);
    float transmission = (view != VIEW_CLAY && TerrainSurfaceMode() == 1u && IN.color.a < 1.5f) ? .35f : 0.f;
    float3 localE = LocalDiffuseIrradiance(frame, pcT.fpLights, pcT.fpLightCount,
        (uint2)IN.pos.xy, IN.worldPos, N, transmission, 0xffffffffu);
    if (view == VIEW_CLAY) {
        float3 direct = beam * shadow * NdotL + localE;
        return float4(.72f * (direct / PI + .96f * skyE), 1.f);
    }
    float3 diffuse = sunE;
    [branch] if (ground.scatter > 0.f)
    {
        // Redistribute part of the existing irradiance. Backlighting
        // favours transmission through loose, raised edges. Keep the sky
        // term tied to the incident light so the snow cannot glow at night.
        float3 view = (frame.cameraPos.xyz - IN.worldPos) / max(viewDepth, 1e-4f);
        PowderScatter(beam * shadow, L, view, ground.shadowNormal, wrap, ground.scatter, diffuse, skyE);
    }
    // Export only the ambient share for the screen-space AO composite.
    // The solar disc, shadowed sunlight and snow glints remain direct.
    float3 ambient = albedo * skyE * ground.ambientVisibility;
    // Add after solar extinction and snow redistribution, before wet film and fog.
    diffuse += localE;
    float3 color = albedo * diffuse / PI + ambient;
    [branch] if (ground.wet > 0.f)
    {
        float3 V = (frame.cameraPos.xyz - IN.worldPos) / max(viewDepth, 1.e-4f);
        float3 R = reflect(-V, N);
        float rim = 1.f - saturate(dot(N, V));
        float fresnel = .02f + .98f * rim * rim * rim * rim * rim;
        float3 H = normalize(V + L + 1.e-6f);
        float gloss = lerp(14.f, 180.f, 1.f - ground.roughness);
        float highlight = pow(saturate(dot(H, N)), gloss) * ((gloss + 2.f) / (8.f * PI));
        float3 reflection = skyE * (.36f + 1.24f * saturate(R.y)) * ground.ambientVisibility;
        [branch] if (ground.film > .035f && env.fogEndAndFlags.y >= .5f && R.y > 0.f)
        {
            // Fragments of film break into isolated glints as the shelf
            // drains. Rays below the horizon retain the rough ambient term.
            float open = TerrainFilmOpenness(R,uv,IN.worldPos.y,ground.roughness);
            float layer = ground.film*ground.film*open*smoothstep(0.f,.10f,R.y);
            [branch] if (layer > .001f)
            {
                float3 sky = TerrainFilmSky(R, L, frame);
                reflection = lerp(reflection, sky * ground.ambientVisibility, layer);
            }
        }
        float amount = ground.wet * fresnel;
        color = lerp(color, reflection + sunE * highlight, amount);
        envSpec.rgb = reflection * amount;
        ambient = ambient * (1.f - amount) + envSpec.rgb;
    }
    float2 dxSnow = ddx(IN.worldPos.xz), dySnow = ddy(IN.worldPos.xz);
    [branch] if (ground.snow > 0.0f && viewDepth < frame.terrainGlintDistance && shadow > 0.0f)
    {
        float3 V = (frame.cameraPos.xyz - IN.worldPos) / max(viewDepth,1e-4f);
        float3 H = normalize(L+V+1e-6f);
        float glitter = SnowGlints(IN.worldPos.xz,dxSnow,dySnow,H,.18f)
                      + SnowGlints(IN.worldPos.xz,dxSnow,dySnow,H,.52f);
        float fade = 1.f - smoothstep(145.f / 240.f, 1.f, viewDepth / frame.terrainGlintDistance);
        float gain = SnowGlintGain(dot(N, V));
        color += sunE * float3(.89f,.96f,1.f) * (gain * glitter * fade * ground.snow);
    }
    float fog = ComputeFogFactorDensity(viewDepth, IN.worldPos.y, env,
        fogDensity);
    // Reserve negative RGBA16F alpha for terrain. Other Main exports use
    // nonnegative alpha, including water coverage. Keep the ambient RGB intact.
    float exclusion = lerp(ground.cortaoExclusion, .80f, ground.wet);
    exclusion = lerp(exclusion, .85f, ground.snow);
    aoTerm = float4(ambient * (1.f - fog), -saturate(exclusion));
    envSpec.rgb *= 1.f - fog;
    color = lerp(color, fogHdr, fog);

    return float4(color, 1.0);
}
