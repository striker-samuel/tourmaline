# Hardware TLAS / BLAS inspector (experimental)

In **Rendering > Lighting**, enable **Hardware ray-traced sun shadows (KHR ray query)** and expand **TLAS / BLAS inspector**.

The inspector displays:

- Whether the device supports ray queries and whether the **actual GPU TLAS** is ready.
- Cached CPU **candidate** TLAS instance count, rejected candidates and unique BLAS geometry count.
- Total instanced triangles versus unique BLAS triangles (a quick sharing sanity check).
- First 256 BLAS candidates with triangle counts, instance references and alpha MASK status.
- First 256 TLAS candidates with their BLAS index, triangle count and translation.

The initial version is a **hierarchical data inspector**, not a 3D wireframe bounding-box overlay, a Vulkan BVH node viewer, or a ray-hit heatmap.

## Performance and accuracy

Live DDGI and ray-traced shadows share a scene cache. On a static frame,
the renderer reuses the published instance list and TLAS before visiting
any casters. Changes to transforms, geometry, material values, texture
bindings or the shared acceleration structure trigger a fresh check.
In-place alpha texture updates invalidate cached opacity micromaps.
Camera-dependent impostor selection always gathers the instances again.
The periodic `[RayScene]` log reports reuse and the cached instance count.
The initial build and changes to a large scene can still be expensive.

The engine computes the CPU inspection snapshot only when the renderer's ray-tracing caster list changes. The collapsed panel performs no traversal of candidates. Expanding it only presents cached metadata: **no GPU readback, no additional ray tracing, no Vulkan synchronization, and no extra render passes**.

BLAS grouping uses the same mesh offsets, vertex count and opacity-material key as the Vulkan builder. Counts represent *input candidates*, not verified resident GPU allocations; the builder additionally rejects invalid buffer ranges. The readiness indicator is authoritative for GPU TLAS availability. BLAS memory usage, internal BVH node counts, compaction, update/refit times and per-ray costs are **not** exposed or estimated.

The ray-query path maintains the TLAS synchronously. Compatible transform changes refit in place; incompatible layout/texture changes and bounded motion budgets trigger a full TLAS rebuild. Opaque BLAS with matching live allocation identities are reused across full builds; masked BLAS/micromaps are retained only across compatible refits. The `[RayShadows]` log reports built/reused counts, TLAS mode/reason, moved instances and motion refits. The inspector does not eliminate the device-idle stall. On unsupported devices, ray shadows stay on the raster fallback.

## Validation

The CPU-only [rendergraph contract tests](../tests/test_rendergraph_contract.cpp)
cover TLAS maintenance decisions, including transform refits, changes to
instance references and masked textures, and periodic rebuilds. Run
`ctest --test-dir <build-dir> -R '^rendergraph_contract_tests$' --output-on-failure`
after building `RendergraphContractTests`. The former `SdfTests` target
was removed. Verify the inspector's candidate counts, BLAS sharing and
actual acceleration structure builds on hardware.

After building on a ray-query-capable GPU:
1. Enable hardware sun shadows; expand the inspector and confirm the GPU TLAS reports **ready**.
2. Duplicate a mesh with a different transform; TLAS instances should increase while unique BLAS count should stay constant.
3. Replace one mesh or change its opacity mode; confirm BLAS grouping changes.
4. Move an opaque caster (including an unmarked/non-static node); confirm `mode=update reason=refit` and zero BLAS builds for a compatible layout. Keep moving it until `mode=build reason=rebalance`; confirm opaque BLAS reuse. Move many instances to exhaust the population budget earlier. Add/remove a caster, switch its proxy/LOD, or recycle a streamed allocation; confirm full build. In a mixed masked scene, check that transform-only changes refit but a texture residency change rebuilds. Compare shadow and GI results with a fresh build using Vulkan validation.
5. Remove the casters; confirm no stale GPU TLAS is reported as ready.
6. With the panel closed, compare frame time to baseline; the debug snapshot should only refresh when caster inputs change.

No native C++ compilation or Vulkan run was performed during authoring; CI and hardware testing are required.
