// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// Value and analytic local gradient of cubic noise. Reduce the amplitude
// before each band becomes smaller than a few pixels in the projected image.
float3 TerrainGrain(float2 xz, float footprint, float spacing, float2 axis)
{
    float fade = 1.0f - smoothstep(0.18f, 0.6f, footprint / spacing);
    // A fully filtered band contributes neither value nor gradient.
    [branch] if (fade == 0.f)
        return 0.f;
    float2 other = float2(-axis.y, axis.x);
    float2 p = float2(dot(xz, axis), dot(xz, other)) / spacing;
    uint2 cell = asuint(int2(floor(p)));
    uint h = cell.x * 1597334677u + cell.y * 3812015801u;
    uint4 bits = h + uint4(0u, 1597334677u, 3812015801u, 1114383182u);
    bits = (bits ^ (bits >> 16)) * 2246822519u;
    bits = (bits ^ (bits >> 13)) * 3266489917u;
    float4 a = float4(bits >> 8) * (1.0f / 16777216.0f) - 0.5f;
    float2 f = frac(p);
    float2 w = f * f * (3.0f - 2.0f * f);
    float2 r = lerp(a.xz, a.yw, w.x);
    float2 grad = float2(lerp(a.y - a.x, a.w - a.z, w.y), r.y - r.x);
    grad *= 6.0f * f * (1.0f - f);
    return fade * float3(lerp(r.x, r.y, w.y), axis * grad.x + other * grad.y);
}

// A grass crown favours the raised part of a hummock. Both the placement
// and the subcell mesh sample this field in metres. The YZ components
// are the XZ derivative of the height, including the soft plateau.
float3 MeadowHummock(float2 xz)
{
    // Break the single noise grid into rounded groups and narrow necks.
    // Different bearings for the root mat and underlying soil prevent rows
    // of parallel creases. Keep the derivative in metres for both bands.
    float3 mat = TerrainGrain(xz, 0.f, 1.31f, float2(.96f,-.28f));
    float3 loam = TerrainGrain(xz, 0.f, 3.17f, float2(.6f,.8f));
    float t = saturate(.44f + 1.39f*mat.x + .90f*loam.x);
    float2 slope = (1.39f/1.31f)*mat.yz + (.90f/3.17f)*loam.yz;
    return float3(t*t*(3.f-2.f*t), 6.f*t*(1.f-t)*slope);
}

// The run-up limit meanders on a longer period than the individual
// gravel fans. Height is measured above mean sea level in metres.
float ShingleLevel(float broad, float bars)
{
    return 1.81f - 1.14f*broad - .38f*bars;
}

// Return gravel coverage and the signed height used for the wet film.
// The material and rigid scatter evaluate the same curved strand lines.
float2 TidalBars(float shore, float broad, float bars, float pockets, float grain)
{
    float set = shore + .36f*broad + .21f*bars;
    float wash = set + .17f*pockets + .044f*grain;
    float run = smoothstep(-.31f,.22f,bars + .51f*pockets);
    float grade = smoothstep(-.48f,.23f, .51f*broad + .44f*bars + pockets + .41f*grain);
    float low = 1.f - smoothstep(.024f,.121f,abs(wash-.63f));
    float ridge = shore - ShingleLevel(broad, bars) - .14f*pockets + .019f*grain;
    float high = 1.f - smoothstep(.032f,.083f+.062f*grade,abs(ridge));
    float storm = 1.f - smoothstep(.025f,.24f,abs(set-2.63f-.42f*bars));
    float gravelBar = max(.43f*low*(1.f-.8f*run), storm*(.17f+.48f*grade));
    float flecks = max(0.f, .14f*pockets + .08f*grain);
    return float2(saturate(max(gravelBar,high*(.82f+.23f*grade)) + flecks),wash);
}

// Small dunes trap grass and fine material in pockets along their lee.
// Share the two colour-field samples with the displaced mesh. Return
// coverage and its derivative in metres, as on the adjacent grassland.
float3 DuneHummock(float3 bars, float3 pockets)
{
    float t = saturate(.18f + 1.24f*bars.x + 1.91f*pockets.x);
    float2 slope = (1.24f/7.1f)*bars.yz + (1.91f/2.3f)*pockets.yz;
    return float3(t*t*(3.f-2.f*t), 6.f*t*(1.f-t)*slope);
}

// Wind carves the snow into short interrupted crests. Warp an elongated
// field across the prevailing wind. Return height in metres and the same
// XZ derivatives to the vertex and pixel stages.
float3 SnowRidge(float2 xz, float footprint)
{
    const float2 wind = float2(.8f, .6f);
    const float2 across = float2(-.6f, .8f);
    float3 bend = TerrainGrain(xz, footprint, 5.3f, wind);
    float3 gust = TerrainGrain(xz, footprint, 2.4f, float2(.96f,-.28f));
    // Most of a crest disappears in the lee of the previous bank.
    // The drift fades into scoured powder instead of running in parallel
    // unbroken lines past every tree and outcrop.
    float2 drift = float2(.29f*dot(xz,wind), dot(xz,across) + 2.7f*bend.x + .68f*gust.x);
    float2 rate = across + (2.7f/5.3f)*bend.yz + (.68f/2.4f)*gust.yz;
    float3 bank = TerrainGrain(drift, footprint, 1.49f, float2(.96f,.28f));
    float2 slope = (.29f*bank.y*wind + bank.z*rate)/1.49f;
    float2 gustRate = gust.yz/2.4f;
    float field = .36f + 1.41f*bank.x + .46f*gust.x;
    float t = saturate(field);
    float shelter = t*t*(3.f-2.f*t);
    float2 grad = 6.f*t*(1.f-t)*(1.41f*slope + .46f*gustRate);
    float phase = drift.y*1.94f + 2.48f*bank.x;
    float s, c;
    sincos(phase,s,c);
    float inv = rcp(1.f + .8f*c);
    float crest = -.6f*s*inv;
    float2 tilt = (1.94f*rate + 2.48f*slope) * (-.6f*(c+.8f)*inv*inv);
    float strength = .009f + .084f*shelter;
    float fade = 1.f - smoothstep(.19f,.74f,footprint);
    return fade * float3(strength*crest + .095f*bank.x,
                         strength*tilt + .084f*crest*grad + .095f*slope);
}


// A broken standing wave with a slower cross-current. Return height
// in metres and the partial slopes in lateral / downstream coordinates.
// Both grids and the fragment shader evaluate it on the undisturbed
// ribbon, so the white cap rides the crest as it crosses a miter.
float3 RiverBore(float2 st, float footprint, float travel)
{
    // The main standing wave stays near the sill as the ripples pass.
    // Bend two differently aligned patches so a crest cannot span the
    // river. Derivatives include the change of direction through a bend.
    float2 scale = float2(.86f,1.08f);
    float3 bend = TerrainGrain(st*scale - float2(.008f,.061f)*travel, footprint, 11.f, float2(.96f,.28f));
    bend.yz *= scale/11.f;
    float2 q = st * float2(.73f,1.19f);
    q.y += 7.4f*bend.x - .27f*travel;
    float3 ridge = TerrainGrain(q, footprint, 4.7f, float2(.8f,-.6f));
    ridge.yz = (ridge.yz*float2(.73f,1.19f) + ridge.z*7.4f*bend.yz)/4.7f;
    float2 tail = st * float2(.46f,1.f);
    tail.y += 2.4f*ridge.x - .64f*travel;
    float3 lip = TerrainGrain(tail, footprint, 2.42f, float2(.28f,.96f));
    lip.yz = (lip.yz*float2(.46f,1.f) + lip.z*2.4f*ridge.yz)/2.42f;
    return 1.68f*ridge + 1.28f*bend + .63f*lip;
}

// Blue can also mark spray on an open headland. Its upper bank carries
// wind-pruned turf, while a low marsh or shaded inlet retains wet litter.
float HeadlandExposure(float3 paint, float shore)
{
    return smoothstep(1.7f, 4.1f, shore) * (1.f-smoothstep(13.f, 42.f, shore))
         * (1.f-smoothstep(.04f, .29f, paint.g)) * (1.f-smoothstep(.10f, .38f, paint.r));
}

// A level meadow can sit at the same elevation as a sea cliff. Dry
// bluff vegetation and shingle streaks both require the exposed slope.
float HeadlandSlope(float3 paint, float shore, float up)
{
    return HeadlandExposure(paint, shore) * (1.f-smoothstep(.88f,.993f,up));
}

// Moist ground between dry pasture and marsh supports a continuous
// sward. Use the same gradients for roots and distant ground pigment
// so the transition survives blending, filtering and palette edits.
float DampMeadowWeight(float3 paint, float up, float shore)
{
    return smoothstep(.01f,.09f,paint.b) * (1.f-smoothstep(.15f,.34f,paint.b))
         * (1.f-smoothstep(.07f,.29f,paint.r)) * (1.f-smoothstep(.035f,.20f,paint.g))
         * smoothstep(.81f,.96f,up) * smoothstep(25.f,65.f,shore);
}

// Open sand takes over from flowering turf at the same heath weight
// that switches the plant atlas to dry verge species. Leave the wet
// fringe and forest floor alone. This is a material mask only.
static const float DryVergeThreshold = .42f;
float DuneBed(float3 paint)
{
    return smoothstep(DryVergeThreshold - .16f, DryVergeThreshold + .06f, paint.r)
         * (1.f - smoothstep(.16f, .40f, paint.b))
         * (1.f - smoothstep(.04f, .25f, paint.g));
}

// A dry heath brush also occurs above the coastal deposits. Limit
// windblown sand to the low belt. Higher openings expose dry turf and
// litter. Keep this transfer shared by grid displacement, POM and cards.
float CoastalSandWeight(float shore)
{
    return 1.f - smoothstep(185.f, 520.f, shore);
}

// In the scanned alpine set the green channel is canopy density. Drop
// litter in irregular patches under crowns without changing the painted
// habitat weights used for water, placement, weather and physics.
float2 WoodlandSoil(float3 paint, float2 xz, float altitude, float shore)
{
    float2 soil = lerp(paint.rb, float2(1.f, 0.f), DuneBed(paint));
    float highHeath = soil.x * (1.f - CoastalSandWeight(shore));
    soil.x -= highHeath;
    soil.y = max(soil.y, .27f * highHeath);
    [branch] if (shore < 42.f && shore > 1.7f && soil.y > 0.f)
        soil.y *= 1.f - HeadlandExposure(paint, shore);
    [branch] if (paint.g > .015f && altitude < 1250.f)
    {
        float broad = TerrainGrain(xz, 0.f, 8.3f, float2(.8f, .6f)).x;
        float fine = TerrainGrain(xz, 0.f, 1.65f, float2(-.28f, .96f)).x;
        float forest = smoothstep(.015f,.24f,paint.g) * (1.f-smoothstep(990.f,1250.f,altitude));
        float litter = smoothstep(.12f, .56f, .69f*paint.g + .78f*broad + .45f*fine);
        // Keep green mossy gaps in deep woods. Remove the dry palette
        // contribution from the floor even between leaf drifts.
        float2 bed = float2(0, max(soil.y, .19f + .81f*litter));
        soil = lerp(soil, bed, forest);
    }
    return soil;
}

// Bend the repeated wind ridges gradually. Displacement and parallax must
// agree on the position of each crest, including across patch boundaries.
float2 TerrainDriftUV(float2 xz, float scale)
{
    float2 phase = float2(dot(xz, float2(.32f, .17f)), dot(xz, float2(-.21f, .43f)));
    // A non-periodic lateral offset interrupts long, mechanically even
    // rows. Keep this independent of derivatives for vertex/pixel agreement.
    float2 drift = float2(TerrainGrain(xz, 0.f, 3.8f, float2(.8f, .6f)).x,
                          TerrainGrain(xz, 0.f, 2.7f, float2(-.28f, .96f)).x);
    return frac((xz + .62f * sin(phase) + .49f * drift) * scale);
}

// Complete alpine tiles in metres. A turf tile holds two 1 m grass scans.
// The litter tile holds a single scan. Keep these in sync with the normal
// gradients in tools/island_materials.py and share them across all passes.
static const float4 AlpinePeriod = float4(2.0f, 3.2f, 1.26f, 5.6f);
static const float4 AlpineDepth = float4(.036f, .075f, .024675f, .16f);

float2 AlpineGroundUV(float2 xz, uint layer)
{
    float scale = rcp(AlpinePeriod[layer]);
    if (layer == 1u)
        return TerrainDriftUV(xz, scale);
    // Two perpendicular shears have unit area, even where their offsets
    // overlap. Rotate into the shear frame so neither tracks a tile edge.
    // Each shear's slope is bounded by 0.25. Keep the second dependent
    // on the first so that the determinant stays exactly one.
    const float2 a = float2(.8f, .6f), b = float2(-.6f, .8f);
    float u = dot(xz, a), v = dot(xz, b);
    float du = .172f * sin(1.09f * v) + .21f * sin(.29f * v);
    float dv = .137f * sin(1.43f * (u + du)) + .29f * sin(.18f * (u + du));
    return frac((xz + du*a + dv*b) * scale);
}

// The exposed shore and the refracted bed share a world-locked gravel
// mask. Respect the painted dry sand, including at the ocean margin.
float CoastalGravel(float2 xz, float footprint, float sand, float elevation)
{
    float reach = TerrainGrain(xz, footprint, 24.f, float2(.8f, .6f)).x;
    float bars = TerrainGrain(xz, footprint, 4.6f, float2(-.28f, .96f)).x;
    float band = elevation + reach * 6.f + bars * 3.f;
    return (1.f - smoothstep(.10f, .56f, sand)) * (1.f - smoothstep(2.f, 8.f, band));
}

// The vertex path already has both grain bands. Modulate by local
// river clearance, never the height of a distant sea. Share the
// footprint of the gravel shelf with the pixel material.
float AlluvialGravel(float clearance, float bars, float pockets)
{
    return 1.f - smoothstep(.27f, 2.45f, clearance + 1.67f*bars + .81f*pockets);
}

// Keep dry gravel and the refracted continuation on the same projection.
static const float GravelPeriod = 2.26f;
float2 GravelUV(float2 xz)
{
    return TerrainDriftUV(xz, 1.f / GravelPeriod);
}

float GravelMip(float footprint)
{
    return max(0.f, log2(max(footprint * (1024.f / GravelPeriod), 1.e-5f)));
}
