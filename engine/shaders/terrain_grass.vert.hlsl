// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_GRASS
#include "terrain_grid.hlsli"
#include "procedural_surface.hlsli"
#include "terrain_material.hlsli"
#include "wind_volumes.hlsli"

uint GrassHash(uint v)
{
    v ^= v >> 16;
    v *= 0x7feb352du;
    v ^= v >> 15;
    v *= 0x846ca68bu;
    return v ^ (v >> 16);
}

float Random01(uint v)
{
    return float(GrassHash(v) >> 8u) * (1.0f / 16777216.0f);
}

// Draw some of the existing beach candidates along the run-up line.
// Intersect the parent triangle in barycentric space before locating
// its refined triangle. Avoid a second terrain height query per stone.
bool ShingleCrossing(float3 heights, float level, float t, out float2 uv)
{
    float3 h = heights-level;
    uint mask = uint(h.x > 0) | (uint(h.y > 0) << 1) | (uint(h.z > 0) << 2);
    uv = 0.f;
    if (mask == 0u || mask == 7u)
        return false;
    // Keep t on the same end of the crossing when the second estimate
    // passes the middle vertex. The isolated corner then changes sides.
    bool reverse = countbits(mask) == 2;
    uint a = firstbitlow(reverse ? (7u ^ mask) : mask);
    uint b = (a+1u)%3u, c = (a+2u)%3u;
    const float2 corners[3] = {float2(0,0), float2(1,0), float2(0,1)};
    float2 p = lerp(corners[a],corners[b],h[a]/(h[a]-h[b]));
    float2 q = lerp(corners[a],corners[c],h[a]/(h[a]-h[c]));
    uv = lerp(p,q,reverse ? 1.f-t : t);
    return true;
}

// Only accepted sites cross the task/mesh boundary. Leave the layer, wind
// and vertex table in their original per-draw storage. The vertex fallback
// evaluates the same two functions without materializing a GPU work list.
struct GrassSite
{
    uint lane, seed, flags;
    float3 root, normal;
    float4 paint;
    float fade, variation, heath, marsh, meadow;
    float tidalGrass, dune, stand, shade, pasture, crownSize;
    float drift, hillside, fescue, dryRim, glade, raised, vergeHeight, wornGrass;
    float deposit, rapid, damp, strand, ridge, sandLag, roadChip;
    float3 tideBands;
};

static const uint SiteMixed = 1u;
static const uint SiteSheltered = 2u;
static const uint SiteLowFan = 4u;

// One draw per stream, up to 64 stable sites per batch. Scatter directly on the selected
// triangle, including stitched edges and the current parent morph. No
// separate collision or height texture lookup can lift roots off the mesh.
bool GrassRoot(uint instance, SurfaceLayer layer, out GrassSite site)
{
    site = (GrassSite)0;
    uint candidates = pcT.reliefSettings.x & 255u;
    uint lane = instance % candidates;
    uint4 batch = pcT.grass.Get().batches[instance / candidates];
    bool custom = layer.tint.w > 0.f;
    float growth = float(custom ? batch.z >> 16u : batch.y >> 8u) / 65535.f;
    if (growth <= 0.f)
        return false;
    TerrainPatch leaf = pcT.patches.Get().items[batch.x];
    uint2 cell = uint2(batch.y & 15u, (batch.y >> 4u) & 15u);
    uint first = batch.z & 65535u;
    uint ordinal = first + lane;
    bool folded = layer.tint.w < 0.f;
    bool cards = layer.tint.w == 0.f && pcT.firstVisible != 0xffffffffu;
    uint salt = pcT.reliefSettings.x >> 8u;
    uint seed = GrassHash(batch.w + ordinal + salt);
    // Use the full-density stride even when the graph skips lanes. Changing
    // the layer weight then preserves every retained seed and position.
    // Preserve the original 11 upright roots at 1x. The extra 53 lanes
    // at 6x use a disjoint sequence after all 64 batches of that prefix.
    uint group = first / 64u;
    if (cards)
        ordinal = lane < 11u ? group * 11u + lane : 64u * 11u + group * 53u + lane - 11u;
    else if (folded)
        ordinal = group * 32u + lane;
    // Jitter the sparse prefix more than the dense infill. Never vary
    // the offset of a given root with distance or wind.
    float spread = cards ? (ordinal < 33u ? .11f : .061f) : .013f;
    float2 jitter = float2(Random01(batch.w + salt), Random01(batch.w + salt + 1u));
    float2 uv = frac(jitter + float(ordinal) * float2(0.754877666f, 0.569840296f)
                     + spread * float2(Random01(seed), Random01(seed + 1u)));
    bool refined = (leaf.grid & TERRAIN_REFINED) != 0u;
    uint2 sub = 0;
    if (refined)
    {
        sub = min(uint2(uv * 16.0f), 15u);
        uv = uv * 16.0f - sub;
    }
    bool upper = uv.x + uv.y > 1.0f;
    if (upper)
        uv = 1.0f - uv;
    // A refined triangle never straddles the diagonal of its parent.
    // Fetch its three parent corners once. On the shared diagonal the
    // opposite corner carries zero weight, even for stitched edges.
    uint diagonal = sub.x + sub.y + uint(upper);
    bool parentUpper = refined ? (diagonal >= 16u) : upper;
    TerrainPoint a = PatchPoint(leaf, cell + (parentUpper ? 1u : 0u));
    TerrainPoint b = PatchPoint(leaf, cell + uint2(!parentUpper, parentUpper));
    TerrainPoint c = PatchPoint(leaf, cell + uint2(parentUpper, !parentUpper));
    float shoreBoost = .25f * float((uint(layer.channels.w) >> 3u) & 255u);
    float pockets = float(uint(layer.channels.w) >> 11u) / 15.f;
    uint64_t tracks = pcT.grass.Get().tracks;
    float bumps = 0.f;
    [branch] if (tracks != 0)
        bumps = vk::RawBufferLoad<float>(tracks + 8u);
    float3 elevations = float3(a.world.y,b.world.y,c.world.y) - pcT.waterLevel;
    bool projected = false;
    // Keep lane zero for the sparse underlying field. Only redirect extra
    // tidal sites on painted sand. The mask and river tests below still
    // decide whether a stone can be emitted at the chosen location.
    [branch] if (custom && shoreBoost > 0.f && lane != 0u &&
                  max(a.paint.r,max(b.paint.r,c.paint.r)) > .4f &&
                  min(elevations.x,min(elevations.y,elevations.z)) < 2.8f &&
                  max(elevations.x,max(elevations.y,elevations.z)) + bumps > .85f)
    {
        // TerrainBumps adds [0, bumps] to the bed. Seed on the broad
        // contour minus its mean uplift, then use the local uplift in
        // the correction. Otherwise entire stretches rise far enough
        // above the bare triangle to fail the narrow gravel mask.
        float2 centre = (a.world.xz+b.world.xz+c.world.xz)/3.f;
        float coarse = TerrainGrain(centre,0.f,26.f,float2(.8f,.6f)).x;
        float level = ShingleLevel(coarse,0.f) - .5f*bumps;
        // Evenly cover the contour instead of repeatedly sampling a
        // small part of it. Vary the phase per cell and jitter each root.
        float along = frac(jitter.x + float(ordinal)*.618034f + .056f*Random01(seed+637u));
        float2 at;
        float width = .058f*(Random01(seed+73u)+Random01(seed+151u)-1.f);
        float lo = min(elevations.x,min(elevations.y,elevations.z));
        float hi = max(elevations.x,max(elevations.y,elevations.z));
        float guess = lerp(lo,hi,clamp((level-lo)/max(.001f,hi-lo),.02f,.98f));
        if (ShingleCrossing(elevations, guess, along, at))
        {
            float2 xz = a.world.xz + at.x*(b.world.xz-a.world.xz) + at.y*(c.world.xz-a.world.xz);
            float3 broad = TerrainGrain(xz,0.f,26.f,float2(.8f,.6f));
            float3 bars = TerrainGrain(xz,0.f,7.1f,float2(.96f,-.28f));
            float3 pockets = TerrainGrain(xz,0.f,2.3f,float2(.28f,.96f));
            float3 uplift = TerrainBumps(xz,bumps) * smoothstep(.15f,1.3f,guess);
            // TerrainGrain gradients are per lattice cell. Convert to
            // metres to match TerrainBumps. Keep the wide bands of the
            // sand bed and tidal mask. Fine ripples stay on the surface.
            broad.yz /= 26.f;
            bars.yz /= 7.1f;
            pockets.yz /= 2.3f;
            float3 bed = .32f*(.17f*bars + .10f*pockets);
            float3 adjustment = .14f*pockets - .019f*(broad+bars+pockets) - bed - uplift;
            level = ShingleLevel(broad.x,bars.x) + adjustment.x + width;
            // Intersect the local tangent plane of the ridge. A constant
            // height misses the gravel by metres on a long, shallow beach.
            float2 slope = -1.14f*broad.yz - .38f*bars.yz + adjustment.yz;
            float3 tilt = float3(dot(slope,a.world.xz-xz),dot(slope,b.world.xz-xz),
                                 dot(slope,c.world.xz-xz));
            if (ShingleCrossing(elevations - tilt, level, along, at))
            {
                projected = true;
                if (refined)
                {
                    float2 xy = (parentUpper ? 1.f-at : at)*16.f;
                    sub = min(uint2(xy),15u);
                    float2 fracUV = xy-sub;
                    upper = fracUV.x+fracUV.y > 1.f;
                    uv = upper ? 1.f-fracUV : fracUV;
                }
                else
                    uv = at;
            }
        }
    }
    // The refined terrain displaces each sub-triangle corner. Capture the
    // displacement gradient beside the corner height so the grass card can
    // follow the SAME displaced surface (see the normal adjustment below).
    float2 dispSlopeA = 0.f, dispSlopeB = 0.f, dispSlopeC = 0.f;
    [branch] if (refined)
    {
        float2 origin = float2(parentUpper ? 16u-sub : sub) * (1.f/16.f);
        float step = parentUpper ? -1.f/16.f : 1.f/16.f;
        TerrainPoint cornerA = DisplacedCorner(leaf, a, b, c, origin + step * uint(upper), cell, parentUpper, dispSlopeA);
        TerrainPoint cornerB = DisplacedCorner(leaf, a, b, c, origin + step * uint2(!upper, upper), cell, parentUpper, dispSlopeB);
        c = DisplacedCorner(leaf, a, b, c, origin + step * uint2(upper, !upper), cell, parentUpper, dispSlopeC);
        a = cornerA;
        b = cornerB;
    }
    [branch] if (tracks != 0)
    {
        a.world.y += TerrainBedOffset(tracks, bumps, a.world).x;
        b.world.y += TerrainBedOffset(tracks, bumps, b.world).x;
        c.world.y += TerrainBedOffset(tracks, bumps, c.world).x;
    }
    float3 ab = b.world - a.world;
    float3 ac = c.world - a.world;
    float3 root = a.world + ab * uv.x + ac * uv.y;
    float4 paint = a.paint + (b.paint - a.paint) * uv.x + (c.paint - a.paint) * uv.y;
    // A site gets the same dissolve on approach and retreat. Stagger the
    // endpoints per seed so neighboring clumps do not vanish in rings.
    // The full-size geometry and wind stay independent of distance.
    float3 eye = pcT.frameUniforms.Get().cameraPos.xyz;
    float radius = pcT.frameUniforms.Get().terrainScatterRadius;
    if (folded)
        radius *= .75f; // terrain_surfaces::GroundCardRadius
    float fadeEnd = radius * (1.f - .10f * Random01(seed + 83u));
    float eyeDistance = length(root - eye);
    float fade = 1.f - smoothstep(.65f * fadeEnd, fadeEnd, eyeDistance);
    // The final dense batches used to switch together as the eye crossed
    // a cell. Dissolve them over an overlapping interval, staggered by root.
    if (!custom && group > 0u)
    {
        float demand = clamp(leaf.region.z * leaf.region.z / (16.f * 16.f) *
                             (40.f / 64.f) / (1.f + dot(root-eye, root-eye) / 480.f), 1.f, 64.f);
        float width = max(1.f, .22f * float(group));
        growth = min(growth, saturate((demand - float(group)) / width));
        growth = smoothstep(0.f, .65f + .35f * Random01(seed + 111u), growth);
    }
    fade *= growth*growth*(3.f-2.f*growth);
    [branch] if (paint.a < .5f || fade <= 0.f)
        return false;
    float3 normal = cross(ac, ab);
    normal *= rsqrt(max(dot(normal, normal), 1e-10f));
    // The displaced terrain surface is not the flat triangle the corners
    // define: near-camera refinement adds centimetre relief whose slope
    // (TerrainDisplacement's gradient) the corner height alone cannot
    // express. Fold the interpolated gradient into the normal so the grass
    // card tilts and shades against the SAME surface the terrain mesh
    // renders, keeping its base on the ground through refinement instead of
    // letting the rising terrain swallow it.
    if (refined)
    {
        float2 dispSlope = dispSlopeA * (1.f - uv.x - uv.y) + dispSlopeB * uv.x + dispSlopeC * uv.y;
        normal = normalize(normal - float3(dispSlope.x, 0.f, dispSlope.y));
    }
    float heath = saturate(paint.r);
    float marsh = saturate(paint.b);
    float meadow = saturate(1.0f - heath - marsh);
    bool descent = pcT.reliefSettings.y != 0;
    float ceiling = layer.shape.w;
    float cover = smoothstep(0.70f, 0.92f, normal.y)
                * smoothstep(0.04f, 0.45f, root.y - pcT.waterLevel)
                * (1.0f - smoothstep(ceiling-290.f, ceiling, root.y));
    // Bare streaks break up dry heath. Keep the tuft fixed to the world
    // as the camera moves. Motion reconstruction tracks the root. The
    // sub-blade wind sway shares the terrain motion vector.
    float variation = sin(dot(root.xz, float2(0.51f, 0.37f)))
                    * sin(dot(root.xz, float2(-1.41f, 0.9f)));
    cover *= saturate(0.91f - 0.25f * heath + 0.22f * variation);
    if (descent)
    {
        // Share broad, wind-combed patches with the ground material. Keep
        // individual blades of the same clump close in colour and height.
        variation = MeadowGrowth(root.xz);
        cover = (1.f-smoothstep(ceiling-250.f,ceiling,root.y)) * smoothstep(.60f,.89f,normal.y)
              * smoothstep(.04f,.6f,root.y - pcT.waterLevel) * (.72f + .28f * variation);
    }
    if (folded)
    {
        // The extra record replaces the rigid mesh vertex array. The
        // coverage bands are stable in world space across all depth passes.
        float2 patch = vk::RawBufferLoad<float2>(pcT.surfaceAddress + 64u);
        cover = smoothstep(patch.y,patch.y+75.f,root.y) * (1.f-smoothstep(ceiling-120.f,ceiling,root.y))
              * smoothstep(.72f,.96f,normal.y) * smoothstep(.15f,.45f,root.y-pcT.waterLevel);
        float drift = TerrainGrain(root.xz,0.f,.67f,float2(.8f,.6f)).x;
        cover *= lerp(1.f,smoothstep(-.05f,.24f,drift+.67f*variation),patch.x);
    }
    if (custom)
        cover = smoothstep(.52f,.82f,normal.y) * smoothstep(.01f,.3f,root.y-pcT.waterLevel)
              * (1.f-smoothstep(ceiling-10.f,ceiling,root.y));
    cover *= SurfaceWeight(layer, paint, root);
    float siteCover = cover;
    float tidalGrass = 0.f;
    // Keep vegetation out of the gravel shelf and the submerged riverbed.
    // Custom rock scatter can cross the waterline.
    [branch] if (!custom && pcT.riverHeightSlot != 0xffffffffu)
    {
        float2 riverUV = (root.xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
        float clearance = RiverClearance(riverUV, root.y);
        // Where the watercourse meets the ocean, wind lays the dry
        // seed heads into short runners. Reuse this site's ribbon level.
        if (descent && cards)
            tidalGrass = 1.f-smoothstep(1.05f,1.9f,abs((root.y-pcT.waterLevel)-clearance));
        cover *= smoothstep(.8f, 3.8f, clearance + .75f * variation) * (1.f - RapidShelf(riverUV, clearance));
    }
    if (custom && pcT.firstVisible != 0xffffffffu)
    {
        float seam = TerrainGrain(root.xz,0.f,3.8f,float2(.8f,.6f)).x;
        float exposed = smoothstep(.34f,.78f,heath) * smoothstep(2.f,6.f,root.y-pcT.waterLevel);
        cover *= smoothstep(-.19f+.28f*exposed,.32f+.07f*exposed,seam-.36f*variation);
    }
    float deposit = 0.f;
    float rapid = 0.f;
    float damp = 0.f;
    [branch] if (custom && layer.shape.z > 0.f)
    {
        float2 riverUV = (root.xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
        float above = RiverClearance(riverUV, root.y);
        deposit = smoothstep(-.12f, .15f, above) * (1.f - smoothstep(.7f, 3.2f, above));
        // The small chips on fast water sit on the actual displaced
        // triangle. Carry the deposit up the splash zone and thin it
        // between bars. Flat lakes keep the original narrow band.
        rapid = RapidShelf(riverUV, above);
        float wash = smoothstep(-.32f,.11f,above) * (1.f-smoothstep(2.f,6.f,above));
        deposit = lerp(deposit, wash, rapid);
        damp = 1.f - smoothstep(.08f,1.4f+2.6f*rapid,above+.18f*variation);
        cover = max(cover, .27f*siteCover*rapid*deposit);
        cover *= 1.f + layer.shape.z * deposit * (1.f+2.8f*rapid);
    }
    float strand = 0.f;
    float ridge = 0.f;
    float3 tideBands = 0.f;
    float shore = root.y - pcT.waterLevel;
    float sandLag = 0.f;
    [branch] if (custom && shoreBoost > 0.f && shore > .12f && shore < 158.f &&
                 siteCover > 0.f && heath > .4f && normal.y > .80f)
    {
        float2 riverUV = (root.xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
        if (RiverClearance(riverUV,root.y) >= 10.f)
        {
            float3 bars = TerrainGrain(root.xz,0.f,7.1f,float2(.96f,-.28f));
            float3 pockets = TerrainGrain(root.xz,0.f,2.3f,float2(.28f,.96f));
            float drift = TerrainGrain(root.xz,0.f,.61f,float2(.6f,-.8f)).x;
            float beach = smoothstep(.40f,.72f,heath) * smoothstep(.80f,.94f,normal.y);
            if (shore < 4.4f)
            {
                float broad = TerrainGrain(root.xz,0.f,26.f,float2(.8f,.6f)).x;
                float grain = broad + bars.x + pockets.x + drift;
                float2 tidal = TidalBars(shore, broad, bars.x, pockets.x, grain);
                // Displaced sand can lift a projected pebble a few
                // centimetres above the parent contour. Keep these
                // pockets full but leave long gaps between ridges.
                ridge = shore-ShingleLevel(broad, bars.x)-.14f*pockets.x;
                tideBands = float3(bars.x, pockets.x, drift);
                if (projected)
                    tidal.x = max(tidal.x,1.f-smoothstep(.071f,.17f,abs(ridge)));
                strand = beach * smoothstep(.12f,.33f,shore) * (1.f-smoothstep(3.f,4.4f,shore)) * tidal.x;
                damp = 1.f-smoothstep(-.54f,.53f, shore-ShingleLevel(broad, bars.x)+.087f*grain);
                deposit = strand;
                cover = max(cover, siteCover * strand * (1.f + shoreBoost));
            }
            // Wind strips the fine layer between clumps, leaving small
            // pebbles in the hollows. Use the existing beach scatter sites.
            float hollow = 1.f-DuneHummock(bars,pockets).x;
            float chips = smoothstep(.08f,.52f, drift + .43f*hollow - .29f*variation);
            sandLag = beach * smoothstep(4.f,10.f,shore) * (1.f-smoothstep(95.f,158.f,shore))
                    * (1.f-smoothstep(.04f,.25f,paint.g));
            cover = max(cover, siteCover * sandLag * (1.f+.59f*shoreBoost*chips*chips));
        }
    }
    bool mixed = cards && (pcT.grass.Get().plantGrid & 65535u) == 4u;
    if (mixed)
    {
        // Dry coastal tufts give way to hillside grass above the dunes.
        // Leave the actual ecotope and the moisture channel untouched.
        heath *= lerp(.24f, 1.f, CoastalSandWeight(shore));
        meadow = saturate(1.f - heath - marsh);
    }
    float dune = mixed ? smoothstep(.32f,.68f,heath) * (1.f-smoothstep(.04f,.25f,paint.g)) : 0.f;
    tidalGrass *= dune * smoothstep(.41f,.59f,heath) * smoothstep(1.65f,2.60f,shore)
                * (1.f-smoothstep(5.f,8.f,shore));
    if (mixed && pcT.bankSlots != 0xffffffffu)
        cover *= smoothstep(1.05f, 3.6f, root.y - pcT.waterLevel + .72f * variation);
    float stand = 0.f;
    float shade = 0.f;
    float pasture = 0.f;
    float crownSize = 0.f;
    float drift = 0.f;
    float hillside = 0.f;
    float fescue = 0.f;
    float dryRim = 0.f;
    float glade = 0.f;
    float basalCover = 0.f;
    float sward = 0.f;
    float raised = 0.f;
    if (cards)
    {
        // Leave irregular openings for moss, stone, litter and footprints.
        float tuft = TerrainGrain(root.xz,0.f,2.1f,float2(.8f,.6f)).x;
        float patch = smoothstep(-.24f,.28f,variation+.84f*tuft+.04f);
        if (mixed)
        {
            // Fern colonies respond to shade independently of pasture growth.
            stand = TerrainGrain(root.xz,0.f,4.7f,float2(.28f,.96f)).x;
            // Copper-crown tint contributes to the resolved heath channel.
            // A shaded patch can still support ferns. Exclude the dry
            // strand, exposed clearings and the salt-spray band.
            shade = smoothstep(.10f,.48f,paint.g) * (1.f-smoothstep(.38f,.46f,heath))
                  * smoothstep(25.f, 82.f, root.y - pcT.waterLevel);
            patch = lerp(patch, .09f+.73f*smoothstep(-.24f,.21f,stand+.72f*tuft), shade);
            // Break the uniform spacing of seed heads on open pasture.
            // Short outer leaves surround the tall centres. World-space
            // growth remains independent of the camera and batch count.
            pasture = (1.f-smoothstep(.09f,.38f,paint.g)) * smoothstep(.31f,.60f,meadow)
                    * smoothstep(3.f,8.f,root.y-pcT.waterLevel) * smoothstep(.89f,.98f,normal.y);
            raised = MeadowHummock(root.xz).x;
            crownSize = smoothstep(.44f,.98f,raised + .47f*tuft + .32f*stand);
            float colony = smoothstep(-.12f,.29f,.51f*variation+.89f*tuft+.38f*stand+.25f*(raised-.5f));
            patch = lerp(patch, colony*(.078f+.397f*crownSize), pasture);
            // Below the tree line the same dry paint can describe a
            // sheltered meadow. Keep the existing root budget, but group
            // short bunchgrass on the upper surface of the turf cushions.
            if (descent)
            {
                fescue = DuneBed(paint.rgb) * (1.f-CoastalSandWeight(shore))
                       * smoothstep(.82f,.95f,normal.y);
                float tussock = smoothstep(-.26f,.13f,.64f*tuft+.53f*stand
                                             +.41f*variation+.32f*(raised-.5f));
                patch = lerp(patch, .12f + (1.42f + .72f*crownSize)*tussock, fescue);
                // Open dry uplands only. The broad stand saturates under
                // favourable growth. Cut breaks into it at hummock scale.
                dryRim = fescue * smoothstep(.40f,.55f,paint.r)
                       * (1.f-smoothstep(.04f,.10f,paint.g))
                       * (1.f-smoothstep(.15f,.23f,marsh));
            }
            // Sparse open meadow has bare hollows between dense, mature
            // crowns. Reuse the same sites and keep the hollows open.
            if (descent)
            {
                float margin = max(heath, max(4.f*marsh, 3.2f*paint.g));
                glade = pasture * colony * crownSize * (1.f-smoothstep(.22f,.32f,margin))
                      * (1.f-smoothstep(-.38f,-.27f,variation));

                // Short grass survives between flowering colonies in a
                // sheltered clearing. Use the existing raised root field
                // and leave the low pockets open for stones and litter.
                float shelteredBed = pasture * smoothstep(.008f,.04f,paint.g)
                                   * (1.f-smoothstep(.09f,.18f,paint.g))
                                   * (1.f-smoothstep(.26f,.40f,paint.r))
                                   * (1.f-smoothstep(.05f,.18f,marsh))
                                   * smoothstep(42.f,95.f,shore) * (1.f-smoothstep(840.f,1010.f,root.y));
                float hummock = smoothstep(.16f,.88f,raised+.44f*tuft+.28f*stand);
                // Occupy more rejected sites on the raised shoulders.
                // Keep the flowering stands, hollows and rock seams clear.
                basalCover = cover*shelteredBed*hummock*(.72f-.34f*colony);
                // The meadow pocket control also fills the shoulders of
                // large colonies with short fans. Only use rejected sites,
                // never move a flowering stem or open another draw. The
                // base cover already excludes cliffs, snow and riverbeds.
                float turf = smoothstep(.34f,.65f,meadow) * (1.f-smoothstep(.15f,.36f,paint.g))
                           * (1.f-smoothstep(.20f,.43f,marsh)) * smoothstep(.76f,.94f,normal.y)
                           * smoothstep(7.f,22.f,shore);
                float shoulders = smoothstep(-.28f,.22f,.58f*variation + .76f*tuft + .32f*stand);
                float undergrowth = turf * shoulders * (.18f+.53f*hummock);
                basalCover = max(basalCover,cover*pockets*undergrowth);
                // In damp pasture the crowns join up. Retain the tall
                // colonies and fill between them from the same root pool.
                // cover still enforces slope, elevation and bank clearance.
                sward = pockets * DampMeadowWeight(paint.rgb, normal.y, shore);
                patch = max(patch, sward * (.11f + .11f*shoulders + .12f*hummock));
                float carpet = sward * (.31f + .17f*shoulders + .11f*hummock);
                basalCover = max(basalCover, cover*carpet);
            }
            // Short pale tussocks between exposed shelves. Broad patches
            // of dry ground separate the stands on these open hillsides.
            if (pcT.bankSlots != 0xffffffffu)
            {
                hillside = smoothstep(.54f,.68f,normal.y) * (1.f-smoothstep(.805f,.93f,normal.y))
                         * (1.f-smoothstep(.18f,.34f,paint.g)) * smoothstep(.58f,.72f,meadow)
                         * smoothstep(48.f,172.f,root.y-pcT.waterLevel)
                         * (1.f-smoothstep(730.f,980.f,root.y));
                float tufts = smoothstep(-.06f,.28f,.92f*tuft+1.05f*stand+.27f*variation);
                // The slope test above leaves only a fraction of the
                // original cover. Concentrate it inside the lee pockets.
                patch = lerp(patch, .08f + 1.68f*tufts, hillside);
            }
            // Sparse pockets of marram share a root patch across both cards.
            [branch] if (dune > 0.f)
            {
                float3 bars = TerrainGrain(root.xz,0.f,7.1f,float2(.96f,-.28f));
                float3 pockets = TerrainGrain(root.xz,0.f,2.3f,float2(.28f,.96f));
                drift = DuneHummock(bars,pockets).x;
                // Runners colonise the raised humps on the upper beach.
                // Keep the salt scour below the first storm berm bare.
                float clump = smoothstep(.25f,.76f,drift+.61f*tuft+.45f*stand);
                float standCover = smoothstep(-.21f,.31f,variation+.62f*tuft+.31f*drift);
                float land = smoothstep(2.f,5.4f,root.y-pcT.waterLevel);
                patch = lerp(patch, 4.93f*clump*standCover*land, dune);
                // Open the gaps on the scoured side of each crown.
                // Keep the accepted roots fixed across the LOD fade.
                float lee = smoothstep(-.28f,.27f,stand+.64f*bars.x-.36f*tuft);
                patch *= 1.f-tidalGrass*(.57f-.40f*lee);
            }
        }
        cover *= patch;
    }
    float vergeHeight = 1.f;
    float wornGrass = 0.f;
    float roadChip = 0.f;
    float roadDeposit = custom ? 2.f * frac(layer.channels.w) : 0.f;
    uint roadAtlas = pcT.grass.Get().plantGrid >> 16u;
    [branch] if (roadAtlas != 65535u && (cover > 0.f || basalCover > 0.f || (custom && (roadDeposit + pockets) * siteCover > 0.f)))
    {
        float2 roadUV = (root.xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
        float2 road = TerrainRoad(roadAtlas, roadUV);
        float offRoad = smoothstep(.75f, .91f, road.x);
        pockets *= offRoad;
        sward *= offRoad;
        glade *= offRoad;
        basalCover *= offRoad;
        dryRim *= offRoad;
        [branch] if (road.x < .72f)
        {
            float patch = TerrainGrain(root.xz,0.f,.84f,float2(.6f,-.8f)).x;
            float median = road.y*(1.f-smoothstep(.056f,.124f,road.x+.033f*patch));
            float shoulder = smoothstep(.32f,.51f,road.x+.077f*patch);
            cover *= custom ? .13f+.87f*shoulder :
                     saturate(shoulder+median*smoothstep(-.35f,.2f,patch+.14f));
            if (roadDeposit > 0.f)
            {
                // Swept gravel gathers on the outside of each wheel rut.
                // Recover candidates rejected by the rock seam mask, up to
                // the site's original density. Never add another stratum.
                float lateral = road.x + .066f*patch;
                roadChip = roadDeposit * smoothstep(.055f,.235f,lateral)
                         * (1.f-smoothstep(.35f,.58f,lateral)) * road.y;
                cover = max(cover, siteCover * roadChip);
            }
            vergeHeight = 1.f-.61f*median;
            // Keep the low, trampled strip short even where the road
            // crosses a dune. Fade back into the local species outside it.
            wornGrass = 1.f - smoothstep(.34f,.68f,road.x+.08f*patch);
            dune *= 1.f - wornGrass;
        }
    }
    cover *= 1.f + 2.f*glade;
    cover *= lerp(1.f, .40f+.74f*crownSize, dryRim);
    float sites = folded ? 32.f : (cards ? 64.f/6.f : 64.f);
    float ticket = float(lane) + Random01(seed + 4u);
    bool sheltered = ticket >= sites * cover;
    // Reuse rejected sites without changing the existing plant, its
    // variant or its root. The accepted seed is stable through the LOD fade.
    bool lowFan = sheltered && ticket < sites * basalCover;
    [branch] if (sheltered && !lowFan)
    {
        // Only recover unused fine-gravel sites. Never change accepted
        // roots or depend on extra lanes budgeted near river mouths.
        if (!custom || pockets <= 0.f || lane >= 2u || siteCover <= 0.f)
            return false;
        float grass = smoothstep(.47f,.72f,meadow) * (1.f-smoothstep(.06f,.18f,marsh))
                    * (1.f-smoothstep(.12f,.37f,paint.g)) * smoothstep(.85f,.96f,normal.y)
                    * smoothstep(160.f,230.f,shore) * (1.f-smoothstep(780.f,935.f,root.y));
        if (grass <= 0.f)
            return false;
        // The small band of MeadowHummock describes the root mat. Fill
        // only shallow hollows between cushions and away from the bank.
        float mat = TerrainGrain(root.xz,0.f,1.31f,float2(.96f,-.28f)).x;
        float pocket = smoothstep(.17f,.35f,-mat-.39f*variation);
        float limit = sites * siteCover * 2.1f * grass * pockets * pocket;
        if (ticket >= limit)
            return false;
        float2 bankUV = (root.xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
        if (ticket >= limit * smoothstep(6.f,10.f,RiverClearance(bankUV,root.y)))
            return false;
    }

    // Two UNORM8 weights fit in unused flag bytes. Keep the task payload
    // fixed and evaluate the distance response once per root.
    float wide = sward * smoothstep(20.f,115.f,eyeDistance);
    site.flags = (mixed ? SiteMixed : 0u) | (sheltered ? SiteSheltered : 0u)
               | (lowFan ? SiteLowFan : 0u) | (uint(255.f*sward+.5f) << 8u)
               | (uint(255.f*wide+.5f) << 16u);
    site.lane = lane;
    site.seed = seed;
    site.root = root;
    site.normal = normal;
    site.paint = paint;
    site.fade = fade;
    site.variation = variation;
    site.heath = heath;
    site.marsh = marsh;
    site.meadow = meadow;
    site.tidalGrass = tidalGrass;
    site.dune = dune;
    site.stand = stand;
    site.shade = shade;
    site.pasture = pasture;
    site.crownSize = crownSize;
    site.drift = drift;
    site.hillside = hillside;
    site.fescue = fescue;
    site.dryRim = dryRim;
    site.glade = glade;
    site.raised = raised;
    site.vergeHeight = vergeHeight;
    site.wornGrass = wornGrass;
    site.deposit = deposit;
    site.rapid = rapid;
    site.damp = damp;
    site.strand = strand;
    site.ridge = ridge;
    site.sandLag = sandLag;
    site.roadChip = roadChip;
    site.tideBands = tideBands;
    return true;
}

VSOut GrassVertex(uint vertex, SurfaceLayer layer, GrassSite site)
{
    bool descent = pcT.reliefSettings.y != 0;
    bool folded = layer.tint.w < 0.f;
    bool custom = layer.tint.w > 0.f;
    bool cards = layer.tint.w == 0.f && pcT.firstVisible != 0xffffffffu;
    float pockets = float(uint(layer.channels.w) >> 11u) / 15.f;
    bool mixed = (site.flags & SiteMixed) != 0u;
    bool sheltered = (site.flags & SiteSheltered) != 0u;
    bool lowFan = (site.flags & SiteLowFan) != 0u;
    float sward = float((site.flags >> 8u) & 255u) / 255.f;
    VSOut o = (VSOut)0;
    o.crownArea.x = site.fade;
    uint seed = site.seed;
    float3 root = site.root;
    float3 normal = site.normal;
    float4 paint = site.paint;
    float variation = site.variation;
    float heath = site.heath;
    float marsh = site.marsh;
    float meadow = site.meadow;
    float tidalGrass = site.tidalGrass;
    float dune = site.dune;
    float stand = site.stand;
    float pasture = site.pasture;
    float crownSize = site.crownSize;
    float drift = site.drift;
    float hillside = site.hillside;
    float fescue = site.fescue;
    float dryRim = site.dryRim;
    float wornGrass = site.wornGrass;
    float deposit = site.deposit;
    float damp = site.damp;
    float strand = site.strand;
    float ridge = site.ridge;
    float3 tideBands = site.tideBands;

    // Values below 1.5 still select cutouts. Carry the site's canopy
    // fraction to the same diffuse transmission model used for the soil.
    float crown = .4f * saturate(paint.g);
    [branch] if (folded)
    {
        // Four triangles meet at a shared central rib. Rest the rib on
        // the displaced triangle and curl the two edges independently.
        uint halfId = vertex / 6u;
        uint cornerId = vertex % 6u;
        bool rim = cornerId == 1u || cornerId == 4u || cornerId == 5u;
        bool end = cornerId == 2u || cornerId == 3u || cornerId == 5u;
        float side = halfId == 0u ? -1.f : 1.f;
        float s,c;
        sincos(6.2831853f*Random01(seed+2u),s,c);
        float3 across = normalize(cross(normal,float3(s,0,c)));
        float3 along = cross(across,normal);
        float span = layer.shape.x * lerp(.59f,1.19f,Random01(seed+12u));
        float bend = layer.shape.z * lerp(.31f,1.14f,Random01(seed+32u+halfId));
        float longitudinal = end ? .5f : -.5f;
        float cant = .034f*(Random01(seed+16u)-.5f);
        float rise = .019f + longitudinal*cant + (rim ? bend : 0.f);
        float width = .5f * layer.shape.y;
        float3 local = span*(along*longitudinal + across*(rim ? side*width : 0.f) + normal*rise);
        float3 n = normal - along*cant - across*(side*bend/width);
        o.normal = normalize(n);
        o.worldPos = root+local;
        o.pos = TerrainClipPosition(root,local);
        float2 sheet = float2(seed & 1u,(seed >> 1u) & 1u);
        float2 uvLeaf = float2(.5f+(rim ? .5f*side : 0.f),end ? 1.f : 0.f);
        o.reliefSlope = (sheet+lerp(.008f,.992f,uvLeaf))*.5f;
        float hue = Random01(seed+26u);
        float3 tint = lerp(float3(.51f,.28f,.22f),float3(1.48f,1.23f,.72f),hue);
        float3 color = layer.tint.rgb * lerp(1.f.xxx,tint,-layer.tint.w-1.f);
        o.color = float4(color*(rim ? 1.f : .76f),1.f+crown);
        return o;
    }
    [branch] if (custom)
    {
        uint64_t base = pcT.surfaceAddress + 64u + 32u * vertex;
        float3 v = vk::RawBufferLoad<float4>(base).xyz;
        float3 n = vk::RawBufferLoad<float4>(base+16u).xyz;
        float s, c;
        sincos(6.2831853f * Random01(seed+2u),s,c);
        float3 u = normalize(cross(normal,float3(0,0,1)));
        float3 f = cross(u,normal);
        float3 axisX = u*c + f*s;
        float3 axisZ = f*c - u*s;
        // A rigid site keeps one stable shape across LODs, camera cuts
        // and passes. Compress two axes, shear the crown and bury part
        // of the base. Apply the inverse transpose to the shared normals.
        float amount = saturate(layer.tint.w - 1.f);
        if (amount > 0.f)
        {
            float2 stretch = 1.f - amount*float2(.45f*Random01(seed+102u), .33f*Random01(seed+103u));
            float shear = amount*(Random01(seed+104u)-.5f)*.85f;
            v.zy *= stretch;
            n.zy /= stretch;
            v.z += shear*v.y;
            n.y -= shear*n.z;
            v.y -= .082f*amount*Random01(seed+105u);
        }
        v.xz *= layer.shape.y;
        n.xz /= layer.shape.y;
        float scale = layer.shape.x * lerp(.75f,1.25f,Random01(seed+3u));
        scale *= (1.f-.34f*site.roadChip) * (1.f-.24f*site.rapid*deposit);
        // The large stones stand separately. These small sorted chips
        // anchor directly on the displaced triangles, including footprints.
        float pebble = Random01(seed+61u);
        float sortedSize = .143f + .204f*pebble*pebble + .088f*smoothstep(.93f,.99f,pebble);
        sortedSize *= lerp(.82f,1.14f,smoothstep(.16f,.86f,strand));
        scale *= lerp(1.f, sortedSize, saturate(10.f*strand));
        scale *= lerp(1.f,.09f+.31f*pebble*pebble,site.sandLag);
        float mineralSeed = Random01(seed+108u);
        float3 grainTint = lerp(float3(.56f,.76f,1.f),float3(1.76f,1.54f,1.13f),mineralSeed);
        float3 stone = lerp(1.f.xxx, grainTint, strand);
        if (sheltered)
        {
            // Small rounded chips in the turf. Preserve the buried base
            // and mute the warm terrain scan towards weathered granite.
            scale *= lerp(.75f,1.05f,pebble);
            stone = lerp(float3(.45f,.56f,.67f),float3(.88f,.95f,1.03f),mineralSeed);
        }
        [branch] if (strand > 0.f && abs(ridge) < .115f)
        {
            // Only the upper run-up contour collects a bank. The 61 cm
            // drift breaks its crown over broader hollows. Fill gaps
            // with the smaller grades, keeping the large outliers sparse.
            float crest = strand * (1.f-smoothstep(.022f,.115f,abs(ridge)));
            float pile = crest * smoothstep(-.41f,.29f,dot(tideBands,float3(.33f,-.76f,.84f)));
            scale *= 1.f + (.16f*crest+.30f*pile)*(1.f-pebble*pebble);
            // Thicken through the buried base. Inverse transpose keeps
            // the exposed faces consistent with the taller profile.
            float thickness = 1.f + .53f*pile*(1.f-.54f*pebble*pebble);
            v.y *= thickness;
            n.y /= thickness;
            // Keep the seaward stones wet. Counter the warm rock scan
            // on basalt and expose iron in patches on the drained side.
            float drain = smoothstep(-.09f,.09f,ridge+.062f*tideBands.y-.047f*tideBands.z);
            damp = lerp(damp, 1.f-drain, .7f*crest);
            float iron = .42f*tideBands.y-.28f*tideBands.z+.12f*(1.f-damp);
            float oxide = smoothstep(.52f,.79f,.68f*mineralSeed+iron);
            float3 basalt = float3(.99f,1.34f,1.71f)*(.78f+.48f*mineralSeed);
            stone = lerp(stone, lerp(basalt, float3(1.62f,1.23f,.84f), oxide), crest);
        }
        float3 local = scale*(axisX*v.x+normal*v.y+axisZ*v.z);
        o.worldPos = root + local;
        o.normal = normalize(axisX*n.x+normal*n.y+axisZ*n.z);
        // Alpha marks a solid mesh in the shared cutout fragment path.
        // Reuse the cutout UV lane for wetness and mineral tint on
        // opaque chips. The material and depth passes get identical data.
        o.reliefSlope = float2(damp, deposit * Random01(seed+39u));
        float shadeRock = lerp(1.f, .98f + .98f*Random01(seed+52u), deposit);
        // Weathered upper faces catch the same pale mineral tones as
        // the embedded ground gravel. Preserve the dark wet river bed.
        float dryRock = meadow * (1.f - damp) * smoothstep(4.f, 9.f, root.y-pcT.waterLevel)
                      * (1.f-smoothstep(.06f,.35f,paint.g)) * (1.f-smoothstep(730.f,980.f,root.y));
        float crownTint = smoothstep(-.04f,.22f,v.y+.09f*n.y);
        float3 mineral = lerp(float3(.88f,.95f,.71f),float3(2.06f,2.24f,1.98f),crownTint);
        o.color = float4(layer.tint.rgb * shadeRock * lerp(1.f.xxx, mineral, dryRock),2.f+crown);
        o.color.rgb *= lerp(1.f.xxx, float3(.51f,.43f,.36f), site.roadChip);
        o.color.rgb *= lerp(1.f.xxx, float3(.44f,.56f,.67f), site.rapid*deposit);
        o.color.rgb *= stone;
        float dust = lerp(1.76f,5.57f,Random01(seed+47u));
        o.color.rgb *= lerp(1.f.xxx, dust*float3(1.f,1.04f,1.17f)*(.71f+.43f*crownTint), site.sandLag);
        o.pos = TerrainClipPosition(root, local);
        return o;
    }
    uint blade = vertex / (cards ? 6u : 3u);
    uint corner = vertex % 3u;
    uint k = seed + 13u * blade;
    float azimuth = Random01(seed + 2u) * 6.2831853f + blade * (cards ? 1.57079633f : 2.399963f);
    float2 lateral = float2(cos(azimuth), sin(azimuth));
    float2 tangent = float2(-lateral.y, lateral.x);
    float3 defaultTint = meadow * float3(0.24f, 0.48f, 0.061f)
                       + heath * float3(0.69f, 0.315f, 0.064f)
                       + marsh * float3(0.053f, 0.285f, 0.121f);
    float4 grass = WorldPaletteSample(pcT.frameUniforms, PALETTE_GRASS, PaletteWeights(paint.rb),
        float4(defaultTint,0.36f * meadow + 0.245f * heath + 0.57f * marsh));
    float height = grass.a * (0.56f + 0.83f * Random01(k + 3u) + 0.17f * variation);
    if (descent)
        height = grass.a * (.86f + .34f * Random01(k + 3u) + .38f * variation);
    // The distance fade no longer scales geometry: blades keep their full
    // size and the fragment shaders dither them out via o.crownArea.x.
    float width = (0.012f + 0.011f * Random01(k + 7u));
    if (descent)
        width = height * .075f;
    height *= layer.shape.x * site.vergeHeight;
    width *= layer.shape.x * layer.shape.y;
    float2 lean = lateral * (0.16f + 0.49f * Random01(k + 8u)) + float2(0.13f, -0.035f);
    uint cardCorner = vertex % 6u;
    bool right = cardCorner == 1u || cardCorner == 4u || cardCorner == 5u;
    bool top = cardCorner == 2u || cardCorner == 3u || cardCorner == 5u;
    bool tip = cards ? top : corner == 2;
    uint group = 0u;
    float ripe = 0.f;
    float bluff = HeadlandSlope(paint.rgb, root.y - pcT.waterLevel, normal.y);
    if (mixed && !lowFan)
    {
        // Keep the species stable across both cards, patch LODs and
        // draw passes. Never grow ferns or sedges on the dry sand channel.
        float choice = Random01(seed + 47u);
        float fern = site.shade * saturate(.82f + stand);
        if (wornGrass > Random01(seed + 97u))
            group = 0u;
        else if (heath > DryVergeThreshold || bluff > Random01(seed + 83u))
            group = 2u;
        else if (choice < fern)
        {
            // The canopy palette dilutes wetland blue on the lower forest
            // floor. Share a fraction of fern sites with sedges in flat,
            // damp openings. Retain the open-marsh rule below and keep
            // both crossed cards on the same species.
            float fen = smoothstep(.085f, .18f, marsh) * smoothstep(.95f, .985f, normal.y)
                      * (1.f - smoothstep(.22f, .35f, heath))
                      * (1.f - smoothstep(.52f, .68f, paint.g));
            group = choice < .32f * fern * fen ? 3u : 1u;
        }
        else if (heath < .18f && marsh > .25f && normal.y > .953f &&
                 choice < smoothstep(.25f,.76f,marsh))
            group = 3u;
        // The dry upland has its own short sward. Keep upright marram
        // amongst the verge plants on the lower slopes and coast.
        else if (marsh < .25f && choice < saturate(.15f - stand + heath * .55f)
                                             * (1.f-.73f*pasture) * (1.f-fescue))
            group = 2u;
    }
    // The site hash is already avalanched. Separate bytes control
    // colour, flowering and tilt on both faces without rehashing.
    dryRim = group == 0u && !lowFan ? dryRim : 0.f;
    float ripeness = .39f*site.raised+.61f*float((seed >> 8u) & 255u)/255.f;
    uint variant = mixed ? seed + 3u * blade : seed;
    if (cards)
    {
        height *= .48f * (.65f + .5f * Random01(seed+31u));
        // Broader fronds spring out from a common crown. The verge plants
        // and reed clumps are narrower and grow towards the sky.
        height *= group == 1u ? lerp(.68f, 1.31f, Random01(seed+78u)) : (group == 3u ? 1.64f : 1.f);
        // The dry panicles stand above the short meadow grass. Limit
        // their reach to the padded cell used in AppendGrass.
        float marram = height * lerp(2.54f, 5.79f, drift * (.54f+.46f*Random01(seed+64u)));
        height = lerp(height, min(marram,.78f), dune);
        height *= lerp(1.f,.64f+1.01f*crownSize,pasture);
        hillside *= 1.f - wornGrass;
        height = lerp(height, min(height*1.72f,.55f), hillside);
        // Taller panicles over a short tuft. The two planes meet under
        // the leafy skirt and share the same patch of flowering stems.
        // Cell 2 is the pale flower in the four-family meadow atlas.
        if (mixed && group == 0u && !lowFan)
        {
            float bloom = smoothstep(.01f,.31f,stand) * pasture;
            float panicles = lerp(.23f + .38f*crownSize + .29f*hillside, .035f + .11f*crownSize, fescue);
            // The first eleven roots are the original stand. In dense
            // patches favour leafy infill above that prefix so increasing
            // the site budget does not turn every meadow into tall straw.
            float infill = smoothstep(10.f,24.f,float(site.lane))*pasture*pockets;
            panicles *= 1.f-.78f*infill;
            bool seedHead = Random01(seed + 89u) < panicles*(1.f-wornGrass);
            // Match both faces of the same plant. A tall reed crossing
            // a low flower reads as a single paper edge from the side.
            bool flowering = !seedHead && Random01(seed + 93u) < .32f*bloom*(1.f-wornGrass)*(1.f-.86f*fescue);
            ripe = seedHead ? smoothstep(.5f,.9f,site.glade) : 0.f;
            variant = seedHead ? ((seed + blade) & 1u)*3u : flowering ? 2u : 1u;
            height *= seedHead ? (blade == 0u ? .94f : .76f) : flowering ? .56f : .74f;
            // Keep the basal fan legible against exposed soil. The stems
            // retain the same anchors and fade as the normal meadow cards.
            height = lerp(height, min(height * (seedHead ? 1.f : 1.54f),
                                      (seedHead ? .39f : .25f)), fescue);
        }
        width = height * layer.shape.y * (group == 1u ? 1.28f : group == 3u ? .56f : .90f);
        // Preserve the scanned stem proportions. The short cell already
        // contains a fan of blades. Widening it again makes a flat spray
        // even at player height. Grow the stems without growing the quad
        // area or selecting different atlas cells.
        if (lowFan)
        {
            // A short, narrow fan with the two sets of tips opening
            // in slightly different directions around the buried crown.
            variant = 1u;
            height = grass.a * layer.shape.x
                   * (.132f+.074f*Random01(k+3u)+.038f*site.raised);
            height *= 1.f + .43f*sward;
            width = height * layer.shape.y * (.64f+.25f*Random01(k+8u));
            lean += tangent * (.83f*(Random01(k+9u)-.5f));
        }
        else if (mixed && group == 0u)
        {
            float lift = variant == 1u ? .17f : (variant == 2u ? .03f : .24f);
            float stretch = 1.f + pasture*lift;
            width *= (1.f + pasture*(variant == 1u ? .19f : .15f)) / stretch;
            height *= stretch;
            // Keep the basal leaves low. Only the ripe seed stems stretch
            // and bend further, with no change to the buried pivot or width.
            height += ripe * min(.18f*height,max(0.f,.96f-height));
            // Spread the basal blades of each upland tussock across the
            // ground. Vary the two existing fans at a common planted point.
            float fan = variant == 1u ? fescue : 0.f;
            height *= 1.f - fan*(.23f-.13f*Random01(k+3u));
            width *= 1.f + fan*(.49f+.32f*Random01(k+8u)) + .13f*(fescue-fan);
            // Vary the two existing fans at a common planted point.
            float rim = variant == 1u ? dryRim : 0.f;
            height *= lerp(1.f,.58f+.35f*ripeness+.34f*Random01(k+3u),rim);
            width *= lerp(1.f,.77f+.37f*ripeness+.13f*Random01(k+8u),rim);
            bool spray = blade == 1u && float(seed >> 24u) < rim*(13.3f+28.f*ripeness);
            variant = spray ? 3u*(seed & 1u) : variant;
            height = spray ? min(1.32f*height,.40f) : height;
            width *= spray ? .83f : 1.f;
        }
        else
            width *= 1.f + pasture*.15f;
        width *= 1.f - .16f*hillside;
        // A surviving fan represents several crowns as the dense batches
        // dissolve. Keep the pivot, atlas choice and near proportions.
        if (mixed && group == 0u)
        {
            float wide = float((site.flags >> 16u) & 255u) / 255.f;
            width += min(width * .65f * wide, max(0.f,.85f-width));
            height += min(height * .14f * wide, max(0.f,.86f-height));
        }
        width = lerp(width, min(.64f, width*lerp(.96f,1.33f,Random01(seed+73u))), dune);
        if (group == 1u)
        {
            // Different inclinations break up parallel upright fronds.
            lean = lateral * lerp(-.52f,.52f,Random01(k+23u));
        }
        else
            lean *= .35f;
        float bend = lerp(.28f,.61f,Random01(seed+54u));
        float dry = group == 2u ? tidalGrass : 0.f;
        float cant = float((seed >> 16u) & 255u) * (.38f/255.f) - .19f;
        lean += dryRim * (cant*tangent + float2(.14f,-.044f)*ripeness);
        lean += float2(.52f,-.854f) * (dune*bend + dry*(.36f+.38f*bend));
        height *= 1.f-dry*(.28f-.13f*drift);
        width *= 1.f-dry*(.23f-.09f*drift);
    }
    // Increase the seed stems' response to a breeze while keeping the
    // same limit in storms. Both crossed cards share this deflection.
    float2 flow = asfloat(pcT.reliefSettings.zw) * (1.f + .75f*ripe);
    if (tip && any(flow != 0.f))
    {
        // Keep roots fixed and bound deflection in storms.
        lean += layer.shape.z * (flow * (.054f / (1.f + .055f * length(flow))) - float2(.13f,-.035f));
    }
    [branch] if (tip && pcT.windVolumes != 0)
    {
        float2 push = layer.shape.z * LocalWind(pcT.windVolumes, root, true).xz;
        float flatten = saturate(length(push));
        lean += push / max(1.f, length(push));
        height *= 1.f - .42f * flatten;
    }
    float2 offset = tip ? lean * height : tangent * (corner == 0 ? -width : width);
    offset += lateral * (descent ? .18f : .025f + .051f * Random01(k + 9u));
    float3 local = float3(offset.x, tip ? height : -0.045f, offset.y);
    float cardHeight = tip ? 1.f : 0.f;
    float beachTuft = 0.f;
    float3 bladeNormal = float3(lateral.x, 0, lateral.y) * (descent ? .24f : .52f);
    if (cards)
    {
        // The last verge cell is flowering, restricted to small patches
        // on open non-sandy pasture. Never select it in dry or shaded soil.
        if (group == 2u)
        {
            // A short tuft paired with a tall seed head disappears
            // edge-on. Choose one habit per root for both crossed cards.
            variant = dune > .68f && Random01(seed+42u)<.86f ? seed & 1u : seed & 3u;
            if (variant == 3u && (bluff > .1f || heath > .12f || paint.g > .1f ||
                                  stand > -.24f || Random01(seed+61u) > .25f))
                variant = GrassHash(seed) % 3u;
            if (variant < 2u)
                variant ^= blade & 1u;
        }
        uint2 family = uint2(variant & 1u, (variant >> 1u) & 1u);
        family += 2u * uint2(group & 1u, group >> 1u);
        bool flip = mixed && (k & 4u) != 0u;
        uint grid = mixed ? 4u : 2u;
        uint margins = pcT.grass.Get().plantMargins[family.x + grid * family.y];
        // Clip the two original triangles to conservative atlas bounds.
        // Parameterise the plane and texture by the same uncut coordinates
        // so width, slope, wind bend and the rooted pivot stay unchanged.
        float u = right != flip ? 1.f - float((margins >> 8u) & 255u) / 256.f
                                : float(margins & 255u) / 256.f;
        cardHeight = top ? 1.f - float(margins >> 16u) / 256.f : 0.f;
        float side = flip ? 1.f - 2.f*u : 2.f*u - 1.f;
        beachTuft = group == 2u && variant < 2u ? dune : 0.f;
        if (beachTuft > 0.f)
        {
            // Angle the second fan around the same buried crown. Shade
            // both halves as one rounded tussock, even on steep banks.
            float turn = (Random01(k+8u)-.5f)*.68f*float(blade)*beachTuft;
            tangent = normalize(tangent + turn*lateral);
            float3 outward = float3(tangent.x,0.f,tangent.y);
            outward -= normal*dot(normal,outward);
            bladeNormal = lerp(bladeNormal, outward*(.74f*side), beachTuft);
        }
        if (dryRim > 0.f)
        {
            // Light the two shoulders of the fan as a rounded tuft.
            float3 outward = float3(tangent.x,0.f,tangent.y);
            outward -= normal*dot(normal,outward);
            bladeNormal += dryRim * (.67f*side) * outward;
        }
        float2 across = tangent * width * side;
        if (mixed && group == 0u)
            across *= .78f;
        float2 h = across + lean * (height * cardHeight);
        float slope = dot(normal.xz, across) / max(.45f,normal.y);
        // The beach sheet includes fallen leaves just above its foot.
        // Sink only the base of these tufts into the selected triangle.
        // Account for wind bend on banks so the low leaves follow the bed.
        slope += beachTuft * dot(normal.xz,h-across) / max(.45f,normal.y);
        // Keep the crown inside the solid root pixels below the arch
        // of the loose straw, which would otherwise end in a straight cut.
        float buried = lerp(.065f, height*(.024f+.006f*Random01(k+8u)), beachTuft);
        // The photographed skirt lives in the bottom fifth of the card.
        // Leave its root inside the bed, including as the whole tuft fades.
        if (mixed && group == 0u)
            buried = lowFan ? .079f*height : lerp(buried, .068f*height, fescue);
        local = float3(h.x, lerp(-buried,height,cardHeight) - slope, h.y);
        float2 tex = float2(u, 1.f-cardHeight);
        o.reliefSlope = (float2(family) + lerp(.006f, .994f, tex)) / float(grid);
    }
    o.worldPos = root + local;
    o.pos = TerrainClipPosition(root, local);
    float3 tint = grass.rgb * layer.tint.rgb;
    // Scanned understory includes leaf colour. Only apply a light
    // palette tint so pigments survive the sRGB texture decode.
    if (mixed)
        tint = lerp(1.f, grass.rgb, group == 0u ? .13f : .28f) * layer.tint.rgb;
    float3 baseTint = tint;
    float rootLight = descent ? .47f : .31f;
    if (mixed && group == 0u)
    {
        // The scanned sprays already darken towards their roots. Keep a
        // single gentle contact gradient instead of multiplying two deep
        // shadows into the stem. Both cards share the colony pigment.
        float mature = smoothstep(-.32f,.34f,stand+.27f*variation);
        float3 stem = lerp(float3(.41f,.59f,.35f),float3(.75f,.74f,.52f),mature);
        tint *= lerp(.92f.xxx, stem, pasture);
        tint *= lerp(1.f.xxx, float3(.95f,.89f,1.22f), fescue);
        if (lowFan)
        {
            tint *= lerp(float3(1.56f,1.41f,1.77f),float3(2.42f,1.96f,2.27f),mature);
            tint *= lerp(1.f.xxx, float3(.46f,.72f,.55f), sward);
        }
        baseTint = tint;
        tint *= 1.f + ripe*float3(.56f,.31f,.07f);
        rootLight = lerp(rootLight, .87f, pasture);
        // Keep the sheltered crown dark. Only the exposed tips bleach.
        // Diffuse, transmission and shadowing remain in the terrain pass.
        baseTint *= lerp(1.f.xxx, float3(.44f,.53f,.52f), dryRim);
        tint *= lerp(1.f.xxx, lerp(float3(.82f,.81f,.99f), float3(1.22f,.94f,1.52f), ripeness), dryRim);
    }
    if (mixed && group == 2u)
    {
        tint *= lerp(1.f.xxx, float3(1.24f,.83f,.51f), bluff);
        float straw = smoothstep(-.35f,.48f,stand + .34f*variation);
        float3 spike = lerp(float3(1.19f,1.51f,1.02f), float3(2.36f,2.32f,2.04f), straw);
        baseTint = tint * lerp(1.f.xxx, spike*.82f, dune);
        rootLight = lerp(rootLight, .82f, dune);
        tint *= lerp(1.f.xxx, spike*1.06f, dune);
        // Shelter the living blades at the base. Exposed panicles
        // weather to pale straw, retaining the colony's colour variation.
        baseTint *= lerp(1.f.xxx, float3(.42f,.74f,.72f), beachTuft);
        tint *= lerp(1.f.xxx, float3(.93f-.23f*straw,.98f-.09f*straw,1.66f), beachTuft);
        // Keep green at the crown. Pale, desaturated straw above it.
        baseTint *= lerp(1.f.xxx,float3(1.11f,.69f,1.08f),tidalGrass);
        tint *= lerp(1.f.xxx,float3(.77f,.64f,1.32f),tidalGrass);
    }
    tint *= lerp(1.f.xxx, float3(1.33f,1.17f,.83f),hillside);
    baseTint *= lerp(1.f.xxx, float3(.94f,.75f,.45f),hillside);
    tint = lerp(baseTint * rootLight, tint * 1.32f, cardHeight);
    tint *= descent ? .88f + .16f * Random01(seed + 5u) + .25f * variation
                    : .75f + .39f * Random01(k + 5u) + .12f * variation;
    o.color = float4(tint, 1.0f + crown);
    o.normal = normalize(normal + bladeNormal);
    return o;
}

#ifdef TERRAIN_SCATTER_MESH
struct GrassPayload
{
    uint count;
    GrassSite sites[32];
};

// Each group emits a contiguous range in the existing triangle list.
// 60 is a multiple of three. A site may span groups without splitting a
// triangle, including the 84 and 96 vertex custom meshes.
static const uint GrassGroupVertices = 60u;
#else
VSOut mainVS(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
    SurfaceLayer layer = vk::RawBufferLoad<SurfaceLayer>(pcT.surfaceAddress);
    GrassSite site;
    if (GrassRoot(instance, layer, site))
        return GrassVertex(vertex, layer, site);
    VSOut clipped = (VSOut)0;
    clipped.pos = float4(0, 0, -1, 1);
    return clipped;
}
#endif
