# Atmospheric scale for compressed worlds

In the viewer open **Atmosphere → World scale and sky scattering**.
In the editor use **Sky & atmosphere → World scale and sky scattering**
with the live Lit viewport. Default values reproduce the original sky and fog.

## Match a view

1. Pick two landmarks. Divide their intended separation in metres by the
   distance between them in the game. A 2 km valley modelled in 500 units
   gives **4 air metres per unit**. This changes optical depth for analytic
   fog, height fog, zone fog, streamed volumetric density and aerial
   perspective. Geometry, visibility, lights, shadow rays, zone boundaries
   and the fog march limit stay in world units.
2. Set **Vertical metres per unit** independently. Use 1 for mountains that
   kept their height, or match the distance setting for uniform compression.
   This changes how fast fog dissipates above its authored base. For a taller
   fog bank, lower the vertical setting.
3. Set **Sea level** to the water surface Y. Raise **Follow camera altitude**
   to 1 to move the sky observer up with the camera. At 0 the observer stays
   at the original 2 m. The upper limit is 90 km. A valley can look hazy
   while a summit looks clear.
4. For haze between distant ridges set **Aerial perspective** to 1. This
   applies Rayleigh and Mie extinction and sunlight scattering along the
   full distance to geometry, including surfaces beyond the fog march.
   Use 0.25 for a subtle effect on a compressed map. Set it to 0 to keep
   the original clear air outside local fog. Changing this value leaves
   the background sky alone.
5. Tune the sky and aerial scattering together. **Rayleigh strength** adjusts molecular
   scattering. **Mie haze** adjusts aerosol scattering and absorption.
   **Mie direction (g)** concentrates glare around the sun at high positive
   values. The two scale heights control how rapidly density falls with
   altitude. Sky scattering and disc attenuation use the same coefficients.
   The dome model does not replace baked environment lighting.

The aerial calculation integrates two exponential density profiles over
a straight segment with a flat ground reference. Sunlight is evaluated
once at its midpoint. This approximates single scattering in clear air,
without terrain shadows or a second raymarch. Local fog still uses its
own shadowed integration. Both share the full-resolution HDR composite.
When the fog tier is off, aerial perspective alone uses a depth and color
pass. Disabling the entire volumetric pass group also disables that pass.

To isolate aerial perspective in the viewer, choose **Fog mode → Off**
and leave the startup override unset. On a level authored with volumetric
fog, setting `TOURMALINE_VOLUMETRIC=0` selects the analytic fallback, which
can obscure distant geometry when the optical scale is high.

## Keep the look

The editor stores these preview settings in the tour. Use **Copy
atmosphereScale JSON** to copy a property for a terrain zone map and paste
it alongside `zones` and `daylight`. The two sets of controls are independent
of the per-ecotope atmosphere profiles. The map-level scale applies to every
zone. For example, a compressed coastal world can use the following property.

```json
{
  "atmosphereScale": {
    "distanceScale": 4,
    "heightScale": 1.75,
    "aerialPerspective": 0.5,
    "referenceY": 29,
    "cameraAltitude": 1,
    "rayleigh": 1.25,
    "mie": 1.8,
    "anisotropy": 0.7,
    "rayleighHeightKm": 8,
    "mieHeightKm": 0.85
  }
}
```

Games can also set this directly per view through the runtime context.

```cpp
auto& air = context.renderSettings().Atmosphere();
air.distanceScale = 4.f;
air.heightScale = 1.75f;
air.aerialPerspective = .5f;
air.referenceY = 29.f;
air.cameraAltitude = 1.f;
```

Startup overrides take precedence over the zone map. Benchmark exports
record the current settings. All startup variables use the
`TOURMALINE_ATMOSPHERE_` prefix.

| Map key | Variable suffix | Default | Range |
| --- | --- | ---: | --- |
| distanceScale | DISTANCE | 1 | 0.01–100 |
| heightScale | HEIGHT | 1 | 0.01–100 |
| aerialPerspective | AERIAL | 0 | 0–4 |
| referenceY | REFERENCE_Y | 0 | −1,000,000–1,000,000 |
| cameraAltitude | CAMERA_ALTITUDE | 0 | 0–1 |
| rayleigh | RAYLEIGH | 1 | 0–8 |
| mie | MIE | 1 | 0–20 |
| anisotropy | G | 0.76 | −0.9–0.95 |
| rayleighHeightKm | RAYLEIGH_KM | 8 | 0.5–20 |
| mieHeightKm | MIE_KM | 1.2 | 0.05–10 |
