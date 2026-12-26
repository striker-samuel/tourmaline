// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Painted climate stays in world space. Convection is independent of the
// fraction of sky covered, so an overcast need not be a thunderhead.
float2 CloudWeather(float2 xz, CloudLayerParams w)
{
    float2 uv = xz * w.cloudUvScale + w.cloudUvBias;
    float2 field = textures[w.cloudCoverage].SampleLevel(samplers[w.clampSampler], uv, 0).rg;
    // Do not stretch the last painted cloud bank to the horizon. Both
    // lighting and density see the same sparse offshore deck.
    float offshore = smoothstep(0., .45, length(uv - saturate(uv)));
    field.x = saturate(field.x - .29 * offshore);
    return lerp(field, 1., w.storm * float2(.88, .68));
}

float4 CloudNoise(float3 uvw, CloudLayerParams w)
{
    return volumeTextures[w.cloudShape].SampleLevel(samplers[0], uvw, 0);
}

// h is height above the reference deck in units of its base depth.
// Stratus hugs the base. Convection builds round towers above it.
float CloudTop(float convection)
{
    return lerp(.15, 1.90, convection);
}

float CloudProfile(float h, float convection)
{
    float skirt = smoothstep(-1., -.56, h);
    float top = CloudTop(convection);
    float crown = 1. - smoothstep(lerp(-.42, .04, convection), top, h);
    return skirt * crown;
}

// A coherent foundation, rounded lobes and two progressively finer cell
// bands. Filter the smaller bands first on long steps and wide light cones.
float CloudMass(float4 n, float filterWidth)
{
    float3 cells = (n.gba - .66) * saturate(1. - filterWidth * float3(.46, 1., 1.7));
    return .5 + (n.r - .5) * .67 + dot(cells, float3(.36, .24, .12));
}

float CloudThreshold(float2 weather, float profile)
{
    return .965 - .66 * weather.x + .35 * (1. - profile);
}

// Trace a widening cone into the lower-frequency mass. The weather grid
// cells are kilometres across so the three taps share one local profile.
float CloudLightTap(float3 uvw, float h, float2 weather, float width, CloudLayerParams w)
{
    float profile = CloudProfile(h, weather.y);
    float mass = CloudMass(CloudNoise(uvw, w), width);
    return profile * smoothstep(-.095, .125, mass - CloudThreshold(weather, profile));
}

// View and terrain shadows share the same soft outer range.
static const float kCloudReach = 48000.;

float CloudDepth(CloudLayerParams w)
{
    return min(lerp(600., 800., w.storm), .4 * (w.upperY - w.lowerY));
}

// Tilt the periodic lattice off all three world axes. The view and light
// paths need the same height-dependent wind shear as the moving density.
float3 CloudFieldVector(float3 v, float depth, CloudLayerParams w)
{
    const float3x3 basis = float3x3(
         2., -2.,  1.,
         1.,  2.,  2.,
        -2., -1.,  2.) / (3. * 4800.);
    v.xz -= w.wind * (11. * v.y / depth);
    return mul(basis, v);
}

float3 CloudFieldPoint(float3 world, float time, float depth, CloudLayerParams w)
{
    world.y -= w.lowerY;
    world.xz -= (.62 * time) * w.wind;
    return CloudFieldVector(world, depth, w);
}

// Approximate the lower bank's optical depth along the light ray. Clip
// against the receiver so peaks above the bank stay clear. Integrate in
// height, independent of the camera and terrain tessellation.
float CloudSunVisibility(float3 world, float3 sun, float time, CloudLayerParams w)
{
    float depth = CloudDepth(w);
    if (depth < 1. || sun.y <= .04 || world.y >= w.lowerY + 1.90 * depth)
        return 1.;
    float t = max(0., (w.lowerY - world.y) / sun.y);
    if (t >= kCloudReach)
        return 1.;
    float2 weather = CloudWeather(world.xz + sun.xz * t, w);
    float h = (world.y - w.lowerY) / depth;
    float bottom = max(h, -1.);
    float span = CloudTop(weather.y) - bottom;
    [branch] if (span <= 0. || weather.x <= 0.)
        return 1.;

    float dh = span * .25;
    float distancePerHeight = depth / sun.y;
    float3 origin = CloudFieldPoint(world, time, depth, w);
    float3 slope = CloudFieldVector(sun * distancePerHeight, depth, w);
    float mass = 0.;
    [unroll] for (int i = 0; i < 4; ++i)
    {
        float sampleH = bottom + (i + .5) * dh;
        mass += CloudLightTap(origin + slope * (sampleH - h), sampleH, weather, .84, w);
    }
    // Fade long grazing projections like the visible deck. Leave some
    // diffuse fill under the bank, especially in already dim storm light.
    float weight = smoothstep(.04, .23, sun.y) * (1. - smoothstep(15700., kCloudReach, t));
    float tau = mass * dh * distancePerHeight * .004 * saturate(weather.x * 5.);
    return 1. - weight * (.72 - .36 * w.storm) * (1. - exp2(-tau));
}

float CloudPhase(float mu, float asymmetry)
{
    float d = 1. + asymmetry * (asymmetry - 2. * mu);
    float inv = rsqrt(d);
    return (1. - asymmetry * asymmetry) * inv * inv * inv;
}

float3 CloudBank(float3 hdr, float3 diffuseSky, float3 sunDisc, float3 eye, float3 ray, float hit, float time, float airDistance,
                 EnvironmentFrameData env, CloudLayerParams w)
{
    // Clip to the actual hit, including inside the layer. The highest
    // possible tower must remain below the cirrus plane.
    float depth = CloudDepth(w);
    if (depth < 1.)
        return hdr;
    float y = eye.y - w.lowerY;
    float dy = abs(ray.y) < 1e-6 ? (ray.y < 0. ? -1e-6 : 1e-6) : ray.y;
    float2 bounds = (float2(-1., 1.90) * depth - y) / dy;
    float begin = max(0., min(bounds.x, bounds.y));
    float end = min(min(hit, kCloudReach), max(bounds.x, bounds.y));
    [branch] if (begin >= end)
        return hdr;

    // Camera-relative shells keep adjacent rays on the same distances
    // through the volume. Clipping a shell at a ridge or the layer boundary
    // must not redistribute the other samples. Jump to the first live one.
    const float growth = 1.061;
    const float start = 660.;
    float shell = floor(log2(1. + begin / start) / log2(growth));
    float boundary = start * pow(growth, shell + 1.);
    const int steps = 74; // start * (growth^74 - 1) exceeds kCloudReach
    float3 sun = normalize(env.sunDirection.xyz + 1e-9);
    float mu = clamp(dot(ray, sun), -1., 1.);
    float primary = .18 + .054 * CloudPhase(mu, .58);
    float silver = .012 * CloudPhase(mu, .86);
    // Successive scattering orders lose energy and directionality.
    // Evaluate the angular weights once per view ray.
    float3 orders = float3(.078 * CloudPhase(mu, .28),
                           .042 * CloudPhase(mu, .12), .022);
    float3 direct = env.sunColor.rgb * env.sunColor.w * smoothstep(-.06, .16, sun.y);
    float3 ambient = env.skyZenith.rgb * env.skyZenith.w * float3(.86, .98, 1.15);
    // Haze can pick up diffuse sky, but the direct disc must travel only
    // through the transmitted background. Use the full-precision diffuse
    // sky: recovering it as max(hdr - sunDisc, 0) clips the red channel to
    // zero when the disc alone saturates the RGBA16F store (the sunset
    // disc's red exceeds 65504), tinting the haze green.
    float3 hazeColor = diffuseSky;
    float3 light = 0.;
    float through = 1.;
    float front = begin;
    float3 fieldOrigin = CloudFieldPoint(eye, time, depth, w);
    float3 fieldRay = CloudFieldVector(ray, depth, w);
    float3 lightDelta = CloudFieldVector(sun * depth, depth, w);
    float3 drift = float3(w.wind.y, .6, w.wind.x) * (.000028 * time);
    [loop] for (int i = 0; i < steps && front < end; ++i)
    {
        float back = max(front, min(end, boundary - start));
        boundary *= growth;
        float stepLen = back - front;
        float t = (front + back) * .5;
        front = back;
        float h = (y + ray.y * t) / depth;
        float2 weather = CloudWeather(eye.xz + ray.xz * t, w);
        float profile = CloudProfile(h, weather.y);
        float3 uvw = fieldOrigin + fieldRay * t;
        float4 shape = CloudNoise(uvw, w);
        // The clipped endpoints may shrink to a sliver where a mountain
        // crosses a shell. Choose detail from the full local shell width
        // so the last two samples see the same bands on both sides.
        float span = (start + t) * (growth - 1.);
        float width = smoothstep(150., 960., span);
        float excess = CloudMass(shape, width) - CloudThreshold(weather, profile);
        // Keep grazing paths coherent as their footprint widens.
        float distantMask = smoothstep(6500., 16600., t);
        [branch] if (profile <= .001 || weather.x <= 0.)
            continue;

        // A second, differently oriented domain rolls through the edges.
        // Change the erosion polarity with height for soft bases and curls.
        // Kept under the fine channel's Nyquist (2.78 texels/feature / M >=
        // 2 texels => M <= 1.39): higher magnification aliases and boils
        // when the camera translates quickly.
        const float magnification = 1.4;
        float3 fineUVW = uvw.zxy * magnification + .31 + drift + .083 * (shape.gba - .66);
        float4 detail = CloudNoise(fineUVW, w);
        float edge = dot(detail.gba, float3(.37, .33, .30)) - .66;
        edge = lerp(-edge, edge, smoothstep(-.8, -.12, h));
        float variation = .30 * (detail.r - .5) + .39 * edge;
        excess += (1. - width) * variation;
        // Sharpen nearby rims with a third octave. Curl it around the
        // smaller lobes and suppress it before the ray undersamples it.
        [branch] if (span < 720. && abs(excess) < .24)
        {
            // The rim octave adds a third, differently-oriented domain.
            // Its fine/edge channels alias past ~2.5x (features under two
            // texels), so keep the scale low enough that quick camera
            // translation does not boil the cloud edges.
            float3 rimUVW = uvw.yzx * 2.5 + .094 * detail.gba - drift.yzx;
            float4 rim = CloudNoise(rimUVW, w);
            float breakup = dot(rim - float4(.5, .66, .66, .66), float4(.097, .088, .063, .042));
            excess += breakup * (1. - smoothstep(135., 720., span))
                    * (1. - smoothstep(.10, .24, abs(excess)));
        }
        float density = profile * smoothstep(-.067, .099, excess);
        density = lerp(density, profile * smoothstep(-.19, .21, excess), distantMask);
        density *= saturate(weather.x * 5.) * (1. - smoothstep(9200., kCloudReach, t));
        density *= 1. - .76 * smoothstep(7500., 23500., t);
        [branch] if (density < .001)
            continue;

        float close = CloudLightTap(uvw + .18 * lightDelta, h + .18 * sun.y, weather, .12, w);
        float middle = CloudLightTap(uvw + .62 * lightDelta, h + .62 * sun.y, weather, .48, w);
        float distant = CloudLightTap(uvw + 1.48 * lightDelta, h + 1.48 * sun.y, weather, .93, w);
        // Resolve shadows on the small billows without tracing a second
        // cone. Sample the eroded domain one short step towards the sun.
        float fineWeight = (1. - width) * (1. - smoothstep(.18, .38, abs(excess)));
        [branch] if (fineWeight > .001)
        {
            float4 litDetail = CloudNoise(fineUVW + .103 * magnification * lightDelta.zxy, w);
            float slope = CloudMass(litDetail, .21) - CloudMass(detail, .21);
            close = saturate(close + 1.5 * fineWeight * slope);
        }
        float tau = dot(float4(density, close, middle, distant), float4(.30, 1.54, 2.26, 3.28));
        float sunT = exp2(-tau);
        float altitude = saturate((h + 1.) / 2.45);
        float interior = sqrt(saturate(.55 * density + .45 * close));
        float directLight = sunT * (primary + silver * (1. - .8 * interior)) * (.5 + .72 * interior);
        // Reuse the cone optical depth at half, quarter and eighth
        // extinction. Redistribute light where the direct beam is lost.
        float halfT = sqrt(sunT);
        float quarterT = sqrt(halfT);
        float indirect = dot(orders, float3(halfT, quarterT, sqrt(quarterT)));
        float bounce = indirect * (1. - sunT) * (.28 + interior) * (.58 + .73 * altitude);
        float sky = (.82 + 1.03 * altitude) * (1. - .48 * middle);
        // Keep the crown bright but carry a cool shadow into deep folds.
        sky *= 1. - .21 * (1. - halfT) * interior;
        float opacity = 1. - exp2(-density * min(stepLen, 610.) * .007);
        float haze = smoothstep(3200., 31500., t * airDistance);
        float3 scatter = lerp(ambient * sky + direct * (directLight + bounce), hazeColor, haze);
        light += through * opacity * scatter;
        through *= 1. - opacity;
        if (through < .008)
            break;
    }
    return light + hdr * through;
}

float3 CloudLayers(float3 hdr, float3 diffuseSky, float3 sunDisc, float3 eye, float3 ray, float hit, float time, float airDistance,
                   EnvironmentFrameData env, CloudLayerParams w)
{
    return CloudBank(hdr, diffuseSky, sunDisc, eye, ray, hit, time, airDistance, env, w);
}
