# Sun flares and depth of field

The HDR composite projects the directional sun and reads the scene and
bloom textures through the active source window. A bright visible core
drives a horizontal streak, three internal reflections and a halo.
Intensity falls near screen edges. Debug and calibration views skip the
effect. No extra pass or render target is needed.

The **Sun lens flare** slider lives under Bloom. The default intensity
is zero. Set `TOURMALINE_LENS_FLARE=1` for the island look. The range
is 0 to 4. Bloom and its optical lookup texture must be available.
Occlusion comes from visible HDR radiance at the sun. Clouds and trees
can dim it, and an unusually bright foreground object crossing the
same pixel can still trigger it.

`TOURMALINE_DOF=1` enables depth of field when the pass is available.
`TOURMALINE_DOF_FOCUS` and `TOURMALINE_DOF_RANGE` set the focus distance
and sharp half-range in metres. `TOURMALINE_DOF_RADIUS` limits the blur
radius in internal pixels. Explicit pass exclusions still apply.

## Texture license

The original two-row optical lookup artwork (spectral tint and aperture halo
profiles) in `engine/include/Engine/Rendergraph/lens_flare_tex.h` is dedicated
under [CC0 1.0 Universal](https://creativecommons.org/publicdomain/zero/1.0/).
No third-party artwork is incorporated. The engine and shader code retain
their existing MIT license.

## Validation

- Check the 136-byte tonemap push layout with sun UV at byte 128.
- Pan across the sun, behind trees, then past the viewport edge. Compare
  intensity 0 and 1. Check that the streak follows the sun and that
  occlusion and edge fading affect the ghosts as well.
- Check dark scenes, disabled bloom, clipped debug views and a stacked
  viewport. Check for bright edge contamination and nonfinite pixels.
- Validate a near subject and a distant landscape separately. Focusing
  a panoramic shot at the default eight metres blurs the landscape.
