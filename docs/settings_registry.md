# Session quality presets

Copy [config/settings.ini](../config/settings.ini) to the process working directory as
`settings.ini`, or set `TOURMALINE_SETTINGS` to a file path before starting the app or editor.
The example is opt-in. The registry reads once on attachment in the standalone app and once
at editor creation. Restart to pick up file edits. The editor never writes the file or
stores quality settings in a scene.

In the app, **N** advances the GI list, leaving every other group untouched. **Shift+N**
advances the quality list and selects all four groups, including GI. Both wrap. The next
entry after a selection outside a list is its first entry. Without a quality list, Shift+N
behaves like N. Without a GI list, N cycles the original ambient modes. R/F8 still inspect GI.
The log reports the selected base profile and GI preset. The editor Render settings
offer separate Quality preset and GI preset actions. Manual changes remain session edits.

## Composing a configuration

For example, add this section to the example and add `Laptop` to `quality_cycle` under
`[settings]`. Set `active = Laptop` to start there.

```ini
[quality.Laptop]
gi = Static
display = Fast
shadows = Short
reflections = Standard
```

All four references are required. Groups can be shared or declared later. A GI-only
file needs only a GI cycle and the named GI sections. Omitting `active` leaves startup
settings alone. Each group uses its own defaults for missing fields, so results do
not depend on the order in which you cycle. Other renderer fields stay untouched.

| Section | Keys and defaults |
| --- | --- |
| settings | active (quality name), quality_cycle and gi_cycle (comma-separated names) |
| gi.Name | source=auto, intensity=1 (0 to 2 for authored GI and sky), lightmaps=false, probes=true, volumes=true |
| display.Name | scale=1 (0.25 to 2) |
| shadows.Name | resolution=1024 (512, 1024, 2048 or 4096), distance=0 (automatic, up to 1200 m), contacts=false, ray_traced_sun=false |
| reflections.Name | steps=32 (1 to 128), refine=4 (0 to 8). These control SSR detail. Scene settings control SSR enablement. |

Use case-sensitive names, true/false booleans and one assignment per line. A semicolon
or hash begins a comment. Unknown keys, broken references, duplicate names or keys,
invalid numbers and empty list entries reject the entire file with a diagnostic.
A missing default file is silent. Explicit startup overrides still take precedence.

## GI policies

- **hybrid** requests one near live cascade when enabled. Valid baked DDGI pages
  still participate without ray queries, when the acceleration structure is unavailable,
  when near tracing is disabled, or outside live coverage. The existing shader blends
  valid samples over authored GI and sky. The renderer retains the sun and solar-key checks.
- **pages** uses the same fallback path and skips live DDGI. Other effects such as
  ray-traced shadows can still request an acceleration structure.
- **auto** uses the original automatic scene policy. **live** selects the original DDGI
  mode with two live cascades on supported devices and its existing non-RT fallback.
- **baked** isolates authored lighting without sky. **sky** and **off** keep the
  existing sky-only and direct-only behaviors.

## Smoke check

Start with the example on a scene with valid DDGI pages. Confirm Balanced starts on
Hybrid. Press Shift+N for High and check the directional tile changes to 2048 while
GI stays Hybrid. Press N through Live, Sky and Static and check the tile stays 2048.
In Static check that live DDGI tracing stops. In Hybrid disable near DDGI and verify
valid pages still light the scene. Repeat with no valid pages and check authored/sky
coverage. Inspect a changing sun to confirm stale static pages stay excluded.

## Shipping settings in a pak

Place the file under the project root, for example at `content/settings.ini`.
Add the following line inside the desired `[pak ...]` section of the project's
`.tourrecipe` and rebuild.

```text
include content/settings.ini
```

For direct cooking, add `--content-set content/settings.ini` to an existing
scene cook with the project root as the VFS root. A separate defaults pak
also works. From the repository root, using the example configuration:

```sh
pak.exe . --content-set config/settings.ini --out-pak defaults.pak --verify on
```

Launch the app with the scene pak and add `--pak defaults.pak` if you cooked
the settings separately. The cooker validates the registry before writing
it and checks the stored page again with `--verify on`. The source filename
must be exactly `settings.ini`. Only one is allowed per pak. It becomes a
Settings metadata page at `settings.ini` (kind 144) with no gameplay asset ID.

Project builds record a per-package digest of cook inputs in the generated
header metadata. Changing settings, world declarations, schema sources or
listed bake pages makes the affected package stale on the next `ids`
pass. Only a successful cook can restore its verified status. This applies
to a settings-only package too.
Ship the updated reader alongside these paks. Older readers reject unknown kinds.

The standalone app picks one complete registry before renderer attachment.

1. Unless `--no-vfs` is set, try `TOURMALINE_SETTINGS` if specified, otherwise
   try the working directory's `settings.ini`.
2. If the loose file is absent or invalid, try enabled pak providers in registry
   precedence order. The first valid settings page wins. Read and parse failures
   are logged. No extraction to disk is required.
3. With no valid source, keep engine defaults and the original ambient cycle.

Files replace one another as a whole. Use `--no-vfs` to test the packaged
defaults even when an environment override is set. The authoring editor
continues to read loose settings.
