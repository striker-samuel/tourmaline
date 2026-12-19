# Third-Party Notices

This project (Tourmaline) is released under the Tourmaline Community License
1.0 (see [`LICENSE.md`](LICENSE.md)). Earlier releases were distributed under
the MIT license, preserved in full (including the embedded Packt notice) at
[`LICENSE-MIT-2026.txt`](LICENSE-MIT-2026.txt); those MIT rights remain in
force for the copies they cover.

Third-party code under `external/` comes in two forms:

- **Unmodified upstream libraries are pinned git submodules** (see
  `.gitmodules`) — each carries its own upstream license in its checkout.
  Every pin was verified byte-exact (EOL-normalized for nlohmann/json)
  against the previously vendored content before the conversion.
- **Locally trimmed/patched trees, unpinnable snapshots, binary packages and
  single-header vendors are vendored** (plain files in this repo); each keeps
  its license file in-tree (linked below), and those licenses apply to the
  respective subdirectories.

All of them are permissive (MIT / Apache-2.0 / BSD / zlib / public domain)
and are compatible with this project's licensing (the Tourmaline Community
License; earlier MIT releases preserved). No copyleft (GPL/LGPL)
code is linked, vendored or submoduled.

## Git submodules (unmodified upstream, pinned)

| Component | Path | License | Pinned commit | Notes |
|---|---|---|---|---|
| [GLM](https://github.com/g-truc/glm) | `external/glm` | [Happy Bunny (MIT-like)](external/glm/copying.txt) | `2d4c4b4d` | Math |
| [nlohmann/json](https://github.com/nlohmann/json) | `external/json` | [MIT](external/json/LICENSE.MIT) | `96c1b52f` | JSON (also required by tinygltf) |
| [meshoptimizer](https://github.com/zeux/meshoptimizer) | `external/meshoptimizer` | [MIT](external/meshoptimizer/LICENSE.md) | `4a6532b7` | Mesh optimization |
| [DirectXTex](https://github.com/microsoft/DirectXTex) | `external/DirectXTex` | [MIT](external/DirectXTex/LICENSE) | `868198cb` | Only the BC block codec TUs compile (BC6H/BC7 payload) |
| [volk](https://github.com/zeux/volk) | `external/volk` | [MIT](external/volk/LICENSE.md) | `eaa61418` | Vulkan loader |
| [SPIRV-Reflect](https://github.com/KhronosGroup/SPIRV-Reflect) | `external/SPIRV-Reflect` | [Apache-2.0](external/SPIRV-Reflect/LICENSE) | `e489e162` | CPU reflection for push/spec readback |
| [JoltPhysics](https://github.com/jrouwe/JoltPhysics) | `external/JoltPhysics` | [MIT](external/JoltPhysics/LICENSE) | `e77f175` (v5.6.0) | CPU rigid-body physics (the scene-tables migration's runtime backend; CPU-only build — no GPU compute/hair, no object stream, no samples/tests) |
| [nanosvg](https://github.com/memononen/nanosvg) | `external/nanosvg` | [zlib](external/nanosvg/LICENSE.txt) | `239e102e` | Editor SVG icons |

## Vendored libraries (compiled into the build)

Kept in-tree rather than submoduled because they are locally modified, carry
a hand-written integration, or are an unpinnable snapshot:

| Component | Path | License | Notes |
|---|---|---|---|
| [Embree](https://github.com/embree/embree) | `external/embree` | [Apache-2.0](external/embree/LICENSE.txt) | Ray-tracing backend for GI/lightmap bakes. Locally trimmed from upstream master (2026-10-01 era, still versioned 4.4.1): docs/tutorials/tests/superbuild removed, `ADD_SUBDIRECTORY(tests)` + `INCLUDE(CPack)` cut from the root CMakeLists; the ARM NEON SIMD headers stay in-tree. Build forces static lib, internal tasking, triangle-only |
| [Clay v0.14](https://github.com/nicbarker/clay/tree/v0.14) | `external/clay` | [zlib/libpng](external/clay/clay.h) | Editor layout, unmodified single header with embedded license |
| [Dear ImGui](https://github.com/ocornut/imgui) | `external/imgui` | [MIT](external/imgui/LICENSE.txt) | Editor/UI; hand-written CMakeLists.txt (upstream ships none) |
| [LZ4](https://github.com/lz4/lz4) | `external/lz4` | BSD-2-Clause (license text in the [`lz4.h`](external/lz4/lz4.h) header block) | Block codec for cooked pak blobs; hand-written minimal CMakeLists.txt (`lz4.{h,c}` only) |
| [Optick](https://github.com/bombomby/optick) | `external/optick` | [MIT](external/optick/LICENSE) | CPU/GPU profiler (optional, `ENABLE_OPTICK`). Locally patched: `src/optick_gpu.vulkan.cpp` (query-pool resolve/submit order fix — recording into a submitted command buffer trips validation) + a cmake_minimum_required bump |
| [SDL3](https://github.com/libsdl-org/SDL) 3.4.16 | `external/SDL3-3.4.16` | [zlib](external/SDL3-3.4.16/LICENSE.txt) | Windowing/input/audio. Windows: the prebuilt dev package (include/ + lib/ + cmake/); Linux: the source tree (same release), built as a subproject when no system SDL3 exists |
| [SQLiteCpp](https://github.com/SRombauts/SQLiteCpp) | `external/SQLiteCpp` | [MIT](external/SQLiteCpp/LICENSE.txt) | RAII wrapper over sqlite3 (editor artifact DB). Unpinnable mixed snapshot (content-identical on 25/26 files; LICENSE/README and a few headers at older states) |
| SQLite3 (amalgamation) | `external/SQLiteCpp/sqlite3` | Public Domain | `sqlite3.{h,c}` |
| [xatlas](https://github.com/jpcy/xatlas) | `external/xatlas` | [MIT](external/xatlas/LICENSE) | Lightmap UV2 chart+pack; hand-written CMakeLists.txt builds only the self-contained core (bundled OpenFBX license in-tree) |
| [zlib](https://zlib.net) | `external/zlib` | [zlib](external/zlib/LICENSE) | CRC/reference only (not wired into the build); unpinnable develop-branch snapshot |
| [VulkanMemoryAllocator](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator) | `external/VulkanMemoryAllocator` | MIT (see header notice) | `vk_mem_alloc.h` |
| [tinygltf](https://github.com/syoyo/tinygltf) | `external/tinygltf` | MIT (see header notice) | `tiny_gltf.h` (source_import tool) |
| [tinyobjloader](https://github.com/tinyobjloader/tinyobjloader) | `external/tinyobjloader` | MIT (see header notice) | `tiny_obj_loader.h` v2.0.0rc13 (source_import's OBJ source adapter) |
| [stb](https://github.com/nothings/stb) | `external/stb` | Public Domain / MIT (see header notices) | `stb_image.h`, `stb_image_write.h` |
| [miniaudio](https://github.com/mackron/miniaudio) 0.11.26 | `external/miniaudio` | [MIT-0 / public domain](external/miniaudio/LICENSE) | `miniaudio.h` — the audio DSP/node-graph core (device-less: SDL3 keeps the device, paks keep the content; impl TU in `engine/src/Audio/miniaudio_impl.cpp`, feature macros in `engine/src/Audio/miniaudio_config.h`) |
| [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) 1.4.357 | `external/vulkan-headers` | Apache-2.0 | Linux-only fetch: the full 1.4 symbol set ahead of older distro `libvulkan-dev` headers (Ubuntu 24.04 ships 1.3.275); the loader stays the system's |
| [DirectX-Headers](https://github.com/microsoft/DirectX-Headers) v1.619.5 | `external/directx-headers` | MIT | Linux-only fetch: DirectXTex's non-Win32 path includes its `wsl/winadapter.h` + `directx/d3d12.h` (Windows uses the SDK's own) |
| [DirectXMath](https://github.com/microsoft/DirectXMath) jun2026 | `external/directxmath` | MIT | Linux-only fetch: DirectXTex's `DirectXPackedVector.h`/`DirectXMath.h` |
| sal.h (dotnet PAL copy) | `external/directxmath/Inc/sal.h` | [MIT (.NET Foundation)](https://github.com/dotnet/runtime) | The SAL annotation header Microsoft's own DirectXMath WSL CI uses (`dotnet/runtime` PAL, v8.0.1) — required by DirectXMath on non-Windows |

## Prebuilt binaries vendored for the build/run

| Component | Path | License | Notes |
|---|---|---|---|
| Microsoft DXC (DirectXShaderCompiler) v1.9.2607 | `external/dxc` | [Apache-2.0 w/ LLVM exceptions](external/dxc/LICENSE-LLVM.txt), [MIT](external/dxc/LICENCE-MIT.txt), [MS](external/dxc/LICENSE-MS.txt) | Windows: `dxc.exe`/headers prebuilt package (the build itself uses the Vulkan SDK's `dxc.exe` at `%VULKAN_SDK%/Bin`); the engine links the in-process `dxcompiler.dll`. Linux: the official Linux package — `bin/dxc` (build-time shader compiles) + `lib/libdxcompiler.so` (the in-process compiler the engine links) + the `dxcapi.h`/`WinAdapter.h` headers from the release tag |
| NVIDIA Streamline SDK 2.14.1 | `external/streamline` | [license.txt (MIT-style)](external/streamline/license.txt) + [NSight Perf SDK](external/streamline/license.txt) | Interposer + Reflex runtimes (`sl.*.dll`, `NvLowLatencyVk.dll`) redistributed with the required notices: [`reflex.license.txt`](external/streamline/bin/x64/reflex.license.txt), [`3rd-party-licenses.md`](external/streamline/3rd-party-licenses.md). The NGX snippet `nvngx_dlss.dll` (~56 MB) is NOT redistributed — it is fetched separately by devs ([how](external/streamline/bin/x64/README.md)); its license terms ([`nvngx_dlss.license.txt`](external/streamline/bin/x64/nvngx_dlss.license.txt)) stay vendored for whoever fetches it. Optional at runtime: if absent, the engine simply runs without DLSS-SR (verified: native render extent, Reflex/PCL unaffected, clean exit). DLSS features need NVIDIA hardware. |

## Ported / embedded code and data (source kept in-tree)

- [Roboto](https://github.com/googlefonts/roboto) (Google) — Apache-2.0 (`Roboto-Medium.ttf`, the engine UI font): tracked at `app/content/fonts/` with the license note in-tree ([`Roboto-Medium.LICENSE.txt`](app/content/fonts/Roboto-Medium.LICENSE.txt)); synced next to the exe as `content/fonts/` by the build. The tonemap LUT strip (`app/content/luts/neutral.png`) is engine-generated data (no third-party rights).
- [SMAA](https://github.com/iryoku/smaa) — Enhanced Subpixel Morphological Antialiasing, by Jorge Jimenez, Jose I. Echevarria, Belen Masia, Fernando Navarro and Diego Gutierrez (2013) — MIT License. Used for the SMAA 1x / T2x antialiasing chain: the shader core is ported in `engine/shaders/smaa.hlsli`, and the precomputed area/search lookup tables are embedded byte-exact in `engine/include/Engine/Rendergraph/smaa_area_tex.h` and `smaa_search_tex.h`.
- [Mastering Graphics Programming with Vulkan](https://github.com/PacktPublishing/Mastering-Graphics-Programming-with-Vulkan) — MIT License. The scene format is derived from its scene description format (the `Portions Copyright (c) 2022 Packt` headers in `engine/src/Scene/` + `engine/include/Engine/Scene/`); also a technique reference for the deferred shadow-map (DPS) work. Nothing is vendored under `external/` — the license text is embedded in the third-party notice in [`LICENSE-MIT-2026.txt`](LICENSE-MIT-2026.txt).
- `vk_format_utils.h` (LunarG/Khronos/Valve, Apache-2.0, the SDK-generated header) — tracked at `external/vk-headers-extra/vulkan/utility/vk_format_utils.h` (generated by LunarG's `format_utils_generator.py`; copied from the Vulkan SDK 1.4.357). Covers distro `libvulkan-dev` packages that trim the `vulkan/utility/` headers (Ubuntu 24.04); only appended to the include path when the system Vulkan headers lack it (see `engine/CMakeLists.txt`).

## Separately distributed demo content (not under the Tourmaline engine license)

The three demo assets below are derived from third-party content and
distributed separately (the rolling `demo-content` release). Their full
attribution and licensing notices follow. These notices concern the derived
demonstration content only; they do **not** change the license of the
Tourmaline engine or grant new rights in the source models.

### Sponza demo

This notice concerns **Sponza-derived demonstration content**, including the
`sponza_10.tapp` / `sponza_10-*.pak` files published under Tourmaline's
[rolling `demo-content` release](https://github.com/striker-samuel/tourmaline/releases/tag/demo-content),
and the Sponza screenshots in the Tourmaline README. It does **not** change
the license of the Tourmaline engine or grant any new rights in the model.

#### Original asset and contributors

The Tourmaline maintainer identifies the starting point as the Sponza glTF
model in [Khronos glTF Sample Assets](https://github.com/KhronosGroup/glTF-Sample-Assets/tree/main/Models/Sponza),
subsequently modified and processed for the Tourmaline demo.

The [Khronos Sponza documentation](https://github.com/KhronosGroup/glTF-Sample-Assets/blob/main/Models/Sponza/README.md)
records the following source history and credits:

- **Marko Dabrovic** — original Sponza model (2002).
- **Frank Meinl / Crytek** — the revised Sponza Atrium model (2010).
  The [Khronos model metadata](https://github.com/KhronosGroup/glTF-Sample-Assets/blob/main/Models/Sponza/metadata.json)
  identifies **Crytek** as the copyright owner (© 2016).
- **Morgan McGuire** — modifications to Crytek's OBJ export (2011),
  as recorded in the upstream texture archive's copyright notes.
- **Alexandre Pestana** — Sponza PBR texture work used by the Khronos
  version; see the [source notes](https://github.com/KhronosGroup/glTF-Sample-Assets/blob/main/Models/Sponza/README.md).
- **Khronos glTF Sample Assets contributors** — the published glTF
  adaptation and documented texture/material processing. The upstream
  model metadata does not identify an individual glTF adapter, so no
  individual authorship is asserted here.

#### Tourmaline-specific work

- **Samuel Martin (Tourmaline maintainer)** — performed the conversion
  of source textures to KTX for this demo, per the maintainer's account.
- **Tourmaline project** — scene adjustments and conversion/cooking into
  the engine's packaged `.tapp` / `.pak` demonstration format.

These processing and packaging credits **do not replace** the rights or
attribution attached to the original geometry and textures.

#### License status — important

The Khronos model's [per-model LICENSE.md](https://github.com/KhronosGroup/glTF-Sample-Assets/blob/main/Models/Sponza/LICENSE.md)
identifies the **CRYENGINE Limited License Agreement** for model-associated
text, images and binary files. Its **CC BY 4.0** designation covers the
license and other *metadocumentation*, **not** the model or textures as a whole.
The upstream [license reference](https://github.com/KhronosGroup/glTF-Sample-Assets/blob/main/LICENSES/LicenseRef-CRYENGINE-Agreement.txt)
points to [Crytek's terms](https://www.cryengine.com/ce-terms).

An [open Khronos issue (#172)](https://github.com/KhronosGroup/glTF-Sample-Assets/issues/172)
raises a specific concern about whether that Crytek-derived asset may
be redistributed outside CRYENGINE. This is a **reported, unresolved
licensing concern**, not a legal ruling. The attribution here is **not**
a claim that redistribution of Tourmaline's cooked Sponza pak is
authorized, and packaging the data or converting textures to KTX
does not change the upstream rights.

Before any new publication of the demo, verify the exact source
files, any independent texture licenses, and permission to
redistribute the resulting content. If needed, replace it with
a source whose license explicitly covers the intended use.

This is a provenance and credits record, **not legal advice**.

### Bistro demo

This notice concerns **Bistro-derived demonstration content**, including the
`bistro_static.tapp` / `bistro_static-*.pak` files published under Tourmaline's
[rolling `demo-content` release](https://github.com/striker-samuel/tourmaline/releases/tag/demo-content),
and any Bistro screenshots in the Tourmaline README. It does **not** change
the license of the Tourmaline engine or grant any new rights in the model.

#### Original asset and contributors

The scene is the **Amazon Lumberyard Bistro** (exterior), released as part of
NVIDIA's [Open Research Content Archive (ORCA)](https://developer.nvidia.com/orca/amazon-lumberyard-bistro):

- **Title** — Amazon Lumberyard Bistro, Open Research Content Archive (ORCA).
- **Author / copyright** — Amazon Lumberyard.
- **Year** — 2017.
- **Origin** — revealed at the 2017 Game Developers Conference as an
  Amazon Lumberyard engine feature demo; subsequently released to the
  research community through ORCA.

#### License

The Bistro scene is provided under the
[Creative Commons Attribution 4.0 International (CC BY 4.0)](https://creativecommons.org/licenses/by/4.0/)
license. Redistribution is permitted provided the attribution above is
retained.

#### Tourmaline-specific work

- **Samuel Martin (Tourmaline maintainer)** — converted the source textures
  to KTX and imported the scene as glTF for the Tourmaline pipeline.
- **Tourmaline project** — scene conversion and cooking into the engine's
  packaged `.tapp` / `.pak` demonstration format (the static-root +
  LOD + meshlet cook).

These processing and packaging credits **do not replace** the attribution
attached to the original geometry and textures, which remains with Amazon
Lumberyard under CC BY 4.0.

This is a provenance and credits record, **not legal advice**.

### Animated Knight demo

This notice concerns the **Animated Knight** demonstration content, including
the `knight*.pak` files published under Tourmaline's rolling `demo-content`
release and any Knight screenshots in the Tourmaline README. It does **not**
change the license of the Tourmaline engine or grant any new rights in the
model.

#### Original asset

The model is the **Animated Knight**, one of the professionally created
assets in Intel's **GPU Research Samples Library** (a fully rigged character
with example animations; source shipped as Autodesk Maya, Alembic (ABC), FBX
and USD):

- **Title** — Animated Knight, Intel GPU Research Samples Library.
- **Author / copyright** — Intel Corporation.
- **Origin** — <https://www.intel.com/content/www/us/en/developer/topic-technology/graphics-processing-research/samples.html>
- **Citation** — if used in a publication, cite the Intel Sample Library:

  ```bibtex
  @misc{intel-samples,
    Author = {Intel Corporation},
    Year = {2022},
    Note = {https://www.intel.com/content/www/us/en/developer/topic-technology/graphics-processing-research/samples.html},
    Title = {Intel Sample Library}
  }
  ```

#### License

Downloads from the Intel GPU Research Samples Library are made available
under the **Creative Commons Attribution 4.0 International (CC BY 4.0)**
license. Redistribution is permitted provided the attribution above is
retained.

#### Tourmaline-specific work

- **Samuel Martin (Tourmaline maintainer)** — converted the source to glTF
  (Blender glTF I/O v4.5) for the Tourmaline pipeline and re-bound the
  deform-joint constraints to the evaluated pose.
- **Tourmaline project** — import, meshlet cook (`--meshlet-split-factor
  2.0`) and packaging into the engine's `.pak` demonstration format.

These processing and packaging credits **do not replace** the attribution
attached to the original rig, which remains with Intel under CC BY 4.0.

This is a provenance and credits record, **not legal advice**.

## Not vendored, but required at build time

- [KTX-Software](https://github.com/KhronosGroup/KTX-Software) — Apache-2.0. Located via `find_package(Ktx)` (`KTX_ROOT` env or `-DKtx_DIR`; note the capital-K package name — KTX 4.3+ ships `KtxConfig.cmake`, case-sensitive on Linux). Not redistributed with this repo.
- [Vulkan SDK](https://vulkan.lunarg.com) — DXC (`%VULKAN_SDK%/Bin/dxc.exe`) compiles the HLSL to SPIR-V on Windows. Not redistributed with this repo. (Linux uses the pinned DXC package + the system loader instead.)
