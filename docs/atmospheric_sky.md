# Runtime atmospheric sky

The visible skydome uses a spherical, Earth-like, single-scattering model in
`engine/shaders/atmosphere.hlsli`: exponential Rayleigh (8 km) and Mie (1.2 km)
density profiles, normalized Rayleigh and Henyey–Greenstein phase functions,
Beer–Lambert extinction along the view and sun paths, and planet-shadow
occlusion of the sun. Twelve quadratically spaced view samples and an analytic
approximation to the exponential light column avoid a nested raymarch. The
direct solar image uses the same extinction in the dome and probe debug ball.

Existing controls are retained: sun direction, color, intensity and disc radius;
sky intensity and zenith color (a creative tint relative to the default
SceneEnv color); ground color, sky enable and authored fog/horizon blending.
Disabling the sun disc hides the direct image, not its atmospheric halo.
A zero sun intensity removes atmospheric in-scattering. Colors stay in linear
pre-exposure HDR and are tonemapped by the existing renderer.

The model is deliberately ground-based (fixed observer 2 m above sea level,
Y-up) and assumes a flat-world ground-color fallback below the horizon. There
is no ozone absorption, multiple scattering, aerial perspective on geometry,
or terrain shadowing. Analytic material IBL, material preview and baked
GI/cubemap capture remain on their existing gradient, so they will not
automatically reproduce the new dome's directional/sunset radiance. No scene
format, GPU layout, descriptor, or render graph changes are required.

## Visual and performance verification

- Rotate the sun through noon, horizon and below the horizon: expect blue
  clear sky, a forward aerosol halo, reddening at grazing angles, and gradual
  loss of directly illuminated air as the planet shadows it.
- Toggle the disc, change its radius, then compare the direct solar image
  in the probe debug sphere against the dome.
- Test sky intensity zero, sun intensity zero, the ground transition,
  authored fog on/off, and both normal and MSAA rendering.
- Compare a sky-heavy view before/after with the repository's performance
  harness. The fullscreen sky has more ALU than the old gradient; the
  fixed sample count bounds the cost, but a GPU measurement is necessary.
