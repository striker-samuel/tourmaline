# Tileable rock sheets

Use `tools/rock_sheet.py` to combine a measured color patch from a larger scan with a tileable detail set. The result uses one UV set. The tool balances the color channels around a neutral value for use with vertex tints and darkens cavities slightly. It requires Python, NumPy and OpenCV.

## Example

A detail tile covers 1 metre. For a 2 metre sheet, choose two repeats on each axis. A 2.5 metre square crop leaves 50 cm for blending opposite edges. A 2048 pixel output then has 1024 texels per metre in the projection plane.

```sh
python tools/rock_sheet.py --macro wall.png --macro-uv 0.1 0.1 0.9 0.9 --macro-metres 2.5 --albedo slab.png --normal normal.png --normal-y up --ao ao.png --roughness roughness.png --detail-metres 1 --repeats 2 --size 2048 --output out/rock/wall
```

- Measure the selected crop on the source mesh. Pick one contiguous, consistently scaled square patch with no chart boundaries. UV corners use image coordinates from the top left. Omitting `--macro-uv` selects the entire image. `--macro-metres` measures the crop before edge blending.
- Use `--macro-weight` to control the contribution of the large-scale pattern to albedo after mean normalisation. The default is 0.34. A larger weight retains more of the original veins and lichen. Check the result in both direct sun and shade. The setting leaves the measured normal, roughness and occlusion maps unchanged.
- Use matching square 8-bit detail maps. Color is sRGB. Supply scalar roughness and ambient occlusion as separate greyscale images. Use `--normal-y up` for OpenGL or `--normal-y down` for DirectX. Output normals always use positive Y up.
- The sheet spans `detail-metres × repeats`. The macro crop must extend beyond that span by at least two output texels and at most one full period. The size must be divisible by the number of repeats. All detail channels share the same two sample offsets, weighted by the atlas pattern.

The example writes `wall.png` (sRGB), `wall_normal.png` (linear tangent space) and `wall_arm.png` (linear RGB containing AO, roughness and zero metallic). Choose a fresh output stem. Apply one UV repeat per 2 metres in this example. The Python entry point `bake_sheet` accepts and returns OpenCV arrays in BGR order. No source assets are included.

## Use a measured sheet on an island outcrop

Write the maps to a new key in the local library, for example
`--output library/sources/ridge_granite/ridge_granite`. Keep the generated
`ridge_granite.rocksheet` file with the three PNGs. The sidecar records
the repeat in metres. A crag landmark can use that key directly.

```json
{"landmarks": [["crag", 165.4, -8.2, 4.3, 0.46, -0.74, "ridge_granite"]]}
```

This example places a 4.3 m wide outcrop 165.4 m along a road, 8.2 m to
its left. The height is 46 percent of its width and the turn is in
radians. The projection preserves scale across size variants. Tilt
reduces density along the steepest slant. Check that slant in
`tools/island_texels.py` from the closest walking position.

Append a shape name after the material key to build a fractured outcrop.
Choose `crown` for a broken crest, `ledge` for a tilted shelf, `block` for
a broad face or `slab` for a low plate. For example, give the largest
piece a tilted face and carry its line into a lower split slab.

```json
{"landmarks": [
  ["crag", 165.4, -8.2, 4.3, 0.46, -0.74, "ridge_granite", "ledge"],
  ["crag", 168.2, -7.5, 1.8, 0.26, -0.66, "ridge_granite", "slab"]
]}
```

The cook fits the base to the local ground and considers other fractured
outcrops with centres within 8 m when shading contacts. Without a shape
name the cook builds a continuous weathered ledge.

The optional `blade(..., runoff=True)` step adds vertex colour variation
to large closed meshes. It refines exposed triangles and follows water
from the top of the rock down through the joints. Use `apply_runoff`
with `subdivide=False` on an already dense mesh.
