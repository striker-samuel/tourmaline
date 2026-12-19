# Dual-lobe GGX for skin

Enable **Skin dual-lobe GGX** on a lit material or set `skinDualLobe=1`
in its .material file. For glTF, add
`"SMVK_materials_skinDualLobe": {"enabled": true}` to the material extensions.
The default is off. Cloth sheen takes priority when both flags are set.

Start with metallic 0 and roughness 0.32. Under a moving point light,
look for a tight highlight over a softer reflection. Lower roughness for
oily areas. Both lobes respond to the roughness map and normal variance.

Sun and Forward+ point and spot lights use 25% of the original GGX response
and 75% of a broader GGX response. The broad width is
`min(1, (r^4 + 0.55^4)^(1/4))` for filtered perceptual roughness r.
Each lobe uses its own Smith visibility. They share the original Fresnel
term and diffuse energy split. At roughness 1 the lobes coincide.

The flag occupies bit 2 of emissiveFactor.w. No GPU layout change is needed.
Far shading with specular disabled skips the effect. Environment reflections
and GI keep their original roughness. Diffuse subsurface shading remains
a separate translucency setting.
