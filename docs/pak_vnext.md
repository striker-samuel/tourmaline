> **Current format: SMPA / KPMA.** All older packages must be recooked. The SMP8 paging layout is unchanged; SMPA assigns sparse, explicit kind numbers, with `Nil = 0` reserved for unset values. Assigned ranges: 10–19 scene/level, 20–39 geometry/placement, 40–59 render resources, 60–79 lighting/cameras, 80–99 world tiles, 100–119 audio, 120–139 animation/gameplay, 140–159 metadata. Unassigned values and Nil are rejected in real TOC and catalog records. Shared catalog kinds use the same numbers, independently of stable content IDs. Level blobs use LVL2.

# Pak vNext: SMPA (the paged format)

The SMPA container supports an [async pager](../engine/include/Engine/Asset/pak_pager.h)
and [compiled mesh plans](../engine/include/Engine/Asset/asset_plan.h).
Read the [compiled-plan compatibility warning](#compiled-mesh-plans)
before relying on the generated layout hash for deployment.

See the [terrain page compression study](terrain_lz4_study.md) for an external experiment with byte shuffling, LZ4 and independent page reads.

## The format

SMPA/KPMA (the magic IS the version — no version field, no compat
reader; every SMP9-or-older pak fails closed at the magic and content
recooks from zero. SMPA preserves the paged layout introduced by SMP8
while reserving explicit semantic kind ranges).

```
Header  (32 B): magic "SMPA", reserved, flags, tocOffset, tocCount, reserved
Blobs   : payloads, 16-byte aligned. Each blob is a PAGE: an
          independently verifiable, independently readable extent.
TOC     : per entry { u64 pathHash, u32 kind, u32 flags,
                      u64 offset, u64 size, u32 slot,
                      u32 contentCrc, u32 pathLen, path }
Footer  (24 B): tocOffset, tocCount, tocCrc, magic "KPMA"
```

The four SMP8 paging-layout changes over SMP7, preserved by SMPA:

1. **Per-page integrity (`contentCrc`)** — the CRC-32 of each entry's
   STORED bytes (the LZ4 wrapper included when compressed). Verified
   at FETCH time (`Payload()` — once per reader, cached), never at
   mount. A corrupt page throws AT THE PAGE with its path; its
   neighboring pages stay servable (selective integrity).
2. **The small mount** — the footer CRC covers ONLY the TOC bytes.
   `Open` validates magic/header/footer agreement + the TOC CRC +
   the structural range checks: no multi-GB walk at boot.
   `VerifyAll()` is the EXPLICIT whole-image policy — the deployment
   gate (`DeployCheck`) calls it, the runtime never does.
3. **Stable slots** — every entry carries a `slot` ordinal assigned
   at cook and preserved across `AppendPakBlobs` grows (a superseded
   entry's replacement KEEPS the old slot). The compiled-plan
   addressing of Phase 6 keys pages by slot, never by TOC position.
4. **The cooked mesh plan** — one `PakAssetKind::Plan` blob per pak
   at the reserved path `"#meshplan"` (`kPakMeshPlanPath`): the
   family -> member join the COOK resolved (which Mesh blobs make up
   each .geometry family, with LOD indices). Emitted by
   `SerializeClusters` (grouping by the URI base before `#`, the LOD
   index parsed from the `/lodN` suffix). The runtime join
   (`AssetStore::FamilyMembers` -> `PakReader::MeshPlanFamily`) is a
   plan lookup — **never a TOC string-prefix scan** ("resolve the
   ambiguity while cooking; no runtime name search"). A missing
   plan/family is a version skew: loud failure, recook.

## The file-backed open (`PakReader::OpenFile`)

The container primitive the async pager builds on: reads ONLY the
header + footer + TOC from the file; every `Payload()` fetch is a
positional page read (verify + cache, lifetime-stable spans like the
image-backed form). A file-backed reader has NO resident image
(`HasImage()` false, `ImageData()` null) — image-relative consumers
(the direct-addressed mesh fast path) use the image-backed `Open`
until the pager replaces the preload path.

## What is deliberately NOT here yet

- **Shared physical pages** (one 64/256 KiB page holding data from
  several assets): the entry IS the page unit this generation. The
  packing-policy work (scene locality, LOD grouping, mip tails) is
  gated on the A/B/C profile the design requires — measure before
  finalizing the packing.
- **The scene lane on the pager**: cluster loading still uses the
  whole-image preload (the direct-addressed mesh fast path needs a
  contiguous image base). Moving it is the subset fast path /
  permanent shared-mesh store work (Phase 7 residue) — the pager
  already serves every VFS-addressed asset read (see below).

## Independent worlds

Recook existing independent-world paks before deploying this loader. Mesh
families remain shared. Each independent world's material TOC keys start
with its world stem and a slash. The material payload retains its source
URI for lookup. A scene that references an unscoped or foreign material
fails to load.

Each independent world selects a GI registry at `#gi/world-<id>`. The
Plan entry at the same path lists its NUL-terminated bake paths, including
shared capture endpoints. DDGI pages use the world stem in their filenames.
The loader selects these paths before decompressing the textures. A world
without bindings inherits none. Partitions of a single scene still share
the `<cluster-local>#gi` registry.

Procedural skyboxes use kind 44 and support ID, typed path and raw path
reads. A skybox can set sky, sun, fog, volumetric and scattering values.
Panorama backdrops and nonzero panorama blends are rejected. Author
exposure and bloom in the scene's render settings.

## Compiled mesh plans

`tour::MeshPlanRef` addresses a mesh family by pak mount index, stable
base slot and geometry identity. The private generated `project_plans.h`
contains the per-mesh constants, `PlansPakCount` and `PlansLayoutHash`.
The public catalog in `project.h` has a separate identity fingerprint.

**Compatibility warning.** The generator and runtime currently pass
different names to [`FoldPakLayouts`](../engine/src/Asset/pak.cpp).
Even when the slot tables and mesh plans agree, a generated hash can
fail the runtime check.

- [`EmitPlansHeader`](../tools/project_pipeline/src/project_catalog.cpp)
  opens the catalog's output files and folds logical pak IDs in plan
  order. If none of those files opens, it emits an empty header with
  `PlansPakCount = 0`. A partial set or a missing mesh family fails
  generation. A [published release](publish_recovery.md) can contain
  only digest-suffixed files, so an empty header alone does not establish
  that the project has never been cooked.
- [`ProjectRuntime::AttachCompiledPlans(count, hash, err)`](../app/src/ProjectRuntime.cpp)
  opens the deployed files and folds the ordered filenames from the
  manifest. A count or hash mismatch returns `false` and sets `err`.
  The caller must handle failure before loading by plan.
- Both sides use `PakLayoutFingerprint` for the slot metadata and cooked
  mesh-plan bytes. Ordinary payload bytes are excluded from that
  fingerprint, but changing them can change the published filename.
  Verify the generated constants against the target release before
  assuming a payload-only update is compatible.

To load by plan, `AssetManager::LoadMeshByPlan` calls
`AssetStore::AcquireFamilyClusterByPlan`. It selects the pak by mount
index, looks up the slot with `PakReader::FindBySlot`, checks kind and
family, and uses the same ownership rules as catalog loads. The cache
key is `(pakIndex, baseSlot)`.

The `planfp.*` tests cover the fingerprint inputs. The `plansgen.*`
and `planlane.*` tests exercise generation and the runtime check
separately. They do not pass an emitted header through the runtime
check against a content-addressed release.

## The async pager (`smvk::PakPager`, Phase 5 — landed)

`engine/include/Engine/Asset/pak_pager.h` — the scheduling + residency
layers over the SMPA container contract (the SMP8 paging layout):

- ONE background worker over a persistent file handle; every fetch is
  a positional page read (verify + LZ4-decode) performed OUTSIDE the
  pool lock — a slow read never blocks a poll or a pin release.
- Demand reads jump queued PREFETCH entries (prefetch is early work,
  demand owns latency; **prefetch is never a guarantee** — the later
  `Read` is the contract).
- In-flight/resident pages are DEDUPLICATED by slot — concurrent
  requests attach to one disk read.
- A BOUNDED byte-budget pool (default 64 MiB) with LRU eviction of
  UNPINNED pages only; a `PinnedPage` holds its page for its
  lifetime (the pool never invalidates a live span). The pager
  outlives its pins (the standard owner rule).
- Cancellation for QUEUED prefetches (never in-flight, never demand);
  a demand read on a cancelled page un-cancels it; `Acquire` of a
  dead/evicted record re-enqueues on demand.
- Per-page failures are loud + terminal (the SMPA lazy verification
  surfaced: a corrupt page fails AT the page, its neighbors stay
  servable).

**The selective runtime lane (landed):** `ProjectRuntime::ReadAsset`
reads through the pager whenever the pak has no backend in the cache
(a scene-loaded pak serves from its already-resident image — one copy
of the bytes whatever opened first). An asset read on a pak nobody
preloaded does ONE positional page read: no backend is created, no
whole-image preload runs, no blocking preload future — the
small-loads acceptance contract, pinned by `prt.pager-*` in
test_pak_host.cpp (`diskReads == 1`, `bytesRead < fileSize`,
`HasPak == false`).

Pinned by `pager.*` in test_assets.cpp: payload parity with the
image-backed reader (LZ4 + plain), the dedup, the pin/eviction
lifecycle, prefetch-satisfies-demand, the cancel contract's
deterministic sides, the corrupt-page failure + clean sibling, the
missing/garbage refusals, and 8-thread concurrent demand (every page
read exactly once).

## The geometry Stage 6 disk-range lane (Phase 7 — landed)

With a page source installed, deferred LOD promotion can read a single
entry through the async pager.

- `WorldPage::PromoteDeferredMeshLodFromPage(uri, entryPayload,
  entryBytes)` rebases the record's file-absolute stream offsets using
  the new `DeferredMeshLod::entryOffset`; every range must FIT the
  page (a truncated page refuses loudly — never a wild upload); the
  upload stages from the page (contiguous — the whole blob). The
  promote tail (meta re-attach + registration) is shared with the
  image-pin lane (`FinishPromoteDeferred`) — one tail, two payload
  lanes.
- `tour::SetLodPageSource(...)` (geometry_streamer.h): the
  host-installed page source; `World::PromoteLodLevel` consults it
  FIRST (no source / no page → the classic image-pin lane,
  unchanged). The pin rides the release closure through a shared
  holder — the LAST closure copy's destruction unpins (the upload is
  synchronous staging, the bytes are consumed first).
- `RunPakApp` installs the source when `TOURMALINE_GEOMETRY_STREAMING`
  is armed: one pager per launched pak (the light SMPA mount; a pak
  that fails to open is SKIPPED — its clusters keep the classic
  lane). The single-pak lane passes the RESOLVED path (the CLI arg
  may be relative — the preload ladder's own resolution).

Verified end to end (the geometry-streaming discipline — no unit
pins exist for the GPU-bound promote path; its regression is the
budget-churn headless run): sponza, `GEO_STREAMING=on`,
`GEO_BUDGET_MB=4` (a 4 MiB working-set ceiling against 13.9 MiB of
deferrable payload — constant promote/evict cycling), 48 frames:
165 siblings deferred, 55 throttled promotes through the PAGE lane,
zero CRC/read failures, avg frame 11.38 ms (vs the 11.43 ms
no-streaming baseline — the lane costs nothing measurable), a
byte-comparable capture.

## The remaining Phase 7 follow-ups

- **Texture mip / GI / audio residency** (the design's "separately
  measured extensions"): texture mips need a mip-granular page model
  (ktx spans are compressed — not range-addressable like meshes);
  GI/audio ride the ReadAsset pager lane already but have no
  residency policies.
- **The permanent shared-mesh store** (mesh rows owned by AssetStore,
  never by scene clusters — the duplicate-carve fix): blocked on the
  subset fast path; the AssetStore's carrier model is the documented
  bridge until then.
- **Safe editor generation swapping** (the editor's live reload of
  regenerated paks without relaunching).

## Inspecting SMPA paks and `.tapp` manifests

`tools/pak_browser.py` can inspect a single SMPA `.pak` or an appmanifest v2 `.tapp` pointer. The manifest contains an `entry` scene and an **ordered** `[paks]` list; asset identities are read from each package's `#ids` table, **not** from an old manifest-level `[ids]` section. SMP9-or-older paks or pre-v2 manifests are rejected: rebuild/recook rather than assuming compatibility.

From the repository root, use the **Python standard-library CLI** to inspect or fully validate existing artifacts (no GPU, Qt, or Python `lz4` dependency required):

```bash
python tools/pak_browser.py --cli-dump out/build/linux-Release/content/paks/sponza_10.tapp
python tools/pak_browser.py --cli-validate out/build/linux-Release/content/paks/sponza_10.tapp
python tools/pak_browser.py --cli-dump path/to/content.pak
python tools/pak_browser.py --cli-validate path/to/content.pak
```

`--cli-dump` reports header/footer and TOC metadata, entry types, paths, stable slots and CRCs, and available `#ids` identities. For `.tapp`, it follows the manifest-relative pak paths in their published order and checks that each package can be opened and supplies the expected identity table. A TOC CRC is validated when a pak is opened, but per-page CRC is **lazy**. `--cli-validate` visits every stored page, reports corruption and returns a nonzero status on failure. Use validation for deployment integrity, not the dump alone.

For the optional **graphical** browser, install `PyQt6` (`python -m pip install PyQt6`) and run `python tools/pak_browser.py path/to/content.pak` or pass a `.tapp`. The GUI exposes package entries, structured metadata and texture envelope/KTX2 inspection; avoid headless Qt platforms such as `QT_QPA_PLATFORM=offscreen`, which cannot draw the interactive window. Python-only browser/manifest regression tests live in `tests/test_pak_browser.py`.

## Pinned by

- `smp8.*` (test_assets.cpp): the plan codec round trip + malformed
  refusals, slots/`FindBySlot`, the file-backed open (payload parity,
  no-image contract, missing-file refusal), the lazy page contract
  (mount tolerates a corrupt page; the fetch throws; `VerifyAll`
  names it; the sibling page stays clean), the SMP7 dead-epoch
  rejection (image + file forms).
- `pak.corrupt.*` / `paklz4.corrupt.*` (test_assets.cpp): the
  corruption tests moved from "Open rejects" to the page contract
  (mount-tolerant + fetch-throws + VerifyAll).
- `pak.bounds.*` (test_assets.cpp): the forged-image fuzz corpus on
  the 44-byte entry layout introduced with SMP8 and preserved in SMPA,
  including the deliberate tightening
  (the TOC must end EXACTLY — slack bytes are rejected).
- `cook.pak.plan*` (test_assets.cpp): the cook emits the plan;
  unknown families refuse loudly.
- `hfield.pak-smp7-rejected` (test_terrain_hfield.cpp): SMP7 joins
  the dead-epoch forgery battery.
- `pakcorruption.torn-*` + `am.mesh-no-plan-refused`
  (test_pak_host.cpp): the torn page through the backend; the
  plan-less family refuses through the whole facade stack.
- Every cooked project launch (the fresh sponza pak: 408 entries =
  407 + the plan, verify OK, renders byte-comparable, boot cost
  unchanged).
