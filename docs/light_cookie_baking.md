# Bake a spot fixture into a flat cookie

Open a project. Select the meshes that should imprint the fixture pattern,
then Ctrl-click the spot light last so it becomes the primary selection.
Open **Inspector → Cookie (spot gobo) → Bake fixture cookie**.

- **Bake Selection** uses only explicitly selected mesh nodes. A group does
  not include its descendants. Leave the bulb, arms and room geometry out
  unless their silhouettes belong in the pattern.
- **Resolution** sets the square output size from 16 to 4096 texels.
  Start at 256. **Receiver (m)** is axial distance along the spot direction.
  A blocker on or beyond this plane contributes no shadow.
- **Softness (px)** sets the Gaussian filter radius from 0 to 32 output
  texels. Zero gives a hard silhouette. Double the radius when doubling
  resolution to keep the same apparent width.
- **Rebake Saved Meshes** resolves the last successful selection by UUID
  and uses the current controls and transforms. Inspect the thumbnail and
  save the tour to retain the recipe and cookie binding.

The editor generates a linear, clamp-edge, mipmapped RGBA8 texture under
`content/textures/fixture_<id>.texture` with a sibling PNG and metadata.
White transmits the light and black blocks it. A rebake refreshes the same
asset. Undoing a cookie assignment restores the previous binding. File
writes and recipe updates stay in place. Old recipes with custom paths
receive a new generated output on first bake to protect unrelated files.

## Capture and resolve

1. Resolve the spot and selected meshes from the live world. Transform
   retained vertices once into the runtime `SpotConeUV` basis. Missing
   inputs fail the whole bake. Opaque triangles are double-sided.
2. On request only, record one indexed depth-only draw. The vertex shader
   emits clip coordinates (x / tanOuter, y / tanOuter, near, z) with
   positive forward z. Reversed D32 uses a zero clear and greater test.
   The near plane is at most 0.1 mm. No fragment shader or BVH is needed.
3. After the frame submits, read back D32 once. The CPU reconstructs axial
   depth, normalizes by receiver distance and clamps to [0,1]. For nonzero
   softness, form the first two moments of both exp(10(z−1)) and −exp(−10z).
   Filter all four moments horizontally and vertically with clamped edges.
   Evaluate both one-sided variance bounds at the receiver and take the
   lower visibility. The hard mode compares depth directly.
4. Save opaque grayscale RGBA. The existing spot cookie sampler consumes
   the flat texture. Runtime lighting has no new passes or moment samples.

This is a fixed projection. The blur cannot vary with the actual receiver
or reproduce light transport through glass. Fine geometry below a pixel
may vanish. The synchronous readback, filter and import can pause the editor,
especially at 4096 where two float4 moment arrays alone use 512 MiB.
Point and directional lights have no fixture bake controls.

## Persistence

```tour
lightCookieBake -light "spot-uuid" -output "content/textures/fixture_0123456789abcdef0123456789abcdef.texture" -resolution 512 -softness 6 -distance 3 -occluder "shade-uuid" -occluder "reflector-uuid";
```

One recipe per light. Legacy sample and radius fields round-trip for
compatibility. Missing softness defaults to 4 pixels. The textureAsset
record imports the descriptor using the project-relative key, and
setLightAttr cookie binds that key independently of the recipe.

## Validation criteria

Build Editor, CookieResolveTests, LightCookieTests and TourTests with
Ninja and the project dependencies installed. Run the focused suite with
`ctest --test-dir <build> -R '^(cookie_resolve|light_cookie|tour)_tests$' --output-on-failure`.

On a Vulkan editor host, enable validation and check the following.

1. Aim a 45° half-angle spot down −Z. Place a 0.8 m square centered 2 m
   in front of it. Bake at 64, receiver 5 m, softness 0. Expect a black
   12 × 12 center, white corners and opaque alpha. Move the square toward
   +Y and confirm the imprint moves toward increasing V in the PNG and
   matches the projected pattern. Reverse winding and expect identical pixels.
2. Add an unselected blocker across the cone. The PNG must be unchanged.
   Include it in Bake Selection and verify its imprint. Move the receiver
   in front of both meshes and expect all white. Delete a saved mesh and
   verify rebake reports an error without changing the existing asset.
3. Compare softness 0, 4 and 12 on a wide edge. Expect binary coverage at
   zero and increasing transition widths, with distant white and black
   regions preserved. Repeat unchanged inputs and compare decoded pixels.
4. Save and reopen both imported and editor-created spots, rebake without
   reselecting meshes, then cook. Verify one recipe and texture import per
   output, stable GUID, updated thumbnail and visible cookie in the cooked app.
5. Inspect a frame capture. Expect one FixtureCookie draw on request,
   no fixture draw while idle, no validation errors and no runtime shader
   changes. Record first and repeat bake times separately at 256 and 1024.
