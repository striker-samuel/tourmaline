# Preserve the last good import, shader and DDGI bake on write failure

Should Tourmaline require every persistent output to remain usable after a failed update? I propose three independent fixes, starting with shader reload. Keep each format and consumer API compatible where possible.

This proposal uses [master at 4ffe6677](https://github.com/striker-samuel/tourmaline/tree/4ffe6677142a96bc53d16ed8fef0a546bb71c841) as its baseline. Each numbered section describes a separate implementation PR. The checkboxes are acceptance criteria for those changes. The implementation notes below record validation separately.

## 1. Preserve shader installation errors

**Implemented.** Shader reload now uses `tour::io::StagedOutput` with
exclusive sibling creation, checked close and one rename. There is no
copy over the live file. The directory regression reproduced against the
old watcher on Windows (34 of 35 checks passed). After the change all 40
checks passed in `shader_hot_reload_tests` on Windows. The open MSVC
reader prevented replacement and the previous bytes remained intact.
Run the same suite on Linux for the portable cases.

[shader_hot_reload.cpp L145-170](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/engine/src/Utils/shader_hot_reload.cpp#L145-L170) reuses the copy error variable for temporary-file cleanup. A successful removal can erase the failure. In an isolated C++20 run of WriteAtomic with a directory occupying the destination, the helper returned true with an empty diagnostic and no installed shader.

Check close before replacement. Use a sibling temporary file and an atomic replacement operation supported on the target platform. On failure, preserve the original error and the prior shader. Never overwrite the live file through a partial copy. Report cleanup errors separately.

- [x] Reproduce the directory case in shader_hot_reload_tests. Require false, a diagnostic naming the destination and an unchanged directory.
- [x] Inject a replacement failure over an existing valid shader. Successful cleanup must leave the original bytes intact and report failure to the watcher.
- [x] Exercise close failure and successful replacement. Verify identical recompilation skips installation.
- [x] Both Linux and Windows passed `shader_hot_reload_tests` in
  [the cross-platform run](https://github.com/striker-samuel/tourmaline/actions/runs/52321547262).
  With an MSVC reader denying delete sharing, installation failed. The watcher
  identified the destination, the original SPIR-V bytes survived and no temporary
  file remained.

**Separate decision.** [shader_hot_reload.cpp L270-296](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/engine/src/Utils/shader_hot_reload.cpp#L270-L296) explicitly allows earlier variants to land before a later failure. Keep that behavior in the first fix. For a subsequent all-or-nothing variant change, fail the last variant and verify all prior files and the active program still reference the old generation.

## 2. Make model reimport recoverable

**Implemented.** In-process imports serialize by family. Each attempt
uses a private staging directory. A short lock protects registry updates
across families. The previous registry-failure fixture failed three
checks, including recovery of the original animation. The updated
Windows pipeline suite passed 539 checks and the end-to-end project
suite passed 69. The rollback test restores the file using the exact
backup path in the diagnostic and then repeats the import. These tests
cover reported I/O errors within one process.

[import_pipeline.cpp L580-640](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/tools/project_pipeline/src/import_pipeline.cpp#L580-L640) removes live derived files before moving replacements and updating the registry. A failed move or registry write can leave a mixed family. The cue test at [test_project_pipeline.cpp L390-411](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/tests/test_project_pipeline.cpp#L390-L411) checks an earlier validation failure. It does not exercise a failure halfway through installation.

Use unique staging directories and serialize publication per family. Build an explicit inventory of owned files, preserve authored files and back up changed or deleted entries before installation. Include the registry row in recovery. Consider the reverse-order rollback in [project_catalog.cpp L2158-2201](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/tools/project_pipeline/src/project_catalog.cpp#L2158-L2201). Keep backups and report their path if rollback itself fails.

- [x] Import a model with two clips, authored cues, a nested texture dependency and an unrelated authored file. Record relative paths, file bytes, GUIDs and registry values.
- [x] Fail the first move, a middle move plus its copy fallback, and the registry update in separate runs. Require failure and equality with the recorded state after each run.
- [x] Fail a rollback operation. Require an actionable diagnostic and recoverable backups. A subsequent retry must complete after recovery.
- [x] Successful reimport removes obsolete owned outputs, preserves unrelated files and cue identity, and passes project_pipeline_tests and project_e2e_tests.

This scope covers reported I/O errors. Crash recovery after process termination would require a durable journal or generation pointer and separate tests.

## 3. Distinguish a visible GI page from a saved bake

**Implemented.** With a file blocking the output directory the original
fixed-light Vulkan run exited successfully. Both updated auto-bakers
returned failure and retained the blocking file. In fresh directories
the same scene baked four fixed-light pages and four solar pages with
ten keys each. Pak verified both outputs. A cold launch of each package
loaded all four pages. Changing the scene name rejected the fingerprints.
The runs used 3840 × 2160 output, 2880 × 1620 internal rendering and
bilinear scaling. The fault tests passed on Windows in Debug and Release.
See [DDGI baking](ddgi_interactive_baking.md) for reproduction steps.

[WorldRenderer.cpp L5696-5738](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/engine/src/Renderer/WorldRenderer.cpp#L5696-L5738) checks several disk failures only for solar pages. The queue records success before persistence at [WorldRenderer.cpp L5840-5858](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/engine/src/Renderer/WorldRenderer.cpp#L5840-L5858). A user can see lighting in memory while the next cook reads missing or stale data.

Keep runtime-only baking valid. When an output directory is requested, track disk completion separately. Stage page bytes and publish the manifest last. Preserve the old page as well as the old manifest when replacing the same page name. Propagate a failed save to editor feedback and automated bake callers. Keep the existing renderer ownership model.

- [x] For both solar and ordinary bakes, inject directory creation, page close and manifest replacement failures. No failed save may be reported as durable success.
- [x] Start with a valid bake, overwrite an existing page and fail the manifest commit. Reopen from disk and verify the prior generation byte for byte.
- [x] Retry successfully and load every page named by the manifest. Verify the no-output-directory path performs no disk writes.
- [x] Extend ddgi_bake_page_tests and editor_bake_feedback_tests. Include a real bake and reload on a Vulkan-capable machine. Coordinate with #508 only where the same renderer code changes.

## Review evidence

For each implementation, attach the failing test before the fix, passing results after it, and the observed on-disk state. Prefer a deterministic filesystem failure hook in tests over assumptions about host permissions.
