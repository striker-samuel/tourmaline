// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// Earth-like, single-scattering atmosphere. Distances are in km, and the
// RGB scattering/extinction coefficients are in km^-1. air carries
// Rayleigh and aerosol multipliers, Mie g and the observer altitude (km).
// Each density scale height is independent of the scene's world space.
static const float kAtmosphereRadius = 6360.0f;
static const float kAtmosphereTop = 6460.0f;
static const float3 kAtmosphereRayleigh = float3(0.0058f, 0.0135f, 0.0331f);
static const float kAtmosphereMieScatter = 0.0040f;
static const float kAtmosphereMieExtinction = 0.0044f;
static const float kAtmospherePi = 3.14159265359f;
static const uint kAtmosphereViewSteps = 12u;

float2 AtmosphereDensity(float height, float2 scaleHeight)
{
    return exp(-max(height, 0.0f) / scaleHeight);
}

// Height at closest approach to the planet, evaluated without subtracting
// two nearly equal squared radii near the horizon.
float AtmosphereTangentHeight(float radius, float height, float mu)
{
    float s = sqrt(max(1.0f - mu * mu, 0.0f));
    return height - radius * mu * mu / (1.0f + s);
}

bool AtmosphereGroundOccludes(float radius, float height, float mu)
{
    return mu < 0.0f && AtmosphereTangentHeight(radius, height, mu) <= 0.0f;
}

// Approximate the outward exponential column (Chapman integral). Expand
// altitude along the ray to second order: h(t) = h + mu*t +
// (1-mu^2)*t^2/(2*r). Integrate exp(-a*t-b*t*t) using a rational
// approximation to the scaled complementary error function. It has
// the correct vertical (H/mu) and horizontal (sqrt(pi*r*H/2)) limits.
// This avoids a nested light-ray march at every view sample.
float2 AtmosphereOutwardColumn(float radius, float height, float mu, float2 scaleHeight)
{
    float2 a = mu / scaleHeight;
    float2 b = max(1.0f - mu * mu, 0.0f)
        / (2.0f * radius * scaleHeight);
    float2 halfA = 0.5f * a;
    return AtmosphereDensity(height, scaleHeight)
        / (halfA + sqrt(halfA * halfA + (4.0f / kAtmospherePi) * b));
}

// Only call for unoccluded rays. For a descending ray the full tangent
// column minus the outward half-ray at the sample is the forward column.
// Extending the exponentially thin upper atmosphere to infinity here
// avoids a second integration; the view ray itself ends at 100 km.
float2 AtmosphereLightColumn(float radius, float height, float mu, float2 scaleHeight)
{
    float2 outward = AtmosphereOutwardColumn(radius, height, abs(mu), scaleHeight);
    if (mu >= 0.0f)
        return outward;
    float tangentHeight = max(AtmosphereTangentHeight(radius, height, mu), 0.0f);
    float tangentRadius = kAtmosphereRadius + tangentHeight;
    float2 tangent = AtmosphereOutwardColumn(tangentRadius, tangentHeight, 0.0f, scaleHeight);
    return max(2.0f * tangent - outward, 0.0f);
}

float3 AtmosphereTransmittance(float2 column, float2 strengths)
{
    column *= strengths;
    return exp(-(kAtmosphereRayleigh * column.x
        + kAtmosphereMieExtinction * column.y));
}

float2 AtmospherePhase(float mu, float g)
{
    float rayleighPhase = (3.0f / (16.0f * kAtmospherePi)) * (1.0f + mu * mu);
    float phaseDenom = 1.0f + g * g - 2.0f * g * mu;
    float miePhase = (1.0f - g * g)
        / (4.0f * kAtmospherePi * phaseDenom * sqrt(phaseDenom));
    return float2(rayleighPhase, miePhase);
}

// One finite, flat-world segment. Integrate both exponential densities
// analytically and evaluate sunlight once at the segment midpoint. This
// avoids running the sky march per surface pixel. The view and vertical
// scales can differ, but the phase stays tied to the visible sun direction.
float3 AtmosphereAerial(float3 hdr, float3 toHit, float4 skyZenith, float3 toSun,
    float4 sunColor, float4 air, float4 scale, float strength)
{
    float distance = max(length(toHit), 1e-6f);
    float h0 = air.w;
    float h1 = max(0.0f, h0 + toHit.y * (0.001f * scale.y));
    float2 delta = max(abs(h1 - h0) / scale.zw, 0.0001f);
    float2 meanDensity = AtmosphereDensity(min(h0, h1), scale.zw) * (1.0f - exp(-delta)) / delta;
    float2 column = meanDensity * air.xy * (distance * 0.001f * scale.x * strength);
    float3 rayleigh = kAtmosphereRayleigh * column.x;
    float3 tau = rayleigh + kAtmosphereMieExtinction * column.y;
    float3 transmittance = exp(-tau);
    float3 result = hdr * transmittance;

    float mid = 0.5f * (h0 + h1);
    float radius = kAtmosphereRadius + mid;
    if (sunColor.w > 0.0f && skyZenith.w > 0.0f && !AtmosphereGroundOccludes(radius, mid, toSun.y))
    {
        float mu = clamp(dot(toHit / distance, toSun), -1.0f, 1.0f);
        float2 phase = AtmospherePhase(mu, air.z);
        float3 scattered = rayleigh * phase.x + kAtmosphereMieScatter * column.y * phase.y;
        float3 source = max(sunColor.rgb, 0.0f) * sunColor.w * (skyZenith.w / 600.0f)
            * (max(skyZenith.rgb, 0.0f) / float3(0.35f, 0.50f, 0.70f));
        float2 lightColumn = AtmosphereLightColumn(radius, mid, toSun.y, scale.zw);
        source *= AtmosphereTransmittance(lightColumn, air.xy);
        result += source * scattered * ((1.0f - transmittance) / max(tau, 1e-7f));
    }
    return result;
}

float3 AtmosphereScattering(float3 viewDir, float3 toSun, float4 air, float2 scaleHeight)
{
    const float radius = kAtmosphereRadius + air.w;
    const float3 origin = float3(0.0f, radius, 0.0f);
    // Positive exit intersection with the outer sphere, stable at zenith.
    float b = radius * viewDir.y;
    float c = (kAtmosphereTop - radius) * (kAtmosphereTop + radius);
    float distance = c / (sqrt(b * b + c) + b);

    float mu = clamp(dot(viewDir, toSun), -1.0f, 1.0f);
    float2 phase = AtmospherePhase(mu, air.z);
    float rayleighPhase = phase.x;
    float miePhase = phase.y;

    float2 viewColumn = float2(0.0f, 0.0f);
    float3 rayleighSum = float3(0.0f, 0.0f, 0.0f);
    float3 mieSum = float3(0.0f, 0.0f, 0.0f);
    float previous = 0.0f;
    // Quadratically spaced midpoint samples put resolution where the
    // exponential density is highest, including along grazing rays.
    [loop]
    for (uint i = 0u; i < kAtmosphereViewSteps; ++i)
    {
        float u = float(i + 1u) / float(kAtmosphereViewSteps);
        float next = distance * u * u;
        float ds = next - previous;
        float3 p = origin + viewDir * (0.5f * (previous + next));
        previous = next;
        float r = length(p);
        float h = max(r - kAtmosphereRadius, 0.0f);
        float2 localColumn = AtmosphereDensity(h, scaleHeight) * ds;
        float2 midpointColumn = viewColumn + 0.5f * localColumn;
        viewColumn += localColumn;

        float sunMu = clamp(dot(p, toSun) / r, -1.0f, 1.0f);
        // The planet shadows low-altitude samples when the sun sets.
        if (AtmosphereGroundOccludes(r, h, sunMu))
            continue;
        float2 lightColumn = AtmosphereLightColumn(r, h, sunMu, scaleHeight);
        float3 tr = AtmosphereTransmittance(midpointColumn + lightColumn, air.xy);
        rayleighSum += tr * localColumn.x;
        mieSum += tr * localColumn.y;
    }

    return rayleighSum * kAtmosphereRayleigh * (rayleighPhase * air.x)
        + mieSum * kAtmosphereMieScatter * (miePhase * air.y);
}

// Shared direct solar image for the dome and the probe debug sphere.
// The disc intensity/radius remain authored (engine HDR units). Its
// spectrum is attenuated along the actual sightline, including at the
// horizon; the disabled-disc sentinel affects only this direct image.
float3 AtmosphereSunDisc(float3 dir, float4 sunDirection, float4 sunColor,
    float4 air, float2 scaleHeight)
{
    float discCos = sunDirection.w;
    if (discCos <= -0.5f)
        return float3(0.0f, 0.0f, 0.0f);
    float cosA = dot(dir, normalize(sunDirection.xyz));
    if (cosA <= discCos)
        return float3(0.0f, 0.0f, 0.0f);
    const float radius = kAtmosphereRadius + air.w;
    float mu = clamp(dir.y, -1.0f, 1.0f);
    if (AtmosphereGroundOccludes(radius, air.w, mu))
        return float3(0.0f, 0.0f, 0.0f);
    // Keep a soft rim even for a very small authored angular radius.
    float rimWidth = min(0.0008f, 0.25f * (1.0f - discCos));
    float rim = smoothstep(discCos, discCos + rimWidth, cosA);
    float3 tr = AtmosphereTransmittance(
        AtmosphereLightColumn(radius, air.w, mu, scaleHeight), air.xy);
    return max(sunColor.rgb, 0.0f) * max(sunColor.w, 0.0f) * tr * rim;
}

// Runtime sky in linear HDR. The physical scattering response is scaled
// by the authored sun and sky intensity (600 is the existing sky default).
// The authored zenith RGB remains a creative tint, relative to SceneEnv's
// default sky color so that the default atmosphere has no extra blue tint.
// Below the horizon preserve the flat-world ground-color art direction,
// blending continuously from the physical horizon rather than raymarching
// through the planet.
float3 AtmosphereSky(float3 dir, float4 skyZenith, float3 ground,
    float4 sunDirection, float4 sunColor, float4 air, float2 scaleHeight)
{
    float skyIntensity = max(skyZenith.w, 0.0f);
    float3 groundHdr = max(ground, 0.0f) * skyIntensity;
    float groundWeight = saturate(-dir.y * 3.0f);
    float3 sky = float3(0.0f, 0.0f, 0.0f);
    if (groundWeight < 1.0f && skyIntensity > 0.0f && sunColor.w > 0.0f)
    {
        float3 viewDir = normalize(float3(dir.x, max(dir.y, 0.0f), dir.z));
        float3 toSun = normalize(sunDirection.xyz);
        float3 tint = max(skyZenith.rgb, 0.0f) / float3(0.35f, 0.50f, 0.70f);
        float3 illumination = max(sunColor.rgb, 0.0f) * sunColor.w;
        sky = AtmosphereScattering(viewDir, toSun, air, scaleHeight)
            * illumination * (skyIntensity / 600.0f) * tint;
    }
    return lerp(sky, groundHdr, groundWeight)
        + AtmosphereSunDisc(dir, sunDirection, sunColor, air, scaleHeight);
}

// Distant-atmosphere (horizon haze) radiance: the color a surface fades
// into at the horizon, from the SAME single-scattering model the visible
// dome uses (AtmosphereSky). A level sightline toward the sun's azimuth is
// the brightest horizon path; the direct sun disc is deliberately excluded
// (it is an image, not haze). Because this is evaluated from the physical
// model, the horizon haze tracks sun elevation and the atmospheric
// density/scale-height profile with no hardcoded fog color, so sunrise and
// sunset keep a warm, physically coherent horizon. Returns HDR (pre-exposure).
float3 AtmosphereHorizonHaze(float4 skyZenith, float4 sunDirection, float4 sunColor,
    float4 air, float2 scaleHeight)
{
    const float skyIntensity = max(skyZenith.w, 0.0f);
    if (skyIntensity <= 0.0f || sunColor.w <= 0.0f)
        return float3(0.0f, 0.0f, 0.0f);
    const float3 toSun = normalize(sunDirection.xyz + 1e-9f);
    float3 viewDir = float3(toSun.x, 0.0f, toSun.z);
    const float len2 = dot(viewDir, viewDir);
    viewDir = len2 > 1e-8f ? viewDir * rsqrt(len2) : float3(0.0f, 0.0f, 1.0f);
    const float3 tint = max(skyZenith.rgb, 0.0f) / float3(0.35f, 0.50f, 0.70f);
    const float3 illumination = max(sunColor.rgb, 0.0f) * sunColor.w;
    return AtmosphereScattering(viewDir, toSun, air, scaleHeight)
        * illumination * (skyIntensity / 600.0f) * tint;
}
