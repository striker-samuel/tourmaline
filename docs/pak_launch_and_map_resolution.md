# PAK launch identity, catalog validation and direct Map resolution

Proposal with a first implementation against `5fb65518`. Review the launch changes
independently of enabling Map streaming. The default viewer still loads its
entry World through PakWorldLoader.

## Decision

Use one content session per launch. Keep three identifiers distinct throughout
the host.

| Identifier | Example | Authority | Lifetime |
| --- | --- | --- | --- |
| Scene asset ID | `0x1000` | Generated catalog and deployed `#ids` | Project identity across cooks |
| Provider key | `one.pak` | Manifest spelling or discovery basename | One session |
| Open path | `/build/release/one.pak` | Host path resolution | One deployment location |

A fourth identity, the authored Map ID, scopes tile placement in a World.
A Map node's scene asset ID selects a reusable scene. Moving an installation
must preserve both IDs. A scene can have many placements and an independent
retirement time for each placement.

## Findings and consequences

1. **Adoption could fail silently.** In [ProjectRuntime](../app/src/ProjectRuntime.cpp),
   discovery registers a basename. The previous preload copied the resolved path
   into `scenePak`. [PakWorldLoader](../app/src/PakWorldLoader.cpp) passed it
   to both the VFS and the registry. [ContentRegistry](../engine/src/Asset/content_registry.cpp)
   uses exact provider names. The wrapper discarded a failed adoption.
   Launching from outside the release directory could therefore succeed via the
   pager, then open a second image when ProjectScenes requested the logical name.
   A successful texture read alone cannot prove backend reuse.
2. **Ambiguous direct inputs.** Discovery is idempotent by provider name.
   Loading `zoneA/base.pak` and `zoneB/base.pak` could register the first
   provider twice in intent while only one set of records participated.
   Reject repeated keys, including identical repeated inputs. Auto-renaming
   would make ownership depend on argument order. Use distinct filenames for
   direct launches or publish unambiguous manifest keys.
3. **Policy depended on CLI shape.** [RunGame](../app/src/Runtime.h) installs a
   catalog callback. Only the manifest branch invoked it. A game could open
   partial or stale content by switching to `--pak`, then fail on the first
   missing gameplay ID. Valid archive bytes cannot establish compatibility
   with the executable. The host now validates once after discovery and
   before loose overrides, preload workers or graphics initialization.
4. **Map placement and scene preparation have different ownership.**
   [DirectMapSceneStreaming](../engine/include/Engine/WorldPartition/DirectMapSceneStreaming.h)
   needs an immutable hierarchy, leases and resource mappings. ProjectScenes
   loads WorldPages and mutates World state. Calling that loader on a tile
   worker would violate its threading and publication contract.

## Implemented launch contract

[OpenPakLaunch](../app/src/PakLaunch.h) creates the session. Manifest launch
uses the manifest already parsed by ProjectRuntime, avoiding a second read
of a release pointer that can change during publication. Direct launch takes
host-resolved inputs. Gate rejection returns the underlying diagnostic.
Selection of the entry scene and deployment file checks stay in RunPakApp.

| Mode | Identity requirement | Entry selection | Preload |
| --- | --- | --- | --- |
| Project | Every package needs an identity table | Manifest owner and cooked name | Entry textures, other directories |
| Direct single | Required with a compiled gate | Scene index | Entry textures |
| Direct named | Required with a compiled gate | Cooked name | Entry textures if only one file |
| Direct multiple | Required with a compiled gate | Named or first scene-bearing file | Directories until selection |

All four launch modes validate the resolved base files and engine shader
source in `OpenPakLaunch` before preload. Each archive passes the header,
directory and stored-page CRC checks. Content-addressed names also require
the whole-file digest to match. Validation reuses a page buffer and streams
the digest, so it avoids an extra full archive allocation. An unnamed
`--pak` and the same path with `--scene` receive identical checks.

A direct viewer with no callback can still inspect legacy archives. A game
that supplies a complete catalog must supply the complete matching package
set. Use the plain viewer for isolated package debugging. No silent override
is added for games. An empty identity table and a missing table differ.
A project-built Map-only package may have zero identity rows.

`PreloadProvider` resolves the path from the registered provider and passes
the key separately into the async job. The worker copies both strings.
The host mounts the confirmed key in the overlay. Scene, terrain and
multi-package loads abort on a rejected adoption. The existing first-writer
cache policy remains. Checking backend pointer equality in tests distinguishes
reuse from two opens of identical bytes.

## Catalog compatibility

[ProjectCatalog](../tools/project_pipeline/include/project_pipeline/project_catalog.h)
currently describes 13 active kinds. The generated C and C++ bindings and
the deployed registry share the identity fold over ID, kind and path.
[Project Build](../tools/project_pipeline/src/build_pipeline.cpp) emits per-package
identity rows and compares the discovered release with the generated catalog.

| Change | Expected result |
| --- | --- |
| Move the release directory | Same catalog, different open paths |
| Replace payload bytes with unchanged identities | Identity can still match. Verify package digest and applicable layout checks independently. |
| Change logical path with a preserved GUID | Stable ID, changed catalog fingerprint. Rebuild consumers. |
| Move an asset between packages | Revalidate ownership and any compiled mesh plans separately. |
| Edit Map placements | Recook affected package through cook-input tracking. Scene identities can remain unchanged. |
| Reference an absent scene in a Map | Reject during resolution. A matching fingerprint alone cannot prove every foreign reference. |

Keep the existing catalog ABI. Introduce a typed Map key only if game code
needs stable project-level Map lookup. That decision requires coordinated
ID allocation, retirement, generated bindings, identity rows, fingerprint
ordering and old-release diagnostics. The current patch changes none of them.

## Direct Map adapter

[MakeProjectSceneResolver](../app/src/ProjectSceneResolver.h) snapshots only
scene records and shared backend handles after adoption. A lookup is logarithmic
in scene count. Snapshot construction copies scene metadata and retains mappings
for scene-bearing owners. It does not duplicate mapped payloads. No registry
lookup, provider mutation or lazy open occurs on the worker.

```cpp
auto resolve = app::MakeProjectSceneResolver(session, prepare);
app::MapSceneStreaming stream(world, std::move(resolve));
```

The host-supplied preparation function receives the record and owner reader.
It must match the exact cooked name, validate resource indices, and return a
ready hierarchy with independent leases. It may consult a synchronized prepared
cache. It must not capture an unowned session, mutate World, submit graphics
work from a worker, or assume a borrowed reader survives the snapshot.
The adapter rejects unknown and wrong-kind IDs, missing owners, absent names,
missing preparation callbacks and empty results. A failed preparation leaves
the output untouched. Standard decoder exceptions become diagnostics.

### Production activation criteria

This PR supplies the identity bridge. Production decoding, GPU resource
preparation and automatic Map binding remain separate work. The host needs
an explicit Map selection and a retirement owner before enabling that path.

1. Prepare resources by deployment generation and scene ID. Handle cold assets
   without blocking the render thread. A cache entry becomes publishable only
   after its uploads and remappings are usable. Share immutable data across
   placements, retaining independent leases.
2. Keep the Map reader alive, bind the selected Map, register the borrowed
   provider with the renderer partition, then set the renderer's Map interest.
   Leave World Map identity under the adapter's control. On failure unwind
   registration and binding before destroying the reader.
3. During replacement stop new demand, unregister the provider, unbind,
   drain outstanding work and defer lease release until GPU completion.
   Rebuild the snapshot for the new session. Reject stale completion tickets.
4. Exercise repeated bind, movement, eviction and teardown with two placements
   of one scene. Require stable surviving handles, zero stale publications,
   no leaked leases after fence completion and no fallback to WorldPage.
   Compare frame time and mapped memory against the same route and build.
   Capture the baseline before setting numerical budgets.

See the [Map integration guide](map_streaming_integrator.md) for the authored
Map format and renderer lifecycle.

## Validation and release checklist

Build the app and tests in a configured test-enabled tree. Include the
project catalog fixture when enabled by the build configuration.

```sh
cmake --build build --target PakHostTests WorldSceneInstanceTests ProjectCatalogE2eTests
ctest --test-dir build --output-on-failure --no-tests=error -R '^(pak_host_tests|world_scene_instance_tests|project_catalog_e2e_tests)$'
python -m unittest discover -s tests -p "test_text_integrity.py" -v
```

Confirm all three named CTest cases are listed. For multi-config generators
supply the same configuration to build and CTest.

| Check | Evidence required |
| --- | --- |
| Headless launch | New PakHostTests cases show partial direct sets refused, named and unnamed, matching project and multi-file launches gated exactly once, viewer accepted. |
| Backend ownership | Both launch types retain the same backend pointer. A full path used as a key is refused. Repeated basenames report both inputs. |
| Direct scene snapshot | Unknown, non-scene and unavailable sources never invoke preparation. The named source resolves after session destruction. The test decoder builds a synthetic hierarchy. |
| Existing behavior | Catalog fixture agrees across generated C/C++ and deployed records. World instance tests pass including rollback and retirement. |
| Deployment smoke | Relocate a release, run from a different working directory with and without loose overrides, load terrain-only and multi-scene archives, and verify one VFS mount per provider after ProjectScenes construction. |
| Negative launch | Supply a stale compiled catalog and a pre-identity archive separately. Require a pre-graphics failure for the game and legacy inspection in the ungated direct viewer. |

Before merging, check the native tests and app build on supported platforms.
The Map activation criteria apply to a later default-on integration.
To roll back, revert the host and resolver changes together with their tests.
No migration, generated-header rewrite or PAK recook is needed solely for
rollback.
