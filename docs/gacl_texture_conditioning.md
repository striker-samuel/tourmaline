# GACL texture conditioning: integration RFC and offline probe

## Why

Microsoft's [Game Asset Conditioning Library](https://github.com/microsoft/Game-Asset-Conditioning-Library) (MIT; API reviewed at commit `4411404a9917651a4ee55d050741739268b964c5`) offers block-level entropy reduction (BLER), experimental component-level entropy reduction (CLER), and reversible BCn shuffle + Zstd. The opportunity is to reduce shipped bytes and I/O, not to replace Tourmaline's BC encoder or assume reduced GPU residency: BC blocks retain their byte length after BLER.

Tourmaline already encodes BC1/3/4/5/7 in `tools/source_import/src/tex_transcode.cpp`, generates gamma-aware mips, writes KTX2, and applies KTX2 Zstd supercompression. The shared .texture import path is `ImportTextureAssetToCluster` in `tools/source_import/src/asset_export.cpp`. Source KTX2 is verbatim. The SMPA package contract (which preserves the SMP8 page layout), page CRC, content-addressed publication, and stable asset identities must remain intact.

## Phase 0 (this PR): standalone Windows measurement tool

`tools/gacl_probe` is a separate CMake project. It uses GACL's official CMake package, with CLER disabled in the vcpkg manifest, and DirectXTex to decode existing BC blocks. It intentionally does not link Tourmaline's vendored codec or modify the root CMake project. Windows x64/MSVC is the first target; Linux and embedded game builds remain untouched.

Input is a single 2D single-mip BC1/BC3/BC7 color DDS (UNORM or SRGB), max 4096x4096. Normal maps, scalar data, arrays, cubemaps, HDR, and arbitrary KTX2 inputs are not supported by this probe. Only run it on color textures. The tool:

1. Measures baseline BC bytes with GACL raw Zstd compression and an uncompressed fallback.
2. Decodes the original BC pixels; groups RGBA into 4x4 blocks in the original block order; applies BLER with a fixed 25% unique-block reduction target and upstream error defaults.
3. Independently decodes the candidate, computes RGB PSNR against the original BC-decoded image, and checks alpha exactly.
4. Selects the candidate only if PSNR is at least 40 dB, alpha is unchanged and compressed bytes are strictly smaller. Otherwise writes the original BC bytes. Tiny levels skip BLER.
5. Writes a separate ordinary DDS and reports raw, baseline, candidate and selected stored byte counts. It refuses to overwrite an existing output.

The output DDS is not itself Zstd-compressed, and the reported sizes are the raw-stream GACL measurement, not KTX2 or SMPA package savings. PSNR is in decoded byte space (not perceptual or linear-light quality). No shipping default changes. No runtime shuffle or DirectStorage dependency.

### Build / run

From a VS 2022 x64 Native Tools terminal, with CMake, Ninja, Git and a standalone vcpkg checkout. Use a separate pinned GACL checkout to supply the upstream overlay if the registry port is unavailable at the pinned baseline (the overlay builds its own checkout). Use the matching toolset triplet.

```powershell
git clone https://github.com/microsoft/Game-Asset-Conditioning-Library.git C:/deps/gacl
git -C C:/deps/gacl checkout 4411404a9917651a4ee55d050741739268b964c5
cmake -S tools/gacl_probe -B out/gacl-probe -G Ninja `
  -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake `
  -DVCPKG_OVERLAY_PORTS=C:/deps/gacl/build/overlays `
  -DVCPKG_OVERLAY_TRIPLETS=C:/deps/gacl/build/triplets `
  -DVCPKG_TARGET_TRIPLET=x64-windows-v143-static-md
cmake --build out/gacl-probe
ctest --test-dir out/gacl-probe --output-on-failure
out/gacl-probe/TourGaclProbe.exe input.dds conditioned.dds
```

For v145, use a VS 2026 developer terminal and the upstream v145 triplet instead. The baseline is copied from upstream's consumer sample. Keep the probe build outside the source tree. No models or ONNX download are required by the core-only manifest.

## Easy wins (low risk)

- Establish a repeatable corpus of opaque albedo and emissive BC1/BC7 textures; export the same mips to DDS for the probe. Record source hash, encoder version, GACL version, platform, raw and Zstd sizes, PSNR, and elapsed time. Include flat, noisy, high-frequency, alpha-cutout and non-power-of-two fixtures.
- Build a package discovery and link smoke gate on Windows. The self-test exercises actual BC1 encode, GACL compression and BLER, repeated output equality, alpha and size guard invariants.
- Compare no-conditioning baseline vs BLER. Measure baseline GACL Zstd as a separate experiment from existing KTX2 Zstd; do not compare unlike codecs as though they were identical.
- Keep default and Linux build dependency-free. Record license and upstream revision in dependency notices before any shipping linkage.

Acceptance: standalone builds with the documented pinned dependencies; CTest passes; repeat corpus runs match bit-for-bit on the same toolset; missing package fails at configure; unsupported input or existing output fails loudly; default Tourmaline builds and existing tests are unchanged.

## Medium wins (offline production integration)

- Introduce an explicit per-texture conditioning policy (`off` default, `bler` opt-in) in .texture serialization, editor inspector and source import API. Use the existing shared transcoder seam immediately after BC block encode, before `ktxTexture_SetImageFromMemory`. Use a decoded BC reference, not the pre-encode source pixels, to measure incremental loss; process each mip independently.
- Preserve the standard KTX2 container and normal Zstd supercompression. Do not write shuffled bytes as valid BC KTX2. Skip source KTX2 unless a separate explicit reimport operation is designed. Never silently condition normals, masks, data maps, HDR or GI assets. Keep authored source files immutable.
- Resolve dependency ownership: prevent duplicate DirectXTex symbols and CRT mismatches, pin GACL and Zstd versions, keep any Windows-only build option OFF, and reject requested-but-unavailable conditioning rather than silently changing outputs.
- Include conditioning mode, parameters, backend/version and encoder version in the texture conversion hash, artifact-cache recipe keys and derived metadata. Stable logical identity must not change; content digest and publication keys must reflect the actual bytes. Audit sidecar lookup and editor/CLI parity.
- Add a deterministic report comparing full KTX2 and full SMPA package sizes, cold cook time, cache-hit recook, CPU decode, upload and VRAM. Gate candidate selection on actual KTX2 serialized size, not the probe's raw Zstd estimate.
- Add CPU tests for BC1/3/7, odd dimensions, one-pixel mip tails, colorspace, alpha, deterministic cache invalidation, no-op fallbacks, and corrupt input. Add visual comparisons for albedo and emissive against baseline at multiple distances using existing capture tooling.

Proposed acceptance gates (targets, not measured claims): default OFF preserves baseline KTX2 bytes and cache behavior; same settings and pinned toolset reproduce bytes across two clean cooks; every accepted mip meets RGB PSNR >=40 dB and alpha exact, with perceptual/visual review; selected serialized KTX2 is never larger than baseline; representative color corpus achieves >=5% median KTX2 byte savings before considering a broader rollout; report p50/p95 cook time and investigate >2x p95 regression; every package passes CRC and full package validation and both Windows and Linux Vulkan loads.

## Hard wins (separate RFCs; not in this PR)

- Reversible shuffle + Zstd: GACL-supported transform IDs need explicit versioned metadata, unshuffle after decompress and before GPU consumption. Design a CPU reference decoder and Vulkan compute path (or a separately gated Windows DirectStorage path), with byte-exact round-trip and fallback. Never label transformed bytes as ordinary KTX2. Audit SMPA slot addressing, page integrity and pager budgets; decide whether this requires a new package version and recook policy. Do not make DirectStorage mandatory.
- DirectStorage 1.4/hardware Zstd offload: prototype only after end-to-end format support; compare current pager positional reads with overlapped decompression/upload on supported hardware. Gate capability at startup; keep portable CPU/Vulkan fallback, cancellation, CRC and device-loss semantics.
- CLER/ML RDO: experimental, model/runtime dependencies, model provenance and reproducibility. Evaluate independently, color only, with opt-in profiles and deterministic cache keys; no implicit ONNX downloads in a normal build.
- Explore GACL's bounded-window Zstd for geometry/audio as a distinct codec experiment, measuring existing LZ4/package behavior and not confusing texture transforms with general compression.

Proposed acceptance: byte-exact unshuffle on every supported transform/format, malformed and truncated stream rejection, cross-platform fallback parity, no silent format/version mismatches, no pager resident-budget regressions, measured end-to-end improvement (target >=10% lower p95 cold texture-ready latency on declared hardware or >=10% additional texture storage reduction versus medium phase), and no significant frame-time regression. Establish results on at least two representative projects with cold/warm caches and fixed hardware/driver/toolset.

## Validation checklist

- [ ] Windows x64 Release standalone configure/build and CTest; optional matching v145 test.
- [ ] Run real BC1/3/7 DDS corpus including odd dimensions and alpha; compare decoded outputs and check accepted/fallback behavior.
- [ ] Exercise corrupt inputs, unsupported formats, oversized dimensions, multi-mip/array/cubemap rejection, and no-overwrite handling.
- [ ] Record elapsed cook/probe time, compressed byte counts, quality, toolset and pinned revisions; publish reproducible inputs.
- [ ] Run existing Tourmaline text integrity and baseline CPU asset/pak tests; verify Linux/default root build is unchanged.
- [ ] Review license, transitive dependency and CRT ownership before integrating into source_import.
- [ ] Medium/hard phases require their own tests and review; no performance wins are claimed by this PR.

## Known limitations

This PR is a first executable experiment, not completed production integration. It does not expose GACL in the editor or normal cook path, alter .texture or SMPA, directly ingest KTX2, or implement runtime shuffle/DirectStorage. Windows native build and corpus measurements must be run by CI or a developer with the pinned SDK/dependencies; they were not run while authoring this change.
