# Live DDGI and hierarchical placements

Set `TOURMALINE_DDGI_HIERARCHY=1` before launch with GPU Scene raster,
live DDGI, and ray-traced sun shadows and impostors off. Use an authored
`-instance` scene. The separate Placement scatter system does not publish
these rows. Baked-only lighting does not run this path.

## Portable path

The ray scene is prepared before GPU Scene synchronization. For the first
frame of a new topology the original world walk still runs. The following
frame can consume a matching snapshot. A parallel source-node array maps
each shared local transform to its original material and indexed surfaces.
Flat casters stay in the ray scene. Prototype source rows become templates
and are replaced by selected copies.

The query covers all directions, including behind the camera. It allows
for maximum grid spacing, cell snapping, relocation, a 16 m camera bucket,
continuations and a final finite light segment. This local approximation
can miss long-range occluders. Camera rotation alone does not invalidate
the selection. Changing the bucket or reach invalidates the ray scene key.
The existing hierarchy selector admits at most 65,536 transform rows.
A second cap of 65,536 placed surfaces skips whole placements in selection
order. Neither cap applies to ordinary world casters or bounds traversal
scratch space. Dense overlapping leaves can still be expensive.

The plan builds local surface records once per selected transform span on
each cache miss. The Vulkan fallback expands them to world-space instances
of shared BLASes. The shared TLAS remains visible to any other ray queries
running alongside DDGI. There is no separate GI TLAS or new GPU ABI.

## Validation

1. Compare the same camera path with the flag unset and set. Inspect
   `[DDGIHierarchy]` on cache misses with `TOURMALINE_TRACE=1`. Record tested
   placements, prototype count, admitted placements, surfaces and drops.
2. Place a repeated wall behind the camera and inspect probe irradiance
   while turning. Check mirrored and nonuniform copies against raster.
   Cross a bucket boundary, unload a page, then reload it. Look for stale
   hits, doubled anchors and stalls during acceleration structure builds.
3. Enable RT sun shadows and confirm the original ray scene is restored.
   Compare build time, trace time and peak memory separately. No speedup
   is assumed over the baseline that omitted placed geometry.

## Native RT-MLAS and voxels (future work)

[AMD RT-MLAS](https://gpuopen.com/learn/amd-rt-mlas-vulkan/) offers up to
two middle levels via provisional `VK_AMDX_multi_level_acceleration_structure`.
Check device extension, features, nesting limits and shader support before
selecting this path. Build a prototype MDLAS from local surface BLAS
references. Instance that prototype under a streamed cell MDLAS only when
the cell is stable enough to amortize builds. Put cell transforms in the
TLAS. Keep moving objects separate. A spatial leaf is a query unit and can
change on rebuild, so it is unsuitable as a persistent cache key.

Key reusable GPU objects by geometry generation, opacity bindings, local
transforms and child layout. Retire old generations after in-flight work.
Replace flat instance material lookup with a tested placement and child
mapping before enabling native traversal. Compare hit IDs, normals, distance
and material against the flat path, including masked foliage.

For distant cells, prototype-local sparse voxel bricks could store coverage,
albedo and normals. Keep radiance in world space. Test thin-wall leaks and
foliage transmittance before replacing triangles. Avoid counting both
representations for the same ray segment. Voxel tracing and SVOGI are
separate experiments from acceleration structure reuse.
