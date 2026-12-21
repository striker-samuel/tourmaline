# Project build publication: integrity and recovery

This describes the release-commit contract for `ExecuteBuildPlan`.

## Ownership and concurrency

- The CLI import, `ids` and recipe build commands share the per-project
  `.tourmaline/.build.lock/`. They acquire it before importing models.
  `Project explain` opens the existing catalog read-only. Missing or
  changed identities require an explicit `ids` or build.
- Every invocation stages pak bytes inside its own
  `<publish>/.staging/build-<nonce>/` directory.
- A per-publish-directory `.publish.lock/` serializes immutable package
  landings, receipt publication and the `.tapp` commit. It also protects
  two different projects publishing into the same output directory.
- Resource and GPU memory lifetimes remain caller-owned. This protocol
  concerns files and catalogs only.

## Commit, validation and provenance

1. Prepare missing model families using the recipe's import settings.
   Snapshot each authored scene under the build's unique staging directory.
   Cook, GiBaker and Pak share that copy so a GI stamp cannot rewrite the
   authored tour. The editor retains its explicit writable snapshot.
2. Check stored page CRCs, ownership, identity tables, mesh plans and
   the entry scene. Deduplicate existing addressed packages only after
   a byte-for-byte comparison.
3. Land immutable packages and a receipt for the exact manifest bytes.
   The manifest must round-trip through the runtime parser.
4. Rehash tracked inputs before committing. Authored scenes, recipe files
   supplied by the CLI, model sources, maps and explicit assets are checked
   across the cook. Derived geometry and bake pages are checked from the
   point they become packing inputs. A same-size edit with a preserved
   timestamp still fails the build.
5. Stage changed C++, C and mesh plan headers beside their destinations.
   `Project ids` uses the same mechanism for its optional depfile.
   Each changed output is closed before replacement. Unchanged files
   retain their timestamps.
6. Replace each changed file by rename, with the `.tapp` last. A failed
   replacement restores earlier outputs from sibling backups. If restoration
   itself fails, the error names the retained `.tour-output-*` directory.
7. Reclaim stale packages only if all visible manifests parse and no
   other staging directory is present. Retain every referenced package.

The `.tapp` is the only live release pointer. A failure before its rename
leaves the previous release selected. An interrupted cook can leave new
imports, registry rows, bake products and unreferenced immutable files.
File replacement is atomic per file. A process kill or power loss during
the sequence can leave generated headers at different generations.
After recovery, run `Project ids` against the selected release to
regenerate the headers before compiling. No power-loss durability guarantee
is made.

## Recovering from a killed/crashed builder

A builder can reclaim a project lock with a well-formed owner PID that
the local OS confirms is dead. An inaccessible or malformed owner blocks
the build. The PID check assumes local storage. Coordinate shared storage
externally because a PID from another machine is ambiguous. A stale
publication lock always requires operator review.

1. Stop all builds using the project or publication directory, including
   other machines sharing the same storage.
2. Inspect `<project>/.tourmaline/.build.lock/`,
   `<publish>/.publish.lock/`, and `<publish>/.staging/`. Confirm that
   no process still owns them, and make a backup/snapshot if uncertain.
3. Read all live `*.tapp` manifests and ensure every referenced pak is
   present. For addressed paks, verify their contents against the
   filename's FNV-1a64 digest. Check the corresponding immutable
   `*.receipt` for the manifest digest when available.
4. Only after those checks, remove orphaned `build-*` directories from
   `.staging`, then the stale `.publish.lock` and `.build.lock`
   directories. Do **not** remove referenced paks.
5. Restart the build. A successful build will deduplicate identical
   packages, commit a fresh manifest, and perform a conservative sweep.

If any manifest is malformed or any referenced package is missing or
corrupt, stop recovery and redeploy/rebuild from known-good artifacts.
Do not hand-edit `.tapp` or synthesize a receipt to bypass verification.

## Regression test coverage

`ProjectPipelineTests` checks input changes, invalid lock owners, package
damage, interrupted packing, receipt reuse and multi-manifest retention.
`ProjectE2eTests` exercises clean builds, repeat cooks, read-only diagnostics
and failed depfile preparation. On Windows it also locks the final manifest,
checks header rollback and retries the build. `ProjectCatalogE2eTests`
compiles and checks all 11 asset kinds against the release.
