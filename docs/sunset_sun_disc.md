# Green band on the sunset sun disc

![Sunset over forested hills with a green band along the bottom of the sun](images/sunset-sun-disc.webp)

In this 1045 × 840 capture, the center of the disc is nearly white and the lower edge turns green against a peach sky. Decoded RGB at (684, 280) is (255, 255, 253). At (684, 322) it is (189, 223, 182). Coordinates start at the upper left. These are display colors. The scene settings and original HDR values are unknown.

## Why check cloud haze first?

The [sky pass](../engine/shaders/sky.frag.hlsl) clamps each channel to 65504 before storing the sky in RGBA16F. The [volumetric composite](../engine/shaders/volumetric_composite.frag.hlsl) evaluates the direct disc again. [CloudBank](../engine/shaders/cloud_layers.hlsli) uses `max(hdr - sunDisc, 0.)` to estimate diffuse sky for haze. This keeps the sun from shining through opaque clouds.

If red clips during storage, subtracting the full red disc value can erase diffuse red from the haze. For example, a diffuse sky of (800, 600, 400) plus a disc of (66000, 30000, 8000) stores as (65504, 30592, 8400) in half precision. Subtraction gives (0, 592, 400). This illustrates a possible bias in the haze term alone. The final pixel also includes transmitted sky and cloud lighting.

## How to check the hypothesis

1. Freeze time, camera, exposure and cloud motion. Compare the same view with clouds enabled and disabled.
2. At the green band and just above it, inspect sky RGB before storage, the sampled HDR value, the recomputed disc and the haze residual. If red stays below 65504 before storage, rule out red clipping there. Check for differences between the sky and composite rays.
3. Compare against a debug build that supplies diffuse sky directly to haze while keeping the disc in the transmitted background. Check that dense clouds still occlude the sun.
4. If the band first appears after tone mapping, compare GT7 and ACES at fixed exposure with the grading LUT disabled.
