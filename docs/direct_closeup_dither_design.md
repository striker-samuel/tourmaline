# Direct-only closeup dither and discard-free opaque MainLit

Status: proposed implementation contract for the integrator; not a claim that the renderer has been changed. Audited against master at `0b4dc24175f08eed8a6a7119c00b9a764a8d83ea`.

## Decision and rationale

Closeup dither is an authored, subtree-inherited node effect, not a material feature or a general GPU-driven rendering capability. Keep the existing authoring/cook/replay flag. Route affected render items exclusively to direct draws and select an explicit closeup-dither shader program. Ordinary items must never execute, transport, or compile in closeup coverage logic. The ordinary opaque MainLit binary must have no fragment discard/demote instructions, including those from unrelated material coverage paths.

A flat runtime flag is not a shader specialization: a shader with a conditional discard still contains a potential fragment termination instruction even when every ordinary draw passes zero. This can constrain early depth testing/writes and introduces interface, branching, maintenance and permutation costs. Actual GPU timing improvement depends on hardware, depth state and workload; no speedup is assumed. The architectural objective is to pay for exceptional coverage only on the draws that require it.

## Evidence from the current implementation

- [scene.h:608-673](../engine/include/Engine/Scene/scene.h#L608-L673): inherited flag lookup and CPU Off/Fade/Hidden classification by distance to the nearest flagged ancestor's translation.
- [WorldRenderer.cpp:16905-16914](../engine/src/Renderer/WorldRenderer.cpp#L16905-L16914) and [17060-17062](../engine/src/Renderer/WorldRenderer.cpp#L17060-L17062): production GPU Scene admission already rejects closeup nodes; direct fallback is already available.
- [WorldRenderer.cpp:12042-12080](../engine/src/Renderer/WorldRenderer.cpp#L12042-L12080): direct opaque Main selects the normal material program, not a dedicated closeup program. [11436-11461](../engine/src/Renderer/WorldRenderer.cpp#L11436-L11461) pushes the flag and issues DrawIndexed.
- [default_lit_body.hlsli:508-534](../engine/shaders/default_lit_body.hlsli#L508-L534): shared MainLit has runtime closeup discard or A2C coverage modulation. [685-705](../engine/shaders/default_lit_body.hlsli#L685-L705): a separate runtime material coverage discard remains even if closeup is removed.
- [ForwardPlusRenderer.cpp:99-108](../engine/src/Renderer/ForwardPlusRenderer.cpp#L99-L108) and [WorldRenderer.cpp:12950-12961](../engine/src/Renderer/WorldRenderer.cpp#L12950-L12961): direct prepass and shadow route fades to masked programs.
- [gpu_scene_world.h:535-542](../engine/include/Engine/Renderer/gpu_scene_world.h#L535-L542): persistent instances nevertheless publish closeup + MASK flags. [gpu_scene_closeup_dither.md](gpu_scene_closeup_dither.md) documents a GPU-side precision/permutation effort despite the admission rejection. Under the proposed architecture that effort is superseded, not a reason to admit closeup items to GPU work.

## Required implementation

### 1. One owner, one shader decision

Resolve the effective authored flag (self or ancestor) through the existing scene hierarchy and render-item publication. Prefer caching the resolved boolean on the CPU side with existing invalidation; do not introduce a second authoring field, per-frame scene publication, or material duplication. Reparent, flag toggle, load/unload, instancing, and editor overrides must invalidate the effective route correctly.

For every flagged item, select the appropriate direct indexed closeup shader family, even outside the fade band. Never admit it to a GPU Scene indexed/task-mesh/transparent work stream, CPU indirect, or ComputeFilter indirect stream. Check the actual producers and ownership masks for every registered backend, not only the current GPU Scene rejection. Direct fallback must own the relevant Main, depth and shadow draws exactly once; a backend failure must not change coverage or silently lose the item.

Select by effective item flag AND material coverage/family, not solely by material ID. Two instances sharing one material must be able to bind different programs; the binding cache must include program identity and relevant pipeline state. Keep standard frustum/LOD/residency culling, but do not use the flagged ancestor's translation to turn off closeup, hide the whole subtree, or choose the program. The fade itself is shader-only. Do not retain `DitherCloseupStateFor` as a render-time distance gate. In particular a big mesh or an offset child may span the fade band while its anchor is outside it. This is a deliberate correction of the old anchor-gated behavior. A later conservative bounds optimization, if justified, is outside this PR's implementation contract.

### 2. Split coverage from lighting at compile time

Use small entry wrappers or explicit compile-time coverage policies over the existing shared lighting body and hook library. Names below are illustrative. No copy of the complete lit body, no new material shader family solely for closeup, no runtime feature flag in the normal FS, no reliance on a specialization constant whose default module still contains discard to satisfy the binary acceptance gate.

| Coverage policy | Ordinary variant | Flagged direct variant |
| --- | --- | --- |
| Opaque | No fragment termination; no closeup | Distance/Bayer coverage |
| Masked | Authored alpha cutout | Authored cutout AND distance coverage |
| Classic blend | Existing alpha blend; no discard for coverage | Existing blend + distance coverage |
| Dithered blend | Existing screen-door coverage | Existing transparency coverage AND distance coverage |
| A2C (where supported) | Existing remap, no discard | Dedicated closeup coverage policy; no discard in A2C module |

Do not silently reclassify authored opaque materials as alpha-cutout materials. A flagged opaque draw must not lose texels because of an alpha cutoff intended for MASK. Preserve existing culling, depth, blending, MRT exports, GI/SG variants, MAT_STANDARD/layered evaluation, ProjectLit hooks, and quality/LOD behavior. If a far vertex-lit or quality shortcut cannot express the effect, use the matching direct lit fallback for flagged items. No stock-family fallback that drops a project hook.

Keep the regular opaque permutation as small as possible. Separate actual alpha mask and dithered transparency policies as needed to remove the second `TM_CoverageKeep` discard from opaque SPIR-V; removing the closeup branch alone does not meet the goal. Audit project hook code separately; an opaque hook that terminates fragments cannot be classified as discard-free. Retain the current alpha/blend semantics rather than deleting coverage globally. Avoid generating unused mesh/filtered closeup permutations; build only needed direct shader families and verify packaged/runtime module lookup.

### 3. Shared distance and coverage contract

Preserve the 0.5 m hidden / 3.0 m solid thresholds, per-fragment distance and existing ordered Bayer pattern. Evaluate the distance from an interpolated camera-relative position (length of the relative vector), produced without reconstructing absolute float32 world position and subtracting the eye. Use the existing high/low or double transform/origin machinery as appropriate on the direct path; retain absolute lighting coordinates independently. Do not widen the ordinary vertex interface just for this effect.

Hidden at/below 0.5 m, fully solid at/above 3 m, monotonic partial coverage between. For shadow passes the reference is the main camera, not the shadow view eye. Share the distance and Bayer helper across dedicated entry points. Match Main and depth/G-buffer at the same camera pixel/sample when their coverage modes require exact parity; different shadow projection pixels need not reproduce the literal camera-space Bayer cells, but must use the same distance factor and stable intended shadow coverage.

Bind the matching dedicated coverage program for every affected pass, not just Main: depth-only prepass, G-buffer, shadow (including cascades and local lights as applicable), depth/motion or editor/debug passes which consume the scene silhouette. Preserve any explicitly solid authored-geometry debug view and document that exception. Respect 1x read-only depth/Equal contracts and MSAA sample coverage: a solid prepass with dithered Main leaves occluding holes. A2C may use a dedicated compatible output coverage mapping or a consistently routed discard-based fallback with A2C disabled for that policy; no A2C variant containing discard, no mismatched prepass/Main sample masks. Validate actual pipeline states rather than assuming equivalent equations imply matching sample coverage.

### 4. Remove obsolete plumbing

After all consumers are migrated, remove the closeup runtime test and flat varying at location 8 from normal fragment/vertex/mesh interfaces, and the per-draw push-constant flag at byte 240. Remove obsolete `DrawFlagBit_DitherCloseup` / `GFX_DRAW_DITHER_CLOSEUP` and GPU Scene closeup coverage bits, synthetic MASK classification (`kDitherCloseupFlags`), relative varying and dedicated GPU Scene closeup permutations if no live consumer needs them. Preserve actual MASK classification for genuine masked materials. If a CPU-only ownership flag is needed, keep it distinct from material coverage; use existing admission/ownership mechanisms rather than inventing a parallel registry.

Audit the draw-ring structs, HLSL and C++ mirrors, generated push-constant IDL, reflection tests and explicit locations. Keep ABI offsets of unrelated fields (including userdata at 244 and light-layer data) unchanged; reserved holes are acceptable. Do not renumber other varyings just to reclaim location 8. Retire obsolete tests only by replacing them with equivalent direct-path coverage/ownership assertions. Update TODO.md and gpu_scene_closeup_dither.md when implementation lands, marking the GPU-driven closeup path as intentionally unsupported by design.

## Integrator validation / merge gates

The integrator must attach evidence for the implementation revision. This proposal itself does not satisfy the implementation gates.

### A. Routing and binary structure (automated, mandatory)

- [ ] Unit tests for self/ancestor flag, unflagged siblings, nearest/offset descendants, flag removal, reparent, shared mesh/material, cook/replay and live editor changes; effective flag and routing must follow the actual instance.
- [ ] Exercise all registered geometry backends (GpuSceneIndexed, GpuSceneTaskMesh, CpuIndirect, ComputeFilter) and fallback with GPU work disabled/failed. Capture or assert that flagged items produce direct indexed draws only; zero flagged indirect/mesh work; no duplicate or missing Main/depth/shadow ownership. Unflagged eligible items continue to use their usual backend. Verify flagged Blend routing as well as opaque/masked.
- [ ] Test consecutive alternating flagged/unflagged draws using the same material, including flag toggling at runtime. Assert selected program IDs and coverage, not just a source-code branch.
- [ ] Compile actual shipped DXC permutations and run spirv-val for all affected linked stages/modules and Vulkan pipeline creation with validation enabled. Cover direct, indexed, mesh, supported GI/SG, layered/standard, project-hook, 1x and MSAA configurations, plus packaged shader reload/lookup. No missing module fallback, location mismatch, IDL drift or descriptor/push-constant validation errors.
- [ ] Disassemble the actual ordinary opaque MainLit SPIR-V for every reachable stock direct/indexed/mesh/filtered and quality/GI permutation; assert absence of OpKill, OpTerminateInvocation, OpDemoteToHelperInvocation (including EXT spelling) and any reachable closeup test/input. A runtime zero flag or source-only grep is not evidence. Separately assert the no-discard contract for A2C and classic blended coverage where applicable. Demonstrate a dedicated closeup discard module contains its expected termination path; alpha-mask and dithered transparency variants retain their expected coverage.
- [ ] Audit the normal shader linkage and draw ABI: no closeup flat varying or per-draw shader flag in ordinary modules; no synthetic MASK classification solely due to the node flag. No gratuitous GPU-driven closeup shader permutations.

### B. Visual and depth correctness (device, mandatory)

Use a reproducible camera sweep of a flagged object with an unflagged duplicate sharing the material, a contrasting background, offset children and geometry that intersects multiple distance bands. Include samples at 0.49, 0.50, 0.51, 1.75, 2.99, 3.00 and 3.01 m from the tested surface, allowing for actual sample positions. Record fixed-view and sweep captures plus relevant depth/G-buffer/shadow attachments.

- [ ] Flagged surface is absent at/below 0.5 m, monotonic partial coverage in band (approximately half keep factor at 1.75 m), solid at/above 3 m. Unflagged control never fades. Check Bayer coverage over a sufficiently large screen region, not exact percentages on one pixel. A far anchor with near geometry must fade, and a near anchor must not hide a distant child.
- [ ] Check 1x and supported MSAA/A2C paths, including T2x/temporal AA, movement across both thresholds, and depth Equal/read-only states. Holes reveal true background color and depth; no solid-depth occlusion, black holes, ghost silhouettes, stale G-buffer, or unacceptable temporal trails. Inspect main-camera depth and G-buffer coverage at matching sample positions; validate shadow disappearance/transition against main-camera distance for cascades/local lights.
- [ ] Include opaque with non-opaque texture alpha, masked foliage, classic blend and dithered transparency, double-sided and supported skinned/LOD variants, layered and custom ProjectLit materials, and editor/debug views. Preserve genuine material coverage and authored lighting, plus AO/SSR companion MRTs; no effect lost through quality shortcuts.
- [ ] Repeat equivalent near-origin and large-world translated camera/object scenes (including around 1e12 world units using double/high-low source transforms). Same representable camera-relative positions yield the same distance/coverage within sample quantization. If the direct transform/view path cannot represent the fixture, report that as a blocker; do not claim large-world parity based on absolute float32 inputs.

### C. Performance and regression evidence (mandatory)

- [ ] Run the existing relevant C++ CPU tests (including hierarchy/tour, GPU Scene world/validation and renderer architecture tests) and text integrity suite. Record exact commands, revision, results and any unavailable device-dependent tests.
- [ ] Capture before/after optimized shader disassembly/statistics and a graphics capture showing ordinary opaque PSO uses the no-discard module while flagged direct draws bind the dedicated module. Record depth/early-Z behavior and shader instruction/interface counts where the profiler supports them.
- [ ] Benchmark a representative opaque-heavy scene with zero flagged items and a mixed scene with sparse flagged items, same camera, assets, resolution, AA, render graph, GPU/driver and build flags. Use AGENTS.md's Benchmark + tools/perf_harness.py workflow, at least five repeats per case, and report median per-run average frame time, Main and prepass GPU timing, and direct/indirect draw counts. No material regression beyond measured run-to-run noise for the ordinary scene; explain any flagged-scene cost. No invented speedup or fixed millisecond target; document hardware and variance. Instrumented GPU captures are not FPS baselines.
- [ ] Compare unflagged golden/reference pixels (same GPU/configuration) and demonstrate expected visual changes only on flagged objects/derived effects. Use tools/tourcapture.py, tools/pixel_compare.py or the documented snapshot/golden workflow. Report any changed golden with reason; do not blindly refresh baselines.

## Non-goals

No new material assets, serialized schema, generic shader-hook API, rendering backend, or GPU-driven closeup support. No broad PBR rewrite or unrelated large-world lighting migration. No speculative frame-rate promises. Keep this change focused on direct routing, compile-time coverage separation, pass parity, and retiring obsolete plumbing.
