# A reversible transition from .tour commands to .scene databases

**Decision requested** — Approve an opt-in pilot for top-level authoring scenes.
Keep text as the default. Make an existing scene usable in one conversion
without reimporting geometry, rewriting prefab IDs or changing the cooked format.
Switch the default only after measuring the complete edit, save, reopen and cook
cycle. The first prototype passes the lossless conversion check and misses the
large-scene full-save target.

## Why change now?

A scene has two jobs. It records what the author meant, and it supplies the
ordered operations that build a world. The second job is already shared.
[BuildWorldFromDoc](../tools/source_import/src/tour_world.cpp) binds references,
imports assets and applies the commands for the offline tools. Keep that contract
while improving the first job.

Three concrete failure modes motivate the transition.

1. **A feature can ship without a complete persistence path.** The
   [parser and writer](../engine/src/Asset/tour.cpp) have separate branches for
   each family. The GI volume parser documents a previous gap around
   `spacinglow`, `spacinghigh` and `optlayout`. A new attribute can appear in
   the editor, save successfully and then fail on reopen. SQLite alone cannot
   repair this. Require a feature-owned persistence test with each new field.
2. **Ordering is part of the data.** A light's `-ref 0` means the first light
   creation in its family. Overrides have precedence, and direct assignments
   can supersede them. Sorting by name or reducing each property to its last
   value can silently change the world. Migrate original order before attempting
   to normalize any commands.
3. **Small questions currently have a large input.** Discovering references,
   finding a setting or editing one emitter should not require decoding every
   terrain sample. A database can index those questions and commit related
   changes together. It also incurs real overhead on small files and sequential
   scans. Keep SQL off the render path.

The sample [game scene](../samples/04_project_game/project/content/scenes/game.tour)
illustrates all three concerns. Its audio attributes target a creation ordinal.
The quoted metadata contains repeated semicolons. A migration must preserve those
literal values, including old artifacts, until a separate reviewed repair can
distinguish them from intentional punctuation.

## Options and trade-offs

| Approach | What it buys | What it costs |
| --- | --- | --- |
| Keep text and add field tests | Easiest review, fastest raw reads, lowest migration cost | No transactional partial updates or durable indexes |
| Text plus a disposable index | Fast searches while preserving Git diffs | Must detect stale indexes, still rewrites the source |
| One SQLite file per scene | Local transactions, indexed reads and independent migration | Binary review, larger small files and one writer per file |
| Project-wide authoring database | Cross-scene queries | Coupled failure, locking, checkout and rollback across unrelated scenes |

Choose per-scene storage for the pilot. If incremental editing does not pay for
the extra complexity, keep text plus a rebuildable index. Keep project asset
identity in the asset catalog and page history in the [world repository](world_repository.md).
A scene should be portable without either database being copied into it.

## What the pilot actually implements

The [storage adapter](../engine/src/Asset/scene_database.cpp) uses SQLite
application ID `0x5453434e` and user version 1. One ordered row holds each physical
line. The primary key is a sequence position, never a node ID. The line retains
a possible carriage return. A separate ending preserves a missing final newline.
The generated verb and its index follow SQL edits automatically. Comments and
blank lines stay in place. Referenced geometry, textures and audio stay external.

```sql
SELECT position, line FROM records
WHERE verb IN ('reference', 'source', 'addAudioSound')
ORDER BY position;
```

[SaveTour and LoadTour](../engine/src/Asset/tour.cpp) share the existing serializer
and parser. A save replaces the records in one transaction. Reads reconstruct
the text in order. The editor can open a top-level database, save with an explicit
`.scene` suffix and keep that suffix on numbered saves. Text remains available.
A [sample database](../tests/fixtures/game.scene) is included for SQL inspection.
The [converter](../tools/tourscene/main.cpp) copies records without invoking the
semantic parser. It rejects existing destinations and verifies the packed bytes.

**Important boundary** — Lossless conversion does not imply lossless editor
resaves. The editor reconstructs a Doc, which can discard comments and skip
unknown commands. Do not edit the only copy of a newer scene with an older
editor. A database full of command lines is a migration bridge. It still pays
the parse cost, and its index cannot answer typed property queries.

## Fast path for an existing project

Start with one leaf scene in a clean checkout. Build the `tourscene` target with
tools enabled. Run from the repository root with the executable on PATH.

```sh
tourscene samples/04_project_game/project/content/scenes/game.tour game.scene
tourscene game.scene roundtrip.tour
cmp samples/04_project_game/project/content/scenes/game.tour roundtrip.tour
python tools/tourscene/test_conversion.py tourscene-path
```

Replace `tourscene-path` with the built executable path. On Windows use
`fc.exe /b` for the binary comparison. The first command makes a standalone
database. To resolve relative assets in the editor, put the candidate beside
its source in a disposable project checkout. Do not register both as the same
asset. A changed output requires a fresh destination.

For a production migration, implement these steps before bulk conversion.

1. **Inventory first.** Record the project-relative path, asset GUID, content
   hash, source version, references, unrecognized verbs and parser diagnostics.
   Follow nested prefab and variant edges. Quarantine missing dependencies,
   cycles, unknown required features and ambiguous identities.
2. **Stage beside the source.** Convert independent files concurrently with
   bounded workers. Use one transaction per file and one prepared insert per
   stream. Cache successful checks by source hash and schema version. Resume
   only if both still match. Leave the live catalog untouched during staging.
3. **Verify before publishing.** Reopen with a fresh connection, run integrity
   checks, compare the raw export and evaluate both inputs through the same
   importer. Write a manifest with old and new paths, hashes, GUIDs and results.
   Abort if the source changed during conversion.
4. **Publish by dependency group.** Switch the project mapping once all readers
   understand the new representation. Preserve the existing GUID and relative
   asset resolution. Use one authoritative file for each scene. A crash before
   the mapping switch must leave all old paths valid.
5. **Roll back safely.** Before any new edits, revert the mapping to the saved
   manifest. After edits, freeze writes, save the database, export to a fresh
   text path, validate the edited world, then switch back. If a feature cannot
   be represented in text, keep the database and block downgrade. Never restore
   a stale original over newer work.

## How to get faster after the bridge

- **Stop rewriting clean rows first.** Give authored records stable IDs separate
  from replay order. Group creation and dependent changes in one transaction.
  Use a scene generation to reject a stale writer. Reordering a creation must
  update its dependent ordinals in the same commit or fail. Only mark the editor
  clean after commit. Measure dirty records, pages written and time on the UI thread.
- **Move hot data by family.** Start with references, settings and audio emitters.
  Store owner UUID, family, field identifier, field version and typed value.
  Keep authored order for operations whose precedence matters. Resolve ordinal
  links to stable owner identities while importing. Preserve an opaque original
  for unsupported fields. Make a field's codec responsible for defaults,
  validation, upgrade and text export. Never keep two writable copies.
- **Keep bulk data out of the hot path.** Compare paged terrain runs and packed
  numeric blocks against the existing height-run encoding. Load a directory of
  references and settings before paging payloads. Benchmark memory as well as
  time. Reuse existing page ownership rules.
- **Make changes reviewable.** Produce a deterministic text projection for Git
  review and CI, omitting volatile timestamps only in the comparison. Use the
  existing reader for old versions. A newer required schema must fail closed
  before writing. Run upgrades on a copy and retain the prior generation.

## Evidence from the prototype

All seven tracked text scenes at base `df3bc6e` converted and exported byte for
byte. They range from 222 to 2,447 bytes. Each database occupied 12,288 bytes.
Together they grew from 6,894 to 86,016 bytes. These small fixtures test fidelity
but cannot justify a speed claim.

Warm local measurements below are milliseconds, median / nearest-rank p95.
One Linux workspace, GCC 14 with -O2 and system SQLite 3.46.1. One warm-up and
21 timed iterations per operation. Each synthetic record was
`setAttr -n N -at translate -type "double3" -t 1.2 3.4 5.6;` with N increasing
from zero, followed by LF. The native harness reopened the file each time,
compared bytes on reads and committed a full replacement on writes. Text used
a known-size buffered read. No parsing, GPU work or asset import was timed.

| Commands | Text bytes | DB bytes | Text read | DB to text | DB replacement |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1,000 | 60,890 | 102,400 | 0.0045 / 0.0059 | 0.26 / 1.94 | 13.75 / 18.87 |
| 10,000 | 618,890 | 917,504 | 0.049 / 0.087 | 3.09 / 4.96 | 39.10 / 47.40 |
| 100,000 | 6,288,890 | 9,256,960 | 1.14 / 2.41 | 29.41 / 37.56 | 331.44 / 537.90 |

A separate Python SQLite 3.55.0 probe kept a connection open and changed
position 50,000 in its own transaction 21 times after warm-up. Median was
4.91 ms and p95 was 11.12 ms. An indexed lookup for an absent reference used
`by_verb`. This is a feasibility check. The connection lifetime, library and
amount of work differ from the full-save test. Repeat in the same native
process before attributing any improvement to incremental editing.

## Release gates

These are proposed acceptance thresholds. Record failures individually. A speed
win cannot compensate for a different world.

| Gate | Required evidence before changing the default |
| --- | --- |
| Conversion | 100% byte equality for all fixtures and the pilot corpus, including CRLF, missing final LF, quotes, Unicode, duplicate keys and unknown commands. Every failed conversion leaves the original intact. |
| Feature coverage | Each persisted field has a non-default write, reopen, edit, second save and replay test. Include GI spacing, audio cues, placement, terrain runs, schema payloads, material overrides and editor settings. Unknown required fields block writes. |
| World equivalence | Compare ordered references, UUIDs, parents, transforms, material links, emitter bindings and effective overrides. Zero unexplained differences in world snapshots and cooked stable-ID payload hashes. Use documented numeric tolerances only where existing codecs require them. |
| Reader compatibility | Editor, CLI, project startup, nested prefabs, variants, autosave recovery, baker, Cook and PakCooker pass mixed-format tests. Audit byte readers such as [gltf.cpp](../tools/source_import/src/gltf.cpp) and [ProjectScenes.cpp](../app/src/ProjectScenes.cpp) before enabling those paths. |
| Failure recovery | Inject disk full, process termination during save, stale writer, locked file, truncated file and future schema. Reopen to exactly the old or the complete new generation. No false successful save, partial publication or lost edits. |
| Speed at 100k commands | p95 single-property commit ≤ 20 ms, p95 full save ≤ 250 ms, p95 open-to-editable ≤ 1.10 times text, peak memory ≤ 1.20 times text. Target at least 2 times faster p95 than text for the same edit and durable save. |
| Migration and reversal | p95 verified conversion ≤ 1 second per 100k-command file on the reference SSD. Interrupt and resume a 100-scene project without reconverting verified sources. Restore the prior mapping in under five minutes and demonstrate rollback after edits. |

Run release builds on fixed Windows and Linux reference machines with the same
SQLite build, durability settings, asset cache, content and GPU pipeline cache.
Collect at least 100 samples per scenario. Separate cold opens from warm ones.
Measure time to the first editable frame, save acknowledgement and cook completion,
alongside CPU time, resident memory and bytes written. Include small scenes,
one large terrain, repeated prefabs, many audio events and a million-command
stress case. Compare against both text and text with a disposable index.

**Rollout rule** — Start with the converter and disposable copies. Admit a
single project after fidelity, compatibility and recovery pass. Enable new
scenes by default only after two consecutive release candidates pass every
gate and a rollback drill. Keep text import and export available. Until then,
leave all shipped templates, samples and existing projects on their current format.
