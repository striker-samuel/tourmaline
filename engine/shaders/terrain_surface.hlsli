// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include "terrain_material.hlsli"
#include "terrain_coverage.hlsli"
#include "terrain_road.hlsli"
#include "terrain_grain.hlsli"
#include "terrain_tracks.hlsli"

struct VSOut
{
    float4 pos : SV_Position;
    [[vk::location(0)]] float3 worldPos : TEXCOORD0;
    [[vk::location(1)]] float3 normal : TEXCOORD1;
    [[vk::location(2)]] float2 reliefSlope : TEXCOORD2;
    [[vk::location(3)]] float4 color : COLOR1;
    [[vk::location(4)]] float2 crownArea : TEXCOORD3;
};

struct TerrainSurface
{
    float3 normal;
    float3 shadowNormal;
    float2 bedSlope; // central heightfield gradient, excluding relief, tracks and normal maps
    float3 albedo;
    float roughness;
    float ambientVisibility;
    float trackDepth; // signed displacement sampled at the receiver
    float snow;
    float scatter; // loose powder weight after compaction
    float wet;
    float film; // thin sheet left on sand by a retreating wave
    float moss; // illuminated tips on raised turf
    float sandShadow;
    float cortaoExclusion; // Fraction of CORTAO removed at this receiver only.
};

#include "terrain_relief.hlsli"

// Backwash draws short channels down the beach. Blend two fixed projections
// on either side of the fall line. Rotating world coordinates by the local
// normal instead would stretch the field at every change of slope.
float SwashChannel(float2 xz, float2 grade, float footprint, float bend)
{
    float2 mag = abs(grade);
    float2 axis = mag.x > mag.y ? float2(1.f,0.f) : float2(0.f,1.f);
    float2 diagonal = float2(1.f,grade.x*grade.y < 0.f ? -1.f : 1.f)*.70710678f;
    float angle = min(mag.x,mag.y) / max(.001f,max(mag.x,mag.y));
    float2 a = float2(dot(xz,axis.yx), .32f*dot(xz,axis));
    float2 b = float2(dot(xz,float2(-diagonal.y,diagonal.x)), .32f*dot(xz,diagonal));
    float2 warp = float2(.082f,.025f)*bend;
    float along = TerrainGrain(a+warp,footprint,.102f,float2(1.f,0.f)).x;
    float slant = TerrainGrain(b+warp,footprint,.102f,float2(1.f,0.f)).x;
    return lerp(along,slant,smoothstep(.12f,.78f,angle));
}

// Short moss filaments on a displaced turf pad. Resolve four translucent
// shells along the view ray inside the material, so the real ground mesh
// still owns coverage, depth and motion. The fine structure comes from
// the authored turf relief, sampled at one fixed footprint for all layers.
void MeadowMoss(inout TerrainSurface surface, float3 world, float footprint,
                float tuft, float2 lean)
{
    float3 eye = pcT.frameUniforms.Get().cameraPos.xyz - world;
    float d2 = dot(eye, eye);
    float amount = tuft * (1.f - smoothstep(.003f,.012f,footprint))
                        * (1.f - smoothstep(16.f,100.f,d2));
    [branch] if (amount < .005f || (pcT.reliefSettings.x & 255u) < 2u ||
                 pcT.reliefSettings.y == 0xffffffffu)
        return;

    float3 view = eye * rsqrt(max(d2,1.e-6f));
    float3 bed = surface.shadowNormal;
    float facing = dot(view,bed);
    float2 tangent = (view - bed*facing).xz / max(.24f,facing);
    float2 origin = AlpineGroundUV(world.xz,0u);
    float2 shift = (.018f / AlpinePeriod.x) * (tangent + .19f*lean);
    float lod = TerrainLayerMip(footprint * 1024.f / AlpinePeriod.x, 0u);
    uint slot = pcT.reliefSlots.x & 65535u;
    float light = 0.f;
    float through = 1.f;
    float2 slopes = 0.f;
    [unroll] for (uint i = 0u; i < 4u; ++i)
    {
        float layer = 1.f - float(i)*.25f;
        float4 moss = ReliefSample(slot, origin + shift*layer, lod);
        float2 n = moss.rg*2.f-1.f;
        float density = .58f + .78f*(moss.b-.54f) + .61f*n.x - .49f*n.y;
        float opacity = smoothstep(layer-.31f, layer+.12f, density);
        float visible = through*opacity;
        light += visible*layer;
        slopes += visible*n;
        through -= visible;
    }
    surface.moss = amount*light;
    surface.albedo *= lerp(1.f.xxx, .51f + float3(1.02f,1.14f,.72f)*light, amount);
    surface.ambientVisibility *= 1.f - amount*.44f*through;
    surface.normal = normalize(surface.normal + amount*float3(slopes.x,0.f,slopes.y)*.65f);
}

// The cutout prepass runs on many overlapping layers of cards. Give it
// its own entry point so it does not reserve the ground POM register set.
TerrainSurface TerrainScatterSurface(VSOut IN)
{
    TerrainSurface blade;
    blade.normal = normalize(IN.normal);
    blade.shadowNormal = blade.normal;
    blade.bedSlope = 0.f;
    blade.albedo = IN.color.rgb;
    blade.roughness = .86f;
    blade.ambientVisibility = 1.f;
    if (IN.color.a < 1.5f)
        blade.albedo *= ClipGrass(IN.reliefSlope, IN.pos.xy, IN.crownArea.x);
    else
        ClipScatter(IN.pos.xy, IN.crownArea.x);
    if (IN.color.a >= 1.5f && pcT.firstVisible != 0xffffffffu)
    {
        // Inline detail geometry can share a terrain material. World
        // projection keeps it independent of the mesh's lack of UVs.
        float3 p = IN.worldPos * 1.37f;
        float3 n = blade.normal;
        float3 w = pow(abs(n), 4.f);
        w /= max(1.e-5f,w.x+w.y+w.z);
        uint slot = pcT.firstVisible >> 16u;
        float4 texel = textures[NonUniformResourceIndex(slot)].Sample(samplers[0],p.zy)*w.x
                     + textures[NonUniformResourceIndex(slot)].Sample(samplers[0],p.xz)*w.y
                     + textures[NonUniformResourceIndex(slot)].Sample(samplers[0],p.xy)*w.z;
        blade.albedo *= texel.rgb;
        blade.roughness = texel.a;
        // Same packed detail pair as the ground. Project each
        // tangent slope in the basis used for the colour above.
        // Keep the geometric normal for the receiver bias.
        uint relief = pcT.firstVisible & 65535u;
        float4 side = textures[NonUniformResourceIndex(relief)].Sample(samplers[0], p.zy);
        float4 top = textures[NonUniformResourceIndex(relief)].Sample(samplers[0], p.xz);
        float4 end = textures[NonUniformResourceIndex(relief)].Sample(samplers[0], p.xy);
        float2 a = 2.f*side.rg-1.f, b = 2.f*top.rg-1.f, c = 2.f*end.rg-1.f;
        float3 slope = float3(0.f,a.y,a.x)*w.x + float3(b.x,0.f,b.y)*w.y + float3(c,0.f)*w.z;
        blade.normal = normalize(n + .76f*(slope - n*dot(n, slope)));
        blade.ambientVisibility = dot(w, float3(side.a,top.a,end.a));
    }
    blade.cortaoExclusion = IN.color.a < 1.5f ? .60f : 0.f;
    blade.moss = 0.f;
    blade.sandShadow = 0.f;
    blade.snow = 0;
    blade.scatter = 0;
    blade.trackDepth = 0;
    blade.film = 0.f;
    blade.wet = pcT.frameUniforms.Get().clouds.rain * saturate(blade.normal.y);
    if (IN.color.a > 1.5f)
    {
        blade.wet = max(blade.wet, .92f*IN.reliefSlope.x);
        blade.albedo *= lerp(1.f.xxx, float3(.64f,.89f,1.23f), IN.reliefSlope.y);
    }
    // Ground scatter can share a terrain layer. Exposed ledges catch
    // powder, while the sides and the wet undersides stay mineral.
    if (IN.color.a > 1.5f && pcT.firstVisible != 0xffffffffu)
    {
        float snowLine = pcT.frameUniforms.Get().snowLine;
        float up = lerp(blade.normal.y, blade.shadowNormal.y, .35f);
        float cap = TerrainSnowCover(snowLine, IN.worldPos.y, up) * smoothstep(.34f, .90f, up);
        blade.snow = cap;
        blade.scatter = .35f * cap;
        blade.wet *= 1.f - cap;
        blade.albedo = lerp(blade.albedo, TerrainPowder, .93f * cap);
        blade.roughness = lerp(blade.roughness, .88f, cap);
    }
    blade.albedo *= 1.f - .32f*blade.wet;
    blade.roughness = lerp(blade.roughness, .24f, blade.wet);
    return blade;
}

// Main and the camera prepass evaluate the same LOD blend, soil grain,
// ecotopes and damp shoreline. Compute derivatives before discarding holes.
TerrainSurface TerrainGroundSurface(VSOut IN, float2 uv)
{
    if (pcT.surfaceMode == 1u)
        return TerrainScatterSurface(IN);
    float2 xz = IN.worldPos.xz;
    float3 dxWorld = ddx(IN.worldPos), dyWorld = ddy(IN.worldPos);
    float footprint = max(length(dxWorld.xz), length(dyWorld.xz));
    ClipTerrain(IN.color);
    float pitch = pcT.invAtlasRes / pcT.invWorldSize;
    float2 dx = float2(pcT.invAtlasRes, 0.0f);
    float2 slope = float2(
        TerrainHeight01(pcT.atlasSlot, uv + dx) - TerrainHeight01(pcT.atlasSlot, uv - dx),
        TerrainHeight01(pcT.atlasSlot, uv + dx.yx) - TerrainHeight01(pcT.atlasSlot, uv - dx.yx))
        * (0.5f * pcT.range / pitch);
    float2 drainage = slope;
    slope += IN.reliefSlope;
    float3 fieldN = normalize(float3(-slope.x, 1.0f, -slope.y));
    float3 N = normalize(lerp(fieldN, IN.normal, smoothstep(0.7f, 2.0f, footprint / pitch)));
    // Fine soil breakup stays fixed in world space across all block LODs.
    float3 broad = TerrainGrain(xz, footprint, 26.0f, float2(0.80f, 0.60f));
    float3 bars = TerrainGrain(xz, footprint, 7.1f, float2(0.96f, -0.28f));
    float3 pockets = TerrainGrain(xz, footprint, 2.3f, float2(0.28f, 0.96f));
    float3 grain = broad + bars + pockets
                 + TerrainGrain(xz, footprint, 0.61f, float2(0.6f, -0.8f));
    N = normalize(N - float3(grain.y, 0.0f, grain.z) * 0.045f);
    float elevation = IN.worldPos.y + 55.0f * grain.x;
    float4 material = TerrainGroundMaterial(IN.color.rgb, N.y, TerrainPalette(), elevation);
    float3 albedo = material.rgb * (1.0f + 0.24f * grain.x);
    float shore = IN.worldPos.y - pcT.waterLevel;
    float dry = smoothstep(0.0f, pcT.tracks != 0 ? 3.f : 1.1f, shore);
    albedo = lerp(float3(0.16, 0.135, 0.09) * (1.0 + 0.26 * grain.x), albedo, dry);

    TerrainSurface surface;
    surface.normal = N;
    surface.shadowNormal = N;
    surface.bedSlope = drainage;
    surface.albedo = albedo;
    surface.ambientVisibility = 1.0f;
    surface.cortaoExclusion = 0.f;
    surface.moss = 0.f;
    surface.sandShadow = 0.f;
    surface.snow = 0;
    surface.scatter = 0;
    surface.trackDepth = 0;
    [branch] if (pcT.reliefSettings.z != 0xffffffffu)
    {
        float4 overview = textures[NonUniformResourceIndex(pcT.reliefSettings.z & 65535u)]
            .SampleGrad(samplers[2], uv, dxWorld.xz * pcT.invWorldSize, dyWorld.xz * pcT.invWorldSize);
        surface.albedo = overview.rgb;
        surface.ambientVisibility = overview.a;
    }
    float swashWet = 0.f;
    float aboveRiver = RiverClearance(uv, IN.worldPos.y);
    float ocean = smoothstep(10.f,17.f,aboveRiver);
    surface.film = 0.f;
    surface.roughness = lerp(0.55f, material.a, dry);
    float2 soilMask = pcT.reliefSettings.y != 0xffffffffu
        ? WoodlandSoil(IN.color.rgb, xz, IN.worldPos.y, shore) : IN.color.rb;
    // A long grazing pixel can cross a triangle edge and jump to the
    // overview on one side of it. Use projected area to fade the scan,
    // keeping the longest axis for the mip to avoid shimmer in motion.
    float groundSpan = max(length(dxWorld), length(dyWorld));
    float pixelWidth = sqrt(length(cross(dxWorld, dyWorld)));
    float fadeWidth = clamp(1.16f*pixelWidth, .28f*groundSpan, groundSpan);
    float reliefWidth = pcT.reliefSettings.y != 0xffffffffu ? fadeWidth : groundSpan;
    // Inland heath keeps the turf scan and raised root mesh as the
    // lowland moss treatment fades. Reuse that blend for the dry soil
    // between fescue clumps. Exclude open water, bogs and rock faces.
    float meadow = 1.f - smoothstep(840.f, 1010.f,
        IN.worldPos.y + 32.f * broad.x + 52.f * (1.f - saturate(N.y)));
    float meadowTurf = meadow * saturate(1.f-soilMask.x-soilMask.y) * smoothstep(.60f,.89f,N.y);
    float pastureBed = smoothstep(.26f,.71f,meadowTurf);
    float heathBed = (1.f-pastureBed) * DuneBed(IN.color.rgb) * (1.f-CoastalSandWeight(shore))
                   * smoothstep(.89f,.97f,N.y) * smoothstep(17.f,27.f,aboveRiver);
    float heathCrest = .42f*grain.x + .26f*pockets.x + .19f*bars.x;
    float turfRise = ApplyTerrainRelief(surface, IN.worldPos, soilMask, IN.color.gb,
                                         groundSpan, reliefWidth, elevation, float2(heathBed,heathCrest));
    float pastureWidth = pcT.reliefSettings.y != 0xffffffffu ? fadeWidth : footprint;
    [branch] if (pcT.tracks != 0)
    {
        float powderDepth = 0.f;
        float snowLine = vk::RawBufferLoad<float>(pcT.tracks + 12u);
        if (snowLine > 0.0f)
        {
            // The descent paints meadow and dry heath into the ecotope mask.
            // Heath becomes a dune field near the coast. Keep wetland
            // and the unpainted rock on the original material path.
            // Blend out moss and pasture relief as well as pigment. A
            // hard branch here exposed a contour across entire hillsides.
            if (meadow > 0.f || IN.worldPos.y < 930.f)
            {
                float2 cover = TerrainRunCover(IN.color.rgb, IN.worldPos.y);
                // Preserve scanned near-field relief. The shore band still
                // darkens the authored sand at the waterline.
                bool scanned = pcT.reliefSettings.z != 0xffffffffu;
                float grassDetail = MeadowGrowth(xz) * (1.f - smoothstep(2.f, 12.f, footprint));
                // Pale windblown sand above a darker, smoother intertidal strip.
                // Both bands follow the actual terrain and the configured ocean.
                float pale = 1.f - smoothstep(34.f, 158.f, shore + 15.f * grain.x);
                // Reuse the soil noise for broad wet tongues and smaller dry
                // patches. Keep the sand saturated at the waterline itself.
                float wetReach = 1.f + .85f * broad.x;
                float beachDry = smoothstep(1.25f, 7.5f, shore / wetReach + clamp(grain.x, -1.f, 1.f));
                if (scanned)
                {
                    // Wet sand holds a thin film where the water recedes.
                    // Farther up the beach the wind alternates between
                    // patches of ripples and smoother, fine-grained sand.
                    float growth = saturate(.56f + 1.65f*grassDetail + .56f*grain.x);
                    float3 moss = lerp(float3(1.05f,.91f,.86f),float3(.65f,1.05f,1.18f),growth);
                    surface.albedo *= lerp(1.f.xxx, moss, meadowTurf);
                    // Shade the folds between turf pads with the same
                    // field used by the near mesh. A brighter rim of dry
                    // stems breaks up the boundary against the soil.
                    float pasture = pastureBed * (1.f-smoothstep(.10f,.38f,IN.color.g))
                                  * smoothstep(3.f,8.f,shore) * (1.f-smoothstep(.12f,.56f,pastureWidth));
                    [branch] if (pasture > .01f)
                    {
                        float3 pad = MeadowHummock(xz);
                        // Frayed root mats break the edge of each pad.
                        // Darker, less saturated soil shows between them.
                        float3 roots = TerrainGrain(xz,footprint,.24f,float2(.8f,.6f));
                        // Past a centimetre per pixel the repeated scan's
                        // relief reads as rows of dark pits. Drive the bed
                        // contrast from world-space clumps as stems recede.
                        float mat = .32f*roots.x + .14f*pockets.x + .06f*grain.x;
                        float coarse = smoothstep(.004f,.018f,footprint);
                        float fleck = turfRise*(1.f-coarse);
                        turfRise = lerp(turfRise, mat, coarse);
                        float crest = pad.x + .48f*roots.x + .26f*grain.x + 2.22f*turfRise;
                        float ridge = smoothstep(-.035f,.71f,crest);
                        float lip = 4.f * ridge*(1.f-ridge);
                        // Break up bright flower clusters across repeats.
                        // Leave patches of flowering turf over raised roots,
                        // with the quieter soil colour in exposed hollows.
                        float bloom = smoothstep(-.12f,.32f,grassDetail+.63f*bars.x+.34f*(pad.x-.5f));
                        float petal = smoothstep(.19f,.43f,surface.albedo.r);
                        // Dark peat in the troughs, olive moss on top.
                        // Keep the dry edge narrow so it reads as stems
                        // around a cushion, even in grazing sunlight.
                        float3 bed = lerp(float3(.34f,.27f,.20f),float3(.43f,.47f,.29f),ridge);
                        bed *= 1.f - .79f*petal*(1.f-bloom);
                        surface.albedo *= lerp(1.f.xxx, bed + lip*lip*float3(.15f,.11f,.06f), pasture);
                        float crease = saturate(.48f-.49f*ridge-1.35f*turfRise);
                        surface.albedo *= 1.f + pasture*clamp(1.4f*turfRise,-.31f,.20f);
                        float2 slope = .26f*roots.yz + .185f*pad.yz;
                        // Short moss cushions between sparse trees. Break the
                        // root mat into smaller crowns in the sheltered turf.
                        // Keep the open heath, wetland and leaf drifts intact.
                        float glade = smoothstep(.008f,.04f,IN.color.g) * (1.f-smoothstep(.12f,.27f,IN.color.g))
                                    * (1.f-smoothstep(.05f,.20f,IN.color.b)) * smoothstep(42.f,95.f,shore)
                                    * (1.f-smoothstep(.013f,.052f,fadeWidth));
                        [branch] if (pcT.reliefSettings.y != 0xffffffffu && glade > .001f)
                        {
                            float3 nap = TerrainGrain(xz,fadeWidth,.058f,float2(.28f,.96f));
                            float shoulder = .5f*ridge + .83f*roots.x + .58f*nap.x + .52f*turfRise;
                            float t = saturate((shoulder-.015f)/.525f);
                            float top = t*t*(3.f-2.f*t);
                            float edge = 4.f*top*(1.f-top);
                            float straw = edge*edge*smoothstep(-.14f,.33f,nap.x+.49f*turfRise);
                            // The bed already darkens exposed soil. Break it
                            // up with dry grains instead of painting a second
                            // dark patch over the same hollow.
                            float grit = saturate(.51f + 1.30f*nap.x + 3.50f*fleck);
                            float3 loam = float3(.63f,.88f,1.23f) + grit*float3(.69f,.54f,.42f);
                            float3 pigment = lerp(loam,float3(1.08f,1.22f,1.25f),top)
                                           + straw*float3(.52f,.40f,.28f);
                            // Dry, bent tips catch the light above dark
                            // roots. Reuse the cushion's filtered grain
                            // and crest, keeping the soil visible between.
                            float fan = (1.f-smoothstep(.26f,.40f,IN.color.r))
                                      * (1.f-smoothstep(.09f,.18f,IN.color.g))
                                      * smoothstep(.14f,.87f,pad.x+.35f*roots.x+.23f*pockets.x);
                            float tips = smoothstep(.39f,.92f,.44f*top+.62f*grit+.18f*nap.x+.12f*edge);
                            float3 thatch = lerp(float3(.82f,.72f,.86f),float3(1.90f,1.37f,2.10f),tips);
                            pigment *= lerp(1.f.xxx,thatch,fan);
                            crease *= 1.f - .43f*glade;
                            surface.albedo *= lerp(1.f.xxx, pigment, glade*pasture);
                            // Differentiate the 12 mm cushion across both root
                            // bands. The pad and scan already supply their own
                            // normals. Filter slopes on the longer pixel axis.
                            float tilt = (.012f*6.f/.525f)*t*(1.f-t)*(1.f-smoothstep(.009f,.032f,footprint));
                            slope += glade*tilt*((.83f/.24f)*roots.yz + (.58f/.058f)*nap.yz);
                        }
                        surface.ambientVisibility *= 1.f - pasture*crease;
                        surface.normal = normalize(surface.normal - pasture*float3(slope.x,0.f,slope.y));
                        MeadowMoss(surface, IN.worldPos, footprint, pasture*ridge*(1.f-petal),
                                   roots.yz + .34f*pad.yz);
                    }
                    // Integrate grass colour into the ground as individual
                    // stems fall below pixel size. Keep the same damp field
                    // boundaries and filtered growth bands as the cards.
                    float sward = DampMeadowWeight(IN.color.rgb, N.y, shore) * meadow
                                * smoothstep(2.f,8.f,aboveRiver) * smoothstep(.013f,.094f,pastureWidth);
                    float straw = smoothstep(-.31f,.29f, .72f*grassDetail + .68f*bars.x
                                                       + .50f*pockets.x + .39f*broad.x);
                    float3 crown = lerp(float3(.068f,.083f,.024f),float3(.215f,.176f,.071f),straw);
                    surface.albedo = lerp(surface.albedo, crown, .54f*sward);
                    cover.y = soilMask.x * (1.f - smoothstep(680.f,930.f,IN.worldPos.y));
                    float damp = 1.f - beachDry;
                    swashWet = cover.y * damp;
                    // Resolve the mean wet area first. The small channels
                    // below must fade to patchy coverage at distance.
                    float recede = shore+.19f*bars.x+.17f*pockets.x+.071f*grain.x;
                    float lip = smoothstep(-.25f,.53f,recede);
                    float retained = lerp(.69f,.46f,smoothstep(.19f,1.35f,recede));
                    surface.film = ocean * cover.y * smoothstep(.83f,.96f,N.y) *
                                   (1.f-smoothstep(.91f,1.73f,recede))*smoothstep(-.27f,.04f,shore)*retained;
                    swashWet *= 1.f-.39f*lip;
                    float ridges = smoothstep(-.18f, .28f, broad.x + .64f * grain.x);
                    float flatten = cover.y * saturate(.75f*damp + .54f*(1.f-ridges));
                    surface.normal = normalize(lerp(surface.normal, N, flatten));
                    float3 dryTint = lerp(float3(1.08f,1.11f,1.17f), float3(.87f,.82f,.79f), ridges);
                    // Pale deposits on the raised dunes carry a cooler
                    // mineral tint. Retain the warm wet foreshore.
                    float ridgeWind = smoothstep(5.f,19.f,shore+3.1f*bars.x) * pale;
                    dryTint *= lerp(1.f.xxx,float3(.91f,1.065f,1.29f),ridgeWind);
                    // Mix darker volcanic flour through the lower dunes.
                    // Keep the pale inland sand and the lake margins intact.
                    float ash = ocean * smoothstep(3.f,7.f,shore) * (1.f-smoothstep(27.f,65.f,shore));
                    dryTint *= lerp(1.f.xxx,float3(.57f,.74f,.99f),ash);
                    float3 tint = lerp(dryTint, float3(.31f,.32f,.34f), damp);
                    surface.albedo *= lerp(1.f.xxx, tint * (1.f + .14f * grain.x), cover.y);
                    // Wind-deposited soil under the marram crown. This
                    // is dry material contrast, independent of sun angle.
                    float trap = DuneHummock(bars,pockets).x * cover.y * beachDry;
                    trap *= (1.f-smoothstep(.04f,.25f,IN.color.g))
                          * (1.f-smoothstep(.18f,.76f,footprint));
                    surface.albedo *= lerp(1.f.xxx,float3(.71f,.64f,.55f),trap);
                    // Slip faces form across the same wind as the displaced
                    // dune. Bend the crests around hummocks. Filter the
                    // steeper lee edge first as it drops below a pixel.
                    float rippled = ridgeWind * cover.y * beachDry * (.37f+.63f*ridges)
                                  * (1.f-smoothstep(.04f,.25f,IN.color.g))
                                  * (1.f-smoothstep(.042f,.126f,footprint));
                    rippled *= smoothstep(-.46f,.11f,.58f*bars.x-pockets.x+.43f*grain.x);
                    [branch] if (rippled > .001f)
                    {
                        const float2 windAxis = float2(.52f,-.854f);
                        float phase = 20.7f * dot(xz,windAxis)
                                    + 10.1f*bars.x + 5.1f*pockets.x + 3.17f*grain.x;
                        float s, c;
                        sincos(phase,s,c);
                        float tooth = .48f*(1.f-smoothstep(.019f,.062f,footprint));
                        float2 rate = windAxis + .14f*pockets.yz + .19f*grain.yz;
                        float2 fall = rippled * .193f * rate * (c-tooth*(c*c-s*s));
                        float3 slope = float3(fall.x, 0.f, fall.y);
                        surface.normal = normalize(surface.normal - (slope - N*dot(slope,N)));
                        surface.albedo *= 1.f + rippled * .115f*s*(1.f-tooth*c);
                        surface.ambientVisibility *= 1.f - .18f*rippled*saturate(-s);
                    }
                    surface.roughness = lerp(surface.roughness, .26f, swashWet);
                    // Scanned ground keeps its pigment but still carries turf and sand relief.
                    surface.cortaoExclusion = lerp(.60f * meadowTurf, .90f, cover.y);
                    surface.normal = normalize(surface.normal);
                }
                else
                {
                    float ripple = sin(dot(xz, float2(2.4f, 4.6f)) + grain.x * 6.0f);
                    float wind = (1.0f - smoothstep(.1f, .5f, footprint)) * ripple;
                    float4 soil = WorldPaletteSample(pcT.frameUniforms, PALETTE_GROUND,
                        PaletteWeights(IN.color.rb), material);
                    float3 grass = soil.rgb * (1.f + .14f * grain.x + .31f * grassDetail);
                    float3 dune = lerp(soil.rgb * 1.16f, lerp(soil.rgb, float3(.97f,.81f,.55f), .76f), pale);
                    float3 sand = lerp(soil.rgb * float3(.24f,.21f,.18f), dune, beachDry)
                                * (1.f + .10f * grain.x + .05f * wind);
                    surface.cortaoExclusion = dot(cover, float2(.60f, .90f));
                    surface.albedo = surface.albedo * saturate(1.0f - cover.x - cover.y)
                                   + grass * cover.x + sand * cover.y;
                    surface.roughness = lerp(surface.roughness,soil.a,cover.x);
                    surface.roughness = lerp(surface.roughness,lerp(.26f,soil.a,beachDry),cover.y);
                    surface.normal = normalize(lerp(surface.normal,N,cover.x + cover.y)
                                             + float3(.025f,0,.048f) * wind * cover.y);
                }
            }
            // The 19.5 m overview carries the broad root-bed colour. Keep
            // smaller pockets of dried turf on exposed inland benches after
            // the grass meshes have faded. Granite ribs and gullies show
            // between patches. Reuse the filtered world-space grain.
            [branch] if (pcT.bankSlots != 0xffffffffu && shore > 410.f &&
                          IN.worldPos.y < 1270.f && pastureWidth > .025f && groundSpan < 4.f)
            {
                float openSlope = smoothstep(410.f,660.f,shore) * (1.f-smoothstep(1020.f,1270.f,IN.worldPos.y))
                                * (1.f-smoothstep(.055f,.34f,IN.color.g))
                                * (1.f-smoothstep(.10f,.29f,IN.color.b)) * smoothstep(15.f,30.f,aboveRiver);
                float mid = smoothstep(.025f,.14f,pastureWidth) * (1.f-smoothstep(1.7f,4.f,groundSpan));
                float ledge = .59f*broad.x + .26f*bars.x - .37f*dot(N.xz,bars.yz);
                float tuft = smoothstep(-.06f,.23f,ledge + .74f*bars.x + .65f*pockets.x);
                float soft = smoothstep(.535f,.73f,N.y+.15f*ledge);
                float bed = openSlope * mid * soft * tuft;
                float straw = smoothstep(-.30f,.39f,.73f*pockets.x+.77f*broad.x-.56f*bars.x);
                float3 tint = lerp(float3(.39f,.66f,.44f),float3(1.39f,1.18f,.89f),straw);
                surface.albedo *= lerp(1.f.xxx,tint,bed);
                surface.ambientVisibility *= 1.f-.13f*bed*(1.f-straw);
            }
            float shelf = 0.f;
            float cliff = AlpineWeight(snowLine, elevation) * (1.f - smoothstep(.44f, .92f, N.y));
            // Between the close rock projection and the distant overview,
            // cut ribs into exposed bluffs. Reuse the filtered ground
            // bands and their derivatives, including in the depth pass.
            [branch] if (pcT.bankSlots != 0xffffffffu && N.y < .963f && shore > 7.f && IN.worldPos.y < 1000.f)
            {
                float scarp = (1.f - smoothstep(.70f,.963f,N.y))
                            * (1.f - smoothstep(.14f,.46f,IN.color.r))
                            * (1.f - smoothstep(640.f,1000.f,IN.worldPos.y))
                            * smoothstep(7.f, 42.f, shore);
                float2 cut = broad.yz * clamp(6.f*broad.x,-1.f,1.f) + .32f*(grain.yz-broad.yz);
                float3 ledge = float3(cut.x, .38f*cut.x-.61f*cut.y, cut.y);
                ledge -= N * dot(N, ledge);
                surface.normal = normalize(surface.normal + .43f*scarp*ledge);
                surface.albedo *= max(.42f, 1.f + scarp*(.59f*grain.x + .21f*ledge.y));
                // Colluvium on dry slopes. Keep the
                // same soil grain as the track and shingle below the slope.
                float heath = (1.f-smoothstep(.72f,.91f,N.y))*smoothstep(.42f,.61f,N.y)
                            * (1.f-smoothstep(.28f,.47f,IN.color.r))
                            * (1.f-smoothstep(.12f,.28f,IN.color.g))
                            * smoothstep(48.f,172.f,shore) * (1.f-smoothstep(730.f,980.f,IN.worldPos.y));
                heath *= 1.f-smoothstep(.051f,.24f,pastureWidth);
                uint soilSlot = pcT.reliefSettings.x >> 16u;
                [branch] if (heath > .005f && soilSlot != 65535u)
                {
                    float2 at = GravelUV(xz);
                    float mip = GravelMip(groundSpan);
                    float4 dirt = ReliefSample(soilSlot,at,mip);
                    float4 grit = ReliefSample(pcT.bankSlots & 65535u,at,mip);
                    // Expose only the crowns where the grit meets the turf.
                    float ridge = .54f*grain.x + .31f*bars.x + .29f*pockets.x;
                    float cap = clamp(6.f*(grit.b-.5f),-.68f,.74f);
                    float chip = .58f*smoothstep(.15f,.67f,cap + .40f*ridge);
                    float scrub = smoothstep(-.25f,.53f,ridge+.36f*(dirt.b-.5f));
                    float coat = heath*(.83f - .48f*scrub + .16f*chip);
                    float3 earth = float3(.105f,.081f,.056f) * clamp(.57f+1.84f*(dirt.b-.5f),.15f,1.52f);
                    float3 stone = float3(.087f,.08f,.068f) * (.40f+.59f*cap+.70f*dirt.b);
                    float2 field = (lerp(dirt.rg,grit.rg,chip)-.5f)*3.11f;
                    float3 rough = float3(field.x,0.f,field.y);
                    surface.normal = normalize(surface.normal + coat*(rough - N*dot(rough,N)));
                    surface.albedo = lerp(surface.albedo * (1.f - heath*.07f),lerp(earth,stone,chip),coat);
                    surface.roughness = lerp(surface.roughness,dirt.a,coat);
                    surface.ambientVisibility *= 1.f - coat*.55f*(1.f-dirt.b)*(1.f-chip);
                }
            }
            [branch] if (cliff > 0.f)
            {
                // Tilt the strata through the mountain so even vertical faces
                // have ledges. Filter in 3D to avoid aliasing on steep slopes.
                float span = max(length(dxWorld), length(dyWorld));
                const float2 tilt = float2(.38f, -.61f);
                float2 rock = xz + IN.worldPos.y * tilt;
                float3 split = TerrainGrain(rock, span, 117.f, float2(.8f, -.6f));
                float3 chips = TerrainGrain(rock, span, 39.f, float2(.6f, .8f))
                             + TerrainGrain(rock, span, 14.f, float2(.96f, .28f));
                float2 grad = split.yz * clamp(7.f * split.x, -1.f, 1.f) + .64f * chips.yz;
                float3 ledge = float3(grad.x, dot(grad, tilt), grad.y);
                ledge -= N * dot(N, ledge);
                shelf = cliff * (.21f * split.x + .11f * chips.x + .12f * ledge.y);
                shelf -= AlpineRibScour(snowLine, elevation, N.y, shelf, split.x + .36f * chips.x);
                float3 relief = .32f*cliff * ledge;
                N = normalize(N + relief);
                surface.normal = normalize(surface.normal + relief);
                surface.albedo *= 1.f + cliff * (.48f * (abs(split.x) - .18f) + .23f * chips.x);
            }
            float snow = TerrainSnowCover(snowLine, elevation,
                surface.shadowNormal.y + .11f * grain.x + shelf);
            surface.snow = snow;
            powderDepth = PowderDepth(snowLine, elevation);
            float3 powder = TerrainPowder * (1.0f + 0.055f * grain.x);
            surface.albedo = lerp(surface.albedo, powder, snow);
            surface.roughness = lerp(surface.roughness, 0.88f, snow);
            surface.normal = normalize(lerp(surface.normal, N, snow));
            PowderRelief(surface, IN.worldPos, max(length(dxWorld), length(dyWorld)));
        }
        float3 rut = TerrainTrackSample(pcT.tracks, xz, true);
        surface.trackDepth = rut.x;
        float packed = saturate(rut.x * 5.0f);
        float bank = saturate(-rut.x * 7.0f);
        // A compressed base scatters less than freshly heaped powder.
        float remaining = max(0.f, powderDepth - rut.x);
        surface.scatter = surface.snow * (1.f - exp2(-1.85f * remaining)) * (1.f - .66f * packed);
        float3 slopeChange = float3(rut.y, 0, rut.z);
        surface.normal = normalize(surface.normal + slopeChange * surface.normal.y);
        surface.shadowNormal = normalize(surface.shadowNormal + slopeChange * surface.shadowNormal.y);
        surface.albedo *= 1.0f - packed * lerp(.35f, .18f, surface.snow) + .16f * bank;
        surface.ambientVisibility *= 1.0f - .28f * packed;
        surface.roughness *= 1.0f - .25f * packed;
    }
    // Keep material outputs in sync for SSR, lighting and the prepass.
    // Shelves retain a film, vertical faces drain and powder stays dry.
    float rain = pcT.frameUniforms.Get().clouds.rain;
    // Coastal cliffs expose the same jointed rock above and below
    // the storm line. Suppress loose sediment on the steepest cuts
    // and limit bright flecks after the height blend.
    float rock = (1.f-smoothstep(.62f,.89f,N.y)) * smoothstep(.10f,2.1f,shore)
               * (1.f-smoothstep(200.f,410.f,shore)) * smoothstep(9.f,19.f,aboveRiver);
    [branch] if (pcT.bankSlots != 0xffffffffu && rock > .001f)
    {
        const float2 tilt = float2(.14f,-.089f);
        float3 facet = TerrainGrain(xz+tilt*IN.worldPos.y, groundSpan, 6.1f, float2(.28f,-.96f));
        float fault = facet.x + .39f*broad.x + .13f*bars.x;
        float seam = (1.f-smoothstep(.019f,.125f,abs(fault))) * (1.f-smoothstep(.61f,3.54f,groundSpan));
        float2 grad = clamp(14.f*fault,-1.f,1.f) * (.63f*facet.yz+.29f*bars.yz);
        float3 relief = float3(grad.x, dot(grad,tilt), grad.y);
        surface.normal = normalize(surface.normal - rock*(relief-N*dot(relief,N)));
        float shade = clamp(.87f+.53f*facet.x+.39f*bars.x+.4f*pockets.x-.23f*seam,.24f,1.56f);
        float3 basalt = .009f + float3(.68f,.78f,.89f)*surface.albedo;
        surface.albedo = lerp(surface.albedo, basalt*shade, rock);
        surface.cortaoExclusion *= 1.f - rock;
        surface.ambientVisibility *= 1.f - .39f*seam*rock;
    }
    // Share the existing road sample with the alluvial bed. Its outer
    // verge includes exposed gravel between the wheel tracks.
    uint roadAtlas = pcT.reliefSettings.z >> 16u;
    bool roadReady = roadAtlas != 65535u && pcT.bankSlots != 0xffffffffu && footprint < 3.f && surface.snow < 1.f;
    float2 road = float2(1.f,0.f);
    [branch] if (roadReady)
        road = TerrainRoad(roadAtlas, uv);
    float strandRidge = 0.f;
    // Let the river win at an estuary. Outside its atlas, use the same
    // packed PBR pair for shingle beaches as for the alluvial shelves.
    // Tidal banks leave less room for a high gravel shelf. Release the
    // rapid before the coastal material takes over, then ease the coastal
    // marks in. Retain the full shelf height inland.
    float bankTop = lerp(10.f,17.f,smoothstep(18.f,42.f,shore));
    bool coast = aboveRiver >= bankTop && shore < 42.f && shore > -8.f;
    [branch] if ((aboveRiver < 17.f || coast) && pcT.bankSlots != 0xffffffffu)
    {
        float rapid = RapidShelf(uv, aboveRiver, true, bankTop);
        float drift = soilMask.x * (1.f-smoothstep(27.f,65.f,shore));
        float bluff = HeadlandSlope(IN.color.rgb, shore, N.y);
        float gravel = coast ? (shore < 13.f ? CoastalGravel(xz, footprint, IN.color.r, shore) : 0.f)
                             : AlluvialGravel(aboveRiver, bars.x, pockets.x);
        if (coast)
        {
            float tidalWeight = smoothstep(bankTop, bankTop+3.f, aboveRiver);
            gravel *= tidalWeight;
            bluff *= tidalWeight;
            // The tide sorts coarse grains into separate runs on the
            // painted beach. Stay above the water plane so the submerged
            // bed and its refraction agree at the edge of the wash.
            float beach = tidalWeight * smoothstep(.40f,.72f,IN.color.r) * smoothstep(.80f,.94f,N.y)
                        * smoothstep(.12f,.33f,shore) * (1.f-smoothstep(3.f,4.4f,shore));
            [branch] if (beach > .001f)
            {
                float2 tidal = TidalBars(shore, broad.x, bars.x, pockets.x, grain.x);
                float fine = 1.f-smoothstep(.15f,.78f,footprint);
                gravel = max(gravel, beach * tidal.x * fine);
                // Fine wet sand absorbs light below the last deposited
                // stones. Only the receding edge carries a sheet of sky.
                float ridge = shore - ShingleLevel(broad.x,bars.x);
                float wet = 1.f-smoothstep(-.54f,.53f,ridge+.087f*grain.x);
                float stain = saturate(.58f + .61f*pockets.x + .28f*grain.x);
                float3 iron = lerp(float3(.69f,.83f,1.07f),float3(1.03f,1.04f,1.12f),stain);
                // Repeated backwash packs dark volcanic fines between
                // the gravel runs. Leave the pebble crowns and the dry
                // side of the ridge on the original iron-rich material.
                float packedSand = ocean * (1.f-surface.snow) * smoothstep(.39f,.80f,wet)
                                 * (1.f-smoothstep(.10f,.55f,tidal.x));
                float fineStain = lerp(stain, .12f+.11f*stain, packedSand);
                float3 fines = lerp(float3(.34f,.47f,.71f),float3(.59f,.69f,.88f),fineStain);
                strandRidge = beach * tidal.x * fine;
                // Local changes in grain size break up the reflection
                // where water runs away between the raised grains.
                [branch] if (fadeWidth < .096f)
                {
                    // Use projected area for colour to resolve grit at a
                    // grazing angle, but attenuate the normal with the
                    // longest axis before its specular lobe can sparkle.
                    float3 grit = TerrainGrain(xz,fadeWidth,.034f,float2(.6f,-.8f));
                    float3 salt = TerrainGrain(xz,fadeWidth,.015f,float2(.28f,.96f));
                    // The compact bed still catches fine quartz. Reduce
                    // coarse clots first, retaining the smaller flecks.
                    float chip = smoothstep(.26f,.44f,salt.x+.32f*grit.x-.035f*packedSand);
                    float dust = clamp((.68f-.345f*packedSand)*grit.x
                                     + (.81f-.30f*packedSand)*salt.x,-.62f,.72f);
                    float3 quartz = lerp(float3(1.48f,1.17f,.89f),float3(.97f,1.28f,1.66f),
                                         smoothstep(-.3f,.3f,grit.x));
                    surface.albedo *= 1.f + beach*(dust + chip*quartz);
                    float2 gradient = (.11f-.055f*packedSand)*grit.yz*(1.f-smoothstep(.009f,.023f,footprint))
                                    + .16f*salt.yz*(1.f-smoothstep(.004f,.010f,footprint));
                    surface.normal = normalize(surface.normal - beach*float3(gradient.x,0.f,gradient.y));
                    [branch] if (surface.film > .001f)
                    {
                        // Break the runnels where they cross the 61 cm
                        // patches of raised sand. Retain the large patches
                        // when fine detail has filtered away.
                        float patch = grain.x - (broad.x + bars.x + pockets.x);
                        float channel = SwashChannel(xz,drainage,fadeWidth,grain.x + patch);
                        float pool = .72f*channel-.77f*patch-.28f*grit.x;
                        float resolve = 1.f-smoothstep(.043f,.096f,fadeWidth);
                        surface.film = saturate(surface.film*(1.f + beach*resolve*pool));

                        // A receding sheet strands airy flecks and mineral
                        // grit in broken arcs. The lower trace drains around
                        // pockets in the sand, the upper follows the low bar.
                        float drag = .074f*channel + .024f*grit.x;
                        float upper = tidal.y - .68f + .072f*patch + drag;
                        float lower = shore - .37f + .27f*pockets.x - .13f*patch + drag;
                        float gap = min(abs(upper),abs(lower));
                        float blur = min(.014f,.47f*groundSpan*length(drainage));
                        float arc = (1.f-smoothstep(.002f,.012f+blur,gap))*(.014f/(.014f+blur));
                        float deposit = arc*beach*packedSand*smoothstep(.20f,.41f,surface.film)
                                      * (1.f-smoothstep(.018f,.04f,fadeWidth))
                                      * smoothstep(-.41f,.03f,patch + .36f*channel + .42f*pockets.x);
                        float fleck = .14f + .86f*smoothstep(-.21f,.23f,
                                         channel + .74f*grit.x - .42f*patch + .24f*salt.x);
                        surface.albedo *= 1.f - .58f*deposit*(1.f-fleck);
                        surface.albedo += float3(.35f,.265f,.205f)*(deposit*fleck);
                        surface.film *= 1.f - .34f*deposit;
                    }
                }
                surface.albedo *= lerp(1.f.xxx,lerp(iron,fines,wet),beach);
                surface.cortaoExclusion = lerp(surface.cortaoExclusion, .90f, beach);
                surface.roughness = lerp(surface.roughness,.24f,wet*beach);
            }
            // Thorny turf alternates with narrow runs of exposed shingle.
            // Break the horizontal tide band with the local fall line.
            float2 across = float2(N.z, -N.x);
            float streak = dot(across, grain.yz) + .62f*grain.x;
            gravel = max(gravel, bluff * smoothstep(-.44f, .38f, streak));
            float turf = bluff * (1.f-gravel) * (1.f-rock);
            gravel *= 1.f-.59f*rock;
            surface.albedo *= lerp(1.f.xxx, float3(.73f,.62f,.56f) * clamp(.82f + .68f*grain.x,.32f,1.3f), turf);
        }
        // The middle of a steep chute is scoured stone. Keep the snow
        // response on top, and let bare facets drain towards the stream.
        [branch] if (rapid > .001f)
        {
            // The scoured swash blends into pockets of dry moss and
            // fine shingle. On steep bedrock the loose material falls
            // away, opening darker runs between the washed stones.
            float high = smoothstep(1.06f,4.6f,aboveRiver + 2.4f*bars.x - 1.65f*pockets.x);
            float shelf = smoothstep(.60f,.91f,N.y);
            float pocket = smoothstep(-.30f,.29f, .84f*pockets.x + .64f*bars.x + .31f*grain.x);
            float scatter = saturate(.58f + .46f*pocket - .31f*high);
            float mat = high * pocket * shelf;
            // Pockets hold sediment. Drainage exposes the edges of
            // the harder bands, especially close to a vertical face.
            float ledge = smoothstep(.16f,.49f,abs(.74f*bars.x-.93f*pockets.x+.21f*grain.x));
            gravel *= 1.f-rapid*ledge*(1.f-.73f*shelf);
            gravel = max(gravel, rapid * scatter*(1.f-.66f*ledge));
            gravel *= 1.f - rapid*.67f*mat;
            float skerry = rapid * (1.f - surface.snow);
            float seam = abs(.65f*grain.x + .68f*bars.x + .32f*pockets.x);
            float stratum = clamp(.72f + .56f*broad.x + .32f*grain.x - .56f*seam, .22f, 1.28f);
            float3 basalt = float3(.044f,.042f,.038f) * stratum;
            // Keep the original bed's fine material and relief between
            // deposits, especially on the drier shoulders of gravel bars.
            float fineRoots = 1.f - smoothstep(.10f,.44f,footprint);
            float3 shoot = TerrainGrain(xz,footprint,.31f,float2(.8f,.6f));
            float crest = .36f*pockets.x+.38f*bars.x+.17f*grain.x+.99f*shoot.x;
            float pads = smoothstep(-.17f,.26f,crest + .28f*mat);
            float onBank = smoothstep(.87f,3.8f,aboveRiver+1.05f*bars.x-.87f*pockets.x);
            float keep = onBank * shelf * (.67f + .33f*pads);
            float3 turf = lerp(float3(.67f,.46f,.28f),float3(1.17f,.95f,.48f),pads);
            float contrast = clamp(.93f + .86f*shoot.x + .56f*grain.x,.19f,1.68f);
            // Floods rework dune sand into a bank of pale mineral fines.
            // Avoid dyeing that bed a second time with the dry grass tint.
            // Coarser shingle persists higher on the open, scoured faces.
            float fines = smoothstep(2.f,6.8f,aboveRiver + .93f*bars.x - 1.24f*pockets.x);
            float luma = dot(surface.albedo, float3(.2126f,.7152f,.0722f));
            float3 silt = lerp(luma.xxx, surface.albedo, .31f) *
                          lerp(float3(.39f,.41f,.44f),float3(.82f,.83f,.80f),fines);
            float mantle = saturate(.95f-.66f*fines+.48f*grain.x-.68f*shoot.x);
            gravel = max(gravel, rapid*drift*mantle*shelf);
            float3 substrate = lerp(surface.albedo*turf, silt, drift);
            basalt = lerp(basalt, substrate*contrast, keep);
            surface.albedo = lerp(surface.albedo, basalt, skerry);
            surface.cortaoExclusion *= 1.f - skerry;
            float2 rootSlope = .16f*grain.yz + fineRoots*keep*(.31f*shoot.yz + .19f*pockets.yz);
            surface.normal = normalize(surface.normal - skerry * float3(rootSlope.x, 0, rootSlope.y));
            surface.roughness = lerp(surface.roughness,.53f+.34f*high,skerry);
            surface.ambientVisibility *= 1.f - skerry*.34f*keep*(1.f-pads);
            MeadowMoss(surface,IN.worldPos,footprint,skerry*keep*pads,shoot.yz);
            // Fade from retained beach moisture at the edge of a river shelf.
            swashWet = lerp(swashWet, 1.f - smoothstep(.58f, 3.6f, aboveRiver + 1.4f*bars.x - 1.1f*pockets.x), skerry);
        }
        // Below the last rapid storm waves can wash gravel high up
        // a sloping riverbank. Use clearance from the actual local
        // water sheet. A fixed world height would cut across the river.
        float tidalBar = 0.f;
        [branch] if (!coast && shore < 15.f && aboveRiver < 5.f)
        {
            float reach = (1.f-smoothstep(5.f,10.f,abs(shore-aboveRiver))) *
                          smoothstep(.63f,.92f,N.y)*(1.f-surface.snow);
            float barHeight = aboveRiver + .31f*grain.x + .55f*bars.x - .38f*pockets.x;
            tidalBar = reach * (1.f-smoothstep(1.13f,3.8f,barHeight));
            float pebble = saturate(.87f - .74f*pockets.x + .43f*grain.x);
            gravel = max(gravel,tidalBar*pebble);
            // Wind leaves pale dry sand between the lenses of gravel.
            // Darker basalt dust collects in the hollows and stays damp.
            float patches = saturate(.72f + .46f*grain.x - .38f*broad.x);
            float silt = max(tidalBar,.64f*reach*(1.f-smoothstep(2.4f,4.7f,barHeight)));
            surface.albedo *= lerp(1.f.xxx,
                lerp(float3(.29f,.42f,.53f),float3(.54f,.65f,.78f),patches),silt);
            swashWet = max(swashWet,tidalBar*(1.f-smoothstep(.22f,1.56f,barHeight)));
        }
        gravel *= smoothstep(.36f, .73f, N.y) * (1.f - surface.snow);
        float damp = 1.f - smoothstep(.08f, coast ? 2.6f : .94f, (coast ? shore : aboveRiver) + .24f * grain.x);
        [branch] if (gravel > .001f)
        {
            float2 bankUV = GravelUV(xz);
            // The tide sorts small rounded stones into the upper bar.
            // Keep the alluvial rock scale in the river and tidal pools.
            bool sortedBeach = coast && IN.color.r >= .56f;
            if (sortedBeach)
                bankUV = TerrainDriftUV(xz, 1.65f / GravelPeriod);
            float area = abs(dxWorld.x*dyWorld.z - dxWorld.z*dyWorld.x);
            float fine = clamp(1.3f*sqrt(area),.29f*footprint,footprint);
            float shelfDetail = max(rapid,tidalBar);
            float mip = GravelMip(lerp(footprint,fine,coast ? smoothstep(.40f,.72f,IN.color.r) : shelfDetail));
            // Resolve close heads of shingle on steep banks. Fade the
            // extra parallax with the unmodified projected footprint.
            float nearBank = shelfDetail * (1.f-smoothstep(1.6f,3.8f,mip));
            mip = max(0.f, mip + (sortedBeach ? .72f : 0.f) - .44f * nearBank);
            float3 eye = pcT.frameUniforms.Get().cameraPos.xyz - IN.worldPos;
            float facing = dot(eye, N);
            float depth = lerp(.032f,.056f,nearBank) * (1.f-.26f*strandRidge);
            float2 ray = (eye - N * facing).xz * (depth / GravelPeriod) /
                         max(facing, .26f * length(eye) + 1.e-5f);
            float pom = (pcT.reliefSettings.x & 255u) >= 2u ? 1.f - smoothstep(.3f, 2.6f, mip) : 0.f;
            float4 detail = ReliefTrace(pcT.bankSlots & 65535u, bankUV, mip, ray, pom);
            float4 stone = ReliefSample(pcT.bankSlots >> 16, bankUV, mip);
            float3 gradient = float3(detail.r * 2.f - 1.f, 0.f, detail.g * 2.f - 1.f);
            float3 tint = lerp(float3(.94f,.94f,.97f),float3(.41f,.43f,.45f),damp);
            if (coast)
            {
                // Keep individual pebbles intact at the turf boundary.
                // The height map is centered at .5 with ~.15 usable range.
                float relief = clamp((detail.b-.5f)*6.f,-.6f,.6f);
                float exposed = saturate(gravel + (1.f-gravel)*gravel*
                                         (2.6f*relief + 1.4f*(grain.x-broad.x)));
                gravel = smoothstep(.08f,.93f,exposed)*(1.f-.81f*rock);
                gradient *= 1.28f;
                tint *= float3(.51f,.54f,.56f) * (1.f + .54f*relief);
                float weight = smoothstep(.03f,.57f,strandRidge);
                gradient *= 1.f+.42f*weight;
                tint *= lerp(1.f.xxx,float3(.65f,.69f,.74f)*(1.f+.93f*relief),weight);
                detail.a *= 1.f - .39f*weight*saturate(.51f-1.6f*relief);
            }
            else
            {
                // Darker, mossy fines above the high water mark. Keep
                // individual bright crowns of washed stones in wet ground.
                float cap = clamp((detail.b-.5f)*7.f, -.76f, .8f);
                float pin = smoothstep(.49f,.65f,detail.b);
                float glaze = lerp(.7845f, .9411f, pin);
                float mineral = dot(stone.rgb,float3(.2126f,.7152f,.0722f));
                stone.rgb = lerp(stone.rgb, lerp(mineral.xxx,stone.rgb,.78f) * glaze, rapid);
                float moss = smoothstep(.31f,1.9f,aboveRiver + .83f*broad.x - .38f*cap);
                tint *= lerp(float3(.84f,.90f,.97f),float3(.43f,.50f,.32f),moss * (1.f-rapid));
                // Break up the deposit at a longer wavelength than
                // the repeating map and keep the silt between pebbles.
                tint *= (.86f + .53f*cap) * clamp(1.f+.70f*pockets.x, .63f, 1.22f);
                float high = smoothstep(.61f, 4.f, aboveRiver+1.6f*bars.x);
                // Exposed pebble crowns lose the dark organic coating
                // where a steep channel cuts fresh sand from a coastal dune.
                float3 bankStone = lerp(float3(.82f,.83f,.77f),float3(.58f,.52f,.37f),high);
                float3 washed = float3(.93f,.96f,.99f) * (.93f + .23f*pin);
                tint *= lerp(1.f.xxx, lerp(bankStone, washed, drift*high), rapid);
                float cavity = saturate(.47f + .78f*cap + .27f*grain.x);
                tint *= lerp(1.f,.26f+.66f*cavity,rapid);
                detail.a *= 1.f - rapid*.44f*(1.f-cavity);
                // A porous deposit darkens beyond the splash line, but
                // only the interstices retain a specular film of water.
                float salt = tidalBar * (1.f-rapid);
                tint = lerp(tint,lerp(float3(.12f,.135f,.16f),float3(.54f,.51f,.48f),cavity)*
                                  lerp(.69f,1.f,smoothstep(.12f,1.64f,aboveRiver)),salt);
                // On an exposed sand cut the flood leaves dark mineral
                // fines and pale chips. Keep the saturated shelf and paths.
                float scour = rapid * drift * (1.f-tidalBar) * smoothstep(1.75f,2.75f,aboveRiver)
                    * (1.f-smoothstep(.055f,.25f,max(damp,swashWet))) * smoothstep(.74f,.85f,road.x);
                [branch] if (scour > .001f)
                {
                    float3 bed = stone.rgb * tint;
                    float grey = dot(bed,float3(.2126f,.7152f,.0722f));
                    float3 chips = lerp(grey.xxx,bed,lerp(.72f,.26f,pin));
                    // Use the existing relief to separate crowns from their
                    // darker flanks. Limit highlights on pale quartz grains.
                    float worn = saturate(.49f + 1.4f*(.75f-stone.a) + .53f*cap);
                    float flank = 4.f * pin * (1.f-pin);
                    float gain = lerp(.54f,.91f,pin) * (.84f+.26f*worn) - .17f*flank;
                    gain *= 1.f - .29f*smoothstep(.13f,.31f,grey);
                    float3 hue = lerp(float3(1.f,1.f,1.02f),float3(.92f,.98f,1.05f),pin);
                    stone.rgb = lerp(bed,chips*hue*gain,scour);
                    tint = 1.f.xxx;
                }
                float drain = shelfDetail * (.38f+.52f*cavity);
                swashWet *= 1.f-drain;
                damp *= 1.f-drain;
                gradient *= 1.44f+.34f*rapid;
                gravel = smoothstep(.06f,.94f,gravel + gravel*(1.f-gravel)*2.7f*cap);
            }
            float3 gravelN = normalize(N + gradient - N * dot(N, gradient));
            surface.albedo = lerp(surface.albedo, stone.rgb * tint * (1.f + .51f * grain.x), gravel);
            surface.film *= 1.f - gravel;
            surface.cortaoExclusion = lerp(surface.cortaoExclusion, .40f, gravel);
            surface.roughness = lerp(surface.roughness, stone.a, gravel);
            surface.ambientVisibility = lerp(surface.ambientVisibility, detail.a, gravel);
            surface.sandShadow *= 1.f - gravel;
            surface.normal = normalize(lerp(surface.normal, gravelN, gravel));
            swashWet = max(swashWet, (coast ? .67f : 1.f) * damp * gravel);
        }
    }
    // The dirt and wheel paths are part of the ground, including normal,
    // roughness, wetness and visibility. Do not overlay a decal on snow.
    [branch] if (roadReady)
    {
        [branch] if (road.x < .74f)
        {
            float resolved = 1.f - smoothstep(.11f,.54f,footprint);
            float3 clod = TerrainGrain(xz,footprint,.31f,float2(.8f,.6f));
            float3 tuft = TerrainGrain(xz,footprint,.84f,float2(.6f,-.8f));
            // The berm wanders with erosion but the wheels follow the
            // graded bed. Keep the same rut centre as TerrainDisplacement.
            float bend = .033f*tuft.x + .019f*clod.x;
            float broken = .103f*pockets.x + .11f*tuft.x + .092f*clod.x;
            float lateral = road.x + broken + .034f*bars.x;
            float edge = 1.f - smoothstep(.274f,.491f,lateral);
            float axle = abs(road.x + bend - .19f);
            float rut = (1.f-smoothstep(.031f,.124f,axle))*road.y*resolved;
            float ridge = (1.f-smoothstep(.045f,.149f,road.x+.4f*bend))*road.y;
            float green = ridge*smoothstep(-.35f,.31f,.52f*pockets.x+tuft.x+.7f*clod.x+.057f);
            float worn = saturate(.95f-.16f*road.y+.40f*rut+.29f*bars.x+.15f*tuft.x);
            // The longer projected axis can be many pixels deep along a
            // low camera ray. Resolve the dirt across the wheel path with
            // two half-width taps along that axis. Use world derivatives
            // measured before the page rejection and the UV wrap.
            const float soilScale = 1.f/1.82f;
            float2 soilUV = TerrainDriftUV(xz,soilScale);
            float2 axes2 = float2(dot(dxWorld.xz,dxWorld.xz),dot(dyWorld.xz,dyWorld.xz));
            float2 along = axes2.x > axes2.y ? dxWorld.xz : dyWorld.xz;
            float spread = saturate(2.f-2.8f*min(axes2.x,axes2.y)/max(1.e-10f,footprint*footprint));
            float2 tap = .25f*soilScale*along*spread;
            float soilMip = log2(max(1.f,footprint*1024.f*soilScale*(1.f-.5f*spread)));
            uint soilSlot = pcT.reliefSettings.x >> 16u;
            float4 dirt = ReliefSample(soilSlot,soilUV-tap,soilMip);
            [branch] if (spread > .001f)
                dirt = .5f*(dirt+ReliefSample(soilSlot,soilUV+tap,soilMip));
            // The same relief field breaks up the boundary, lifts pebbles out
            // of the wheel paths and casts a dark contact at their base.
            float2 bankUV = GravelUV(xz);
            float mip = GravelMip(footprint);
            float3 eye = pcT.frameUniforms.Get().cameraPos.xyz - IN.worldPos;
            float facing = dot(eye,N);
            float2 ray = (eye-N*facing).xz*(.041f/GravelPeriod)/max(facing,.27f*length(eye)+1.e-5f);
            float pom = (pcT.reliefSettings.x & 255u) >= 2u ? 1.f - smoothstep(.3f,2.6f,mip) : 0.f;
            float4 detail = ReliefTrace(pcT.bankSlots & 65535u,bankUV,mip,ray,pom);
            float4 stones = ReliefSample(pcT.bankSlots >> 16u,bankUV,mip);
            float cap = clamp((detail.b-.5f)*6.f,-.85f,.82f);
            float deposit = smoothstep(.14f,.38f,road.x+.39f*broken);
            // The tyres pack loose fines into the tracks. Leave protruding
            // stones in the troughs but gather most along the shoulders.
            float loose = .39f*deposit - .23f*rut + .23f*tuft.x + .46f*clod.x;
            float fleck = smoothstep(.25f,.59f,loose+.53f*cap);
            float verge = 1.f-smoothstep(.38f,.56f,lateral-.058f*cap);
            float cover = saturate(worn*edge + .46f*fleck*verge)*(1.f-.87f*green);
            cover *= (1.f-surface.snow)*(1.f-smoothstep(1.2f,3.f,footprint));
            // Broad patches of compacted clay dry pale. Let the original
            // stone relief break up their rims and collect grit in cracks.
            float plate = .86f*clod.x+.44f*tuft.x+.29f*pockets.x+.21f*(dirt.b-.5f);
            float skin = smoothstep(.07f,.31f,plate+.058f*cap);
            float rim = 4.f*skin*(1.f-skin);
            // Exposed clay dries first on raised plates. The lower fines
            // stay dark, especially at the broken rim and in the wheel rut.
            float clay = saturate(.52f + 1.57f*(dirt.b-.5f) + .08f*clod.x);
            float3 dust = float3(.102f,.079f,.062f)*clay*(.9f+.39f*broad.x+.22f*clod.x);
            dust *= 1.f + .84f*skin - .27f*rim;
            float3 color = lerp(dust,stones.rgb*float3(.4f,.37f,.35f)*(.93f+.29f*cap),fleck);
            // Walkers expose sharp pieces across the path. Keep the
            // existing cover and its silhouette on all road types.
            // One RG8 step fades out any filtered wheel-track boundary.
            float foot = (1.f-smoothstep(0.f,1.f/255.f,road.y))
                       * (1.f-smoothstep(.35f,.52f,lateral))
                       * (1.f-smoothstep(.017f,.072f,footprint));
            float contact = 1.f;
            [branch] if (foot > .001f)
            {
                // Pick the raised, smooth granite from the shared relief
                // pair. Break up repeated groups with the same metre-scale
                // bed fields used by the road vertices.
                float exposure = .71f*cap + .54f*(.80f-stones.a) + .15f*deposit
                               + .21f*clod.x + .11f*tuft.x;
                float chip = smoothstep(.16f,.52f,exposure);
                float border = 4.f*chip*(1.f-chip);
                float fines = saturate(1.36f*(clay-.47f)+.47f) * (1.01f+.30f*broad.x+.19f*clod.x)
                            * (.97f+.33f*skin-.16f*rim);
                float iron = saturate(.49f+1.06f*bars.x+.49f*tuft.x);
                float3 loam = fines*(float3(.100f,.086f,.084f)+iron*float3(.016f,.005f,-.009f));
                float3 granite = stones.rgb*float3(.51f,.51f,.55f)*(.94f+.23f*cap);
                color = lerp(color,lerp(loam,granite,chip),foot);
                fleck = lerp(fleck,chip,foot);
                contact -= .22f*border*foot;
            }
            color *= (1.f-.16f*rut)*(1.f+.38f*bars.x);
            float2 relief = lerp(dirt.rg*2.f-1.f,detail.rg*2.f-1.f,fleck);
            float3 slope = float3(relief.x,0.f,relief.y)*(1.53f-.35f*skin);
            slope -= .12f*rim*float3(clod.y,0.f,clod.z);
            float3 roadN = normalize(N+slope-N*dot(N,slope));
            surface.normal = normalize(lerp(surface.normal,roadN,cover));
            surface.albedo = lerp(surface.albedo,color,cover);
            surface.cortaoExclusion *= 1.f - cover;
            surface.roughness = lerp(surface.roughness,clamp(lerp(dirt.a,stones.a,fleck)-.11f*rut+.07f*skin,.45f,.96f),cover);
            float cavity = saturate(.31f+1.08f*dirt.b+.29f*clod.x+.1f*cap);
            surface.ambientVisibility = lerp(surface.ambientVisibility,lerp(cavity,detail.a,fleck)*contact,cover);
            surface.sandShadow *= 1.f - cover;
        }
    }
    float hold = saturate(.24f + .78f * surface.shadowNormal.y + .28f * broad.x);
    // Raindrops disrupt the smooth return without drying the surface.
    surface.film *= (1.f-surface.snow) * (1.f-.42f*rain);
    [branch] if (surface.film > .001f)
    {
        // A continuous film fills small hollows. Keep the larger shelf
        // slope so that its reflection points in the right direction.
        float3 sheet = normalize(float3(-.78f*drainage.x,1.f,-.78f*drainage.y));
        surface.normal = normalize(lerp(surface.normal, sheet, .76f*surface.film));
    }
    swashWet = max(swashWet,surface.film);
    surface.sandShadow *= (1.f-swashWet) * (1.f-surface.snow);
    surface.wet = rain * hold * (1.f - surface.snow);
    surface.albedo *= 1.f - .39f * surface.wet;
    surface.wet = max(surface.wet, .86f * swashWet);
    surface.roughness = lerp(surface.roughness, min(.145f-.082f*surface.film, surface.roughness), surface.wet);
    return surface;
}
