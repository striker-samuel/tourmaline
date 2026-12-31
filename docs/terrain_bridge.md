# Terrain bridge for Gaea, Houdini and bitmap editors

Use the terrain bridge to sculpt or paint across source tile boundaries.
It needs Python 3.10+, NumPy and Pillow. Set `TOURMALINE_PYTHON` to the
interpreter executable if the default interpreter lacks these packages.

## Editor workflow

1. Open a scene with registered terrain. Choose **Exchange** on the
   World Map, Sculpt or Channels toolbar. Save channel edits and reset any
   pending grid resize first.
2. Export 16-bit PNG or select **Float TIFF in metres**. Choose **Include
   four masks** for the material and coverage planes and **Flip Z** for a
   high-Z first row. The editor exports the entire saved grid asynchronously.
3. On Windows choose **Open in Photoshop CS6** for the exported height map.
   Save back to that file with its original bit depth. Choose TIFF with
   no compression when editing in metres. Use **Copy path** for other
   applications or the separate mask images. The files are in
   `.tourmaline/terrain-exchange/<id>` under the project. Keep the manifest
   and map dimensions intact while editing. For an existing exchange, use
   **Choose folder** to select its directory.
4. **Open in Photoshop CS6** turns on **Correct Photoshop CS6 rounding**
   for PNG heights. Select it manually when picking an existing CS6 exchange.
   Leave it off for tools that preserve full 16-bit values. Changing the option
   invalidates the previous review.
5. Click **Review changes** and check the tile and sample counts. After
   further DCC edits, review again. **Create scene copy** verifies the
   reviewed samples before publishing new terrain and scene assets.
6. Save any pending scene edits, then use **Open scene copy** to inspect
   the result. The copied scene has the sculpt overrides from the moment
   you requested the copy. These still take precedence over edited heights.

The original scene, original terrain and exchange baseline stay intact.
Keep a separate backup of work in progress outside the project cache.
Large maps beyond the atlas limit can use the CLI region option.

### Photoshop CS6 precision

The 16-bit grayscale PNG path in Photoshop CS6 stores 32,769 levels internally.
In a ramp of all 65,536 values, odd heights below 32,768 rounded up one step
and even heights above 32,768 rounded down one step. The bridge restores the
original height only when the returned value equals this exact conversion.
An intentional edit to that same value is indistinguishable from rounding.
Use the normal import for exact values or a float TIFF workflow in metres.
The correction leaves masks alone. It never writes to the Photoshop document.

For a CS6 PNG, add `--photoshop` to the CLI import command on both review
and apply. Each review covers the source tiles, returned data and conversion
mode. If a source tile also changed, export again to avoid overwriting it.

## Command line with in-place updates

Save your work, close the terrain in the editor and commit or back up your
source. Use the directory containing **terrain.meta**, **h_XX_ZZ.png** and
**m_XX_ZZ.png**. Pick a new exchange directory outside the project. From
the repository root, run

```sh
python -m pip install numpy "Pillow>=10"
python tools/terrain_bridge.py export content/terrain_src ../valley-edit
```

Open the images in your DCC as **linear data**. Keep the original file names,
dimensions, bit depths and orientation. Disable color transforms, automatic
level stretching, dithering, premultiplication and resampling. Leave
`terrain-bridge.json` alongside the images. It records the world transform,
grid, channel depths and last synchronized samples as per-tile hashes.

| Image | Value | How to edit |
|---|---|---|
| height.png | 16-bit unsigned grayscale | Black is baseY, white is baseY + range |
| blend.png | 8-bit mask R | Default surface blend |
| attribute_g.png | 8-bit mask G | Material-specific attribute |
| attribute_b.png | 8-bit mask B | Material-specific attribute |
| coverage.png | 8-bit mask A | 0 opens a hole, 255 is solid |

For example, save a new heightmap and paint a hole in coverage. Preview the
affected tiles and pixel counts, then apply those two layers only.

```sh
python tools/terrain_bridge.py import content/terrain_src ../valley-edit --layers height coverage --dry-run
python tools/terrain_bridge.py import content/terrain_src ../valley-edit --layers height coverage
```

Omit `--layers` to process all exported maps. Repeat the edit and import cycle
with the same folder. An unchanged import writes no tiles. Reopen the terrain
and recook any deployed packages to see the result.

**Scope.** This edits the saved base PNGs. Scene sculpt overrides in a
`.tour` and ecotope paint may still override those pixels at load or cook time.
The bridge leaves these layers, placement, rivers, asset IDs, terrain.meta
and the reserved height B/A bytes intact. It does not read cooked packages.

## Matching your DCC

- **Gaea or a grayscale editor** — use height.png as a normalized height
  input. Set the horizontal extent to the exported width times metres per
  pixel, and the vertical span to `range`. Keep the same elevation reference
  on output. Save a single-channel 16-bit PNG. A conversion to RGB or 8 bits
  will fail validation.
- **Houdini or another heightfield tool** — for absolute Y values, start with
  `python tools/terrain_bridge.py export content/terrain_src ../valley-y --metres`.
  Load height.tif as a single float32 plane in metres, without normalization.
  Export a single-page float32 grayscale TIFF over the same footprint.
  The importer rounds to the nearest source sample and rejects non-finite
  values and elevations outside the representable range. Masks stay PNG.
- **Orientation** — columns increase along +X and rows along +Z. Add
  `--flip-z` on export if the top of your image should face +Z. The bridge
  reverses that choice during import. Check an asymmetric landmark first.

Every sample is cell-centred. For pixel (i, j), use the layer's `min_x`,
`min_z`, `width` and pitch `p = metres_per_pixel` from the manifest.
X = min_x + (i + 0.5) × p and Z = min_z + (j + 0.5) × p.
With `--flip-z`, replace j by width − 1 − j. For PNG heights,
Y = baseY + range × sample / 65535. Height and mask grids can have
different dimensions over the same area. Source resolution stays full even
when a lower cook resolution is configured.

## Large terrains and recovery

For a 1024 m square starting 1024 m east of the low X/Z corner, on a terrain
with 1024 m height tiles and 256 m mask blocks, use

```sh
python tools/terrain_bridge.py export content/terrain_src ../east --region 1024 0 1024 --layers height blend
```

The three numbers are X offset, Z offset and side length in metres.
The region must align with every selected grid. Each map is limited to
10240 pixels per side. Use smaller regions or fewer layers to reduce memory.

The bridge compares each edited tile channel with its previous baseline.
Edits to other channels or tiles survive. If both sides changed the same
channel in one tile, import stops. Export to a fresh folder and reconcile
the two images there. A changed terrain.meta also requires a fresh export.
Avoid simultaneous writers, including another bridge process.

Imports stage and decode-check changed tiles before replacing them.
Each successful change reports a `backup-*` directory in the exchange folder.
It contains the previous source PNGs and manifest. If a replacement fails,
the bridge attempts to roll back. A power loss can interrupt a multi-file
update. To undo or recover, restore the backed-up PNGs to the source directory
and the matching manifest to the exchange folder. Restore multiple batches
in reverse order. Your DCC images remain edited.
