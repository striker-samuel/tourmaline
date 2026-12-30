# Protect editor round trips and consolidate shared cooking logic

Should editor persistence and Cook/Pak parity be tested before expanding frontend and tooling features? I propose four changes with small review surfaces, beginning with a broken diagnostic.

This proposal uses [master at 4ffe6677](https://github.com/striker-samuel/tourmaline/tree/4ffe6677142a96bc53d16ed8fef0a546bb71c841) as its baseline. Each numbered section describes a separate implementation PR. The checkboxes are acceptance criteria for those changes. Checked items below record subsequent implementation and validation.

## 1. Exercise texture retirement at the intended point in the frame

[RenderSettingsUi.cpp L3759-3786](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/app/src/RenderSettingsUi.cpp#L3759-L3786) advances one block-local static. [RenderSettingsUi.cpp L4101-4111](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/app/src/RenderSettingsUi.cpp#L4101-L4111) checks a different static that never reaches stage two. An isolated 30-frame C++20 run with a mock texture and TOURMALINE_TEXVIEW_REPRO=1 opened the viewer and selected a texture, but recorded zero drops.

Use one per-viewer replay state. Run selection before preview construction and drop the selection after preview construction, before submission. Keep normal user interaction unchanged.

- [x] In a deterministic fixture with a texture available, observe one open, one selection and exactly one drop at the configured frame plus eight. Repeat in a second viewer in the same process.
- [x] With the variable unset, observe no synthetic actions. Report a skipped reproduction explicitly if no texture is available.
- [x] On Vulkan hardware, capture the event order and verify deferred descriptor retirement through the last referencing submission. Run retirement_fuzz_tests and check validation output. The isolated test alone cannot establish GPU safety.

The per-viewer replay is armed once from `TOURMALINE_TEXVIEW_REPRO=N`.
Use a scene with a resident texture and leave at least 14 frames after N.
The trace includes the queued descriptor's last draw and its deferred release.
Closing the last window now drains pending releases on empty UI passes too.
On Windows with Vulkan synchronization validation, start 3 selected at 5,
dropped before submission at 11, drew six indices at UI tick 11 and freed
at tick 15. Start 1 drew at 9 and freed at 13. An unset run was silent.
There were no validation errors or synchronization hazards. The separate
unused fragment output warning also occurred in the unset control.
`runconfig_tests` covers two independent viewers and a missing preview.
Both it and `retirement_fuzz_tests` passed.

## 2. Make command persistence explicit

[editor_commands.cpp L6073-6077](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/editor/src/editor_commands.cpp#L6073-L6077) logs and skips an unmapped history command. [editor_commands.cpp L7352-7362](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/editor/src/editor_commands.cpp#L7352-L7362) deliberately preserves unresolved document commands. New edit verbs can therefore be hard to distinguish from intentionally transient actions.

Classify each verb as persisted, transient or represented by another document operation. Keep existing special cases for created children and grouped terrain strokes. For a required conversion failure, preserve the previous document, report the offending command and retain unsaved state. Share the classification with new frontends such as #233.

- [x] A new unclassified verb fails a coverage test. Every persisted verb has a round-trip fixture or a documented fixture group.
- [x] Exercise rename, reparent, duplicate camera, terrain strokes, undo/redo and unresolved UUIDs. Save, reload and compare semantic scene state and ordered operations. Verify cooked replay for supported verbs.
- [x] Force a required conversion failure. Check the original file bytes, dirty flag and recovery behavior. Intentional transient commands should still save cleanly.
- [x] Run tour_tests and add an editor-level conversion test that executes the actual save/load path.

`DescribeEdit` in `editor/src/editor_commands.h` supplies the label and policy.
The table must cover each enum ordinal exactly once. No current verb is
unconditionally transient. A gesture expands into component edits. A local
creation owns its live parent, a reference owns its visibility and the scene
terrain owns the accumulated height edits. Deleting a local creation removes
its row and dependent edits. An unmapped imported target is a save error.
Commands that arrived unresolved stay in the document for a later replay.
The editor and cooker now use the same logical target resolver.

| Fixture group | Edits covered |
| --- | --- |
| `editor_persistence_tests` | Repeated rename, parenting, transform gestures, creation and deletion, duplicated camera lens, grouped terrain dabs, missing UUIDs, autosave failure and recovery |
| `tour_tests` hierarchy and materials | Transform precision, source references, identity, parenting, material assignment and properties, vertex colors, visibility, bake, dither and static flags |
| `tour_tests` scene objects | Light, GI volume, cubemap, camera, audio source and room creation and properties, sound slots and terrain |
| `tour_tests` component and settings records | Physics bodies, trigger volumes, GI and room attachments, component edits and export settings |

`EditorPersistenceTests` links the same `EditorCore` objects as `Editor`.
The fixture uses CPU world pages and its own temporary recovery directory.
Run `ctest -R "^(tour|editor_persistence)_tests$" --output-on-failure`.

## 3. Share manifest inspection between Cook and Pak

The audit found a 557-line matching run after trimming whitespace in [main.cpp L1395-1951](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/tools/cook/src/main.cpp#L1395-L1951) and [main.cpp L756-1312](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/tools/pak_cooker/main.cpp#L756-L1312), including DumpManifestFromPak. Counting includes comments and blank lines. Changes to package inspection can drift between executables.

Start with the common manifest formatter and reader traversal. Keep CLI flags, exit codes and application-specific reporting in the respective executables. Avoid combining all cooking services in one change. Preserve room for the separate metadata query proposal in #507.

- [x] Capture each CLI's current stdout, stderr and exit status for a small valid package, a multi-scene package, node details and malformed input.
- [x] Compare each CLI against its own baseline after extraction. Document any intentionally variable fields. Ensure package inputs remain unchanged.
- [x] Build Cook, Pak, CookLib, PakLib and Editor. Check there is one shared manifest formatter and no new dependency from engine to tooling.

`Cook`, `CookLib`, `Pak` and `PakLib` privately link the same
`tourmaline_manifest` static library. It consumes the engine reader and
writes to the calling tool's output stream. Pak requests matrix columns
for pinpoint queries. Each CLI retains its own summary, flags and exit
handling. Physical camera and digested texture decoding are now shared.

Windows Ninja Release built all four targets and Editor. Each executable
matched its own pre-extraction stdout, stderr and status byte for byte
with a single Knight scene, Knight plus Guard, the latter with
`--dump-node 1 --dump-node 8` and a 45-byte truncated package.
The first three exited 0 and the truncated package exited 1. Input
hashes were unchanged. No fields were masked in the comparison.
These fixtures did not exercise the previously divergent physical
camera or digested texture paths. The old mesh cursor also reported
valid meshes as truncated in both baselines.

A separate follow-up reads the serialized shadow-only flag before the
lightmap fields. Only the four previously misreported mesh rows changed
in each valid fixture. The remaining lines, errors, statuses and input
hashes still matched. `asset_tests` exercises both output modes on a
freshly serialized two-scene package.

## 4. Share asset metadata interpretation

[assetdb.cpp L70-100](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/tools/artifact_cache/src/assetdb.cpp#L70-L100) reads importer manifest sidecars independently to keep artifact_cache independent of source_import. Divergent interpretations can cause a rescan to assign identities differently from import.

Extract only the sidecar schema and parsing logic into a dependency-light module. Keep SQLite writes, source conversion and registry policy with their current owners.

- [x] Compare importer and rescan results for geometry, multiple materials, animation clips, names with spaces and older supported sidecars. Require matching GUIDs and relative paths.
- [x] Exercise malformed rows and duplicate identities. Specify the diagnostic and confirm a failed scan cannot silently replace a valid identity.
- [x] Run project_pipeline_tests and project_e2e_tests. Verify artifact_cache still builds without linking source_import.

Both tools now use the standard-library-only reader in
`tools/common/import_manifest.h`. The two libraries consume the header
privately. The Ninja dependency list for `artifact_cache` still has no
`source_import` dependency. Registry policy and conversion stay separate.

Before the change, `TestManifestRescan` lost the numbered geometry
parts and split filenames at spaces. The same fixture now matches all
six derived files across two families, including an older `mesh=` row.
A malformed entry reports its line and, on rescan, its sidecar path.
Two live files claiming the same identity report both paths. Discovery
precedes a single transaction. A fixture aborts the second insert,
checks that neither row exists, retries, then verifies an unchanged
rescan performs no writes. Missing outputs remain eligible for a later
scan. Cache, importer, asset operations, assets, tour, editor persistence,
pipeline and end-to-end project tests passed on Windows.

## Rollout

Land the diagnostic independently. Establish editor fixtures and CLI baselines before changing production paths. For each extraction, include before/after fixture results and the affected target dependency list. Defer any file-format change to its own review.
