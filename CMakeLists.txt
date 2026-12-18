# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.20)
# Build hygiene: this repo is Ninja-only and
# out-of-source. In-source configures pollute the tree (CMakeCache.txt,
# *.vcxproj, Testing/, Debug/ next to the sources) and the Visual Studio
# generator breaks the Ninja-configured out/build/<config> dirs.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  message(FATAL_ERROR "In-source builds are forbidden: configure out-of-source "
    "with Ninja, e.g. cmake -B out/build/x64-Release -G Ninja "
    "-DCMAKE_BUILD_TYPE=Release . (If you already configured in-source, "
    "delete CMakeCache.txt + CMakeFiles/ + Testing/ from the source root.)")
endif()
if(CMAKE_GENERATOR MATCHES "Visual Studio")
  message(FATAL_ERROR "The Visual Studio generator is unsupported: use Ninja "
    "(-G Ninja). See AGENTS.md.")
endif()
project(Tourmaline LANGUAGES C CXX)

# Keep the ordinary Release preset lean for shipping. Opt in to native PDBs
# for optimized diagnostic builds without changing Release /O2 /Ob2 /DNDEBUG.
# /DEBUG disables some linker optimizations by default; restore Release's
# /OPT:REF and /OPT:ICF so the symbols flavor keeps shipping code generation.
option(TOURMALINE_NATIVE_SYMBOLS
    "Emit MSVC PDBs for optimized Release builds" OFF)
if(MSVC AND TOURMALINE_NATIVE_SYMBOLS)
    add_compile_options("$<$<CONFIG:Release>:/Zi>")
    add_link_options(
        "$<$<CONFIG:Release>:/DEBUG:FULL>"
        "$<$<CONFIG:Release>:/INCREMENTAL:NO>"
        "$<$<CONFIG:Release>:/OPT:REF>"
        "$<$<CONFIG:Release>:/OPT:ICF>"
    )
endif()

# SUBPROJECT-SAFE self-references: game hosts (F:/REPOS/asteroids,
# spybotics_tourmaline) add_subdirectory() this tree through a pinned git
# submodule — CMAKE_SOURCE_DIR/CMAKE_BINARY_DIR are THEIR roots there, so
# every in-tree path keys off these instead. TOURMALINE_IS_TOP_LEVEL gates
# the repo-only extras (the viewer app, editor, cook tools, tests,
# samples): a game host builds the engine + source_import + the shader
# target + nothing else.
set(TOURMALINE_SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR})
set(TOURMALINE_BINARY_DIR ${CMAKE_CURRENT_BINARY_DIR})
# The EXE ROOT: hosts (cmake/HostSetup.cmake), the editor, and the embedded
# game-host cook tools all set RUNTIME_OUTPUT_DIRECTORY to the TOP-LEVEL
# build dir (CMAKE_BINARY_DIR), and Windows loads a staged runtime DLL from
# the exe dir only. In a top-level engine build this equals the engine
# binary dir above; when a game repo embeds this tree (add_subdirectory
# through a pinned submodule) the exes run from the GAME's build root while
# this tree's own binary dir sits one level deeper. Shared-runtime DLL
# staging (DXC, OptickCore, SDL3, prebuilt Embree + its TBB, Aftermath)
# must therefore target CMAKE_BINARY_DIR or the embedded Cook/GiBaker/Pak/
# Project tools fail to launch (0xC0000135, DLL not found).
set(TOURMALINE_RUNTIME_DIR ${CMAKE_BINARY_DIR})
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  set(TOURMALINE_IS_TOP_LEVEL ON)
else()
  set(TOURMALINE_IS_TOP_LEVEL OFF)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# No C++20 modules in this tree. Scanning would otherwise run in subprojects
# with a newer cmake_minimum (meshoptimizer) and need clang-scan-deps, which
# Clang installs do not always ship.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

# Vendored-dependency staleness gate: an out-of-git external/ tree that was
# fetched from an OLDER install_dependencies pin (a `git pull` never touches
# those trees) is refused HERE, with the re-fetch command, instead of failing
# later as a compile error inside engine code. See cmake/DependencyStamps.cmake.
include(cmake/DependencyStamps.cmake)
tourmaline_check_vendored_dependencies()

# Vulkan#
#--- Rendering backend ------------------------------------------------------

set(ENGINE_BACKEND "Vulkan" CACHE STRING "Rendering backend")
find_package(Vulkan REQUIRED)

# Full Vulkan headers on Linux: several engine symbols are 1.4-era while
# distro libvulkan-dev packages ship older trimmed headers (Ubuntu 24.04:
# 1.3.275). install_dependencies.sh pins the same Vulkan-Headers the
# Windows SDK uses (1.4.357) into external/vulkan-headers; the interface
# lib below puts them ahead of the system headers for every engine
# consumer (the LOADER stays the distro's - backwards compatible).
# Windows compiles against its SDK's own headers.
if(NOT WIN32)
    if(NOT EXISTS "${TOURMALINE_SOURCE_DIR}/external/vulkan-headers/include/vulkan/vulkan.h")
        message(FATAL_ERROR "external/vulkan-headers missing: run install_dependencies.sh "
            "(pins Vulkan-Headers 1.4.357 for the full symbol set)")
    endif()
    add_library(vulkan_headers_iface INTERFACE)
    target_include_directories(vulkan_headers_iface INTERFACE
        "${TOURMALINE_SOURCE_DIR}/external/vulkan-headers/include")
endif()

include(FetchContent)

# MeshOptimizer (pinned git submodule)
add_subdirectory(external/meshoptimizer)

# xatlas (vendored chart + pack core for lightmap UV2 atlases)
add_subdirectory(external/xatlas)

# DirectXTex BC codecs (pinned git submodule; only the block
# codec translation units compile — the sglm BC6H payload uses
# D3DXEncodeBC6HU/D3DXDecodeBC6HU, cook + load-side only)
add_library(directxtex_bc STATIC
	external/DirectXTex/DirectXTex/BC.cpp
	external/DirectXTex/DirectXTex/BC4BC5.cpp
	external/DirectXTex/DirectXTex/BC6HBC7.cpp
)
target_include_directories(directxtex_bc PUBLIC external/DirectXTex)
# DirectXTex's non-Win32 path (DirectXTexP.h + BC.h) includes microsoft/
# DirectX-Headers' wsl/winadapter.h + directx/d3d12.h and DirectXMath's
# DirectXPackedVector.h/DirectXMath.h (all fetched by
# install_dependencies.sh); the _WIN32 path keeps using the SDK headers.
# INTERFACE lib: PRIVATE-linking it into the STATIC directxtex_bc spreads
# the usage requirements to every consumer that compiles DirectXTex
# headers (engine, source_import, ...). wsl/stubs carries the Linux
# COM/Windows-type shims (unknwn.h etc. - that is how DirectX-Headers'
# own WSL CI builds); sal.h (directxmath/Inc) is the dotnet PAL copy
# Microsoft's DirectXMath WSL CI uses.
if(NOT WIN32)
    add_library(directxtex_nonwin_iface INTERFACE)
    target_include_directories(directxtex_nonwin_iface INTERFACE
        external/directx-headers/include
        external/directx-headers/include/wsl/stubs
        external/directxmath/Inc)
    # PUBLIC: every consumer that compiles DirectXTex headers sees the
    # chain (engine's bc6h.cpp, source_import's tex_transcode.cpp, ...).
    target_link_libraries(directxtex_bc PUBLIC directxtex_nonwin_iface)
endif()
target_compile_features(directxtex_bc PRIVATE cxx_std_20)
# Third-party TU: silence everything (the upstream source is unmodified).
if(MSVC)
	target_compile_options(directxtex_bc PRIVATE /W0)
else()
	target_compile_options(directxtex_bc PRIVATE -w)
endif()

# LZ4 (vendored block codec for cooked pak blobs)
add_subdirectory(external/lz4)

# Embree ray-tracing backend for the bake transport (REQUIRED, not
# optional: the engine links it unconditionally and gates the Embree
# traversal path on SMVK_GI_EMBREE). Two routes:
#
#   PREBUILT (preferred when provided): an official upstream binary
#     package (dynamic embree4 + bundled TBB runtime), located via
#     -DEMBREE_PREBUILT_DIR=<package root> or a system install found by
#     find_package(embree CONFIG). The imported `embree` target matches
#     the source route's name, so the engine link line is identical;
#     the embree4/tbb12/tbbmalloc DLLs stage at the build root (see
#     engine/CMakeLists.txt). The CI uses this on Windows - the Embree
#     TUs are the majority of the full-tree compile time there.
#
#   SOURCE (the fallback): the vendored external/embree tree - upstream
#     master snapshot, 2026-10-01 era (still versioned 4.4.1), trimmed:
#     no docs/tutorials/tests/superbuild. Static lib, internal tasking
#     (no TBB), triangle geometry only (the bake only traces triangles -
#     the rest of Embree's geometry types stay off to keep the build
#     lean). Fetched by install_dependencies.(ps1|sh); see
#     THIRD_PARTY_NOTICES.md.
#
# PREBUILT-FIRST DEFAULT: the vendored Embree source is this tree's
# largest single compile (~400 TUs; ci.yml notes 2.5+ HOURS on the
# AVX-512 kernels without sccache). When EMBREE_PREBUILT_DIR is not set,
# probe the canonical prebuilt locations before paying that cost:
#   1. $ENV{EMBREE_PREBUILT_DIR}  - a machine-wide default, no -D needed
#   2. external/embree-prebuilt   - install_dependencies.ps1 fetches the
#      official 4.4.1 x64 Windows binary package here (subset: bin/lib/
#      include)
#   3. C:/embree                  - the CI cache location (ci.yml/tests.yml)
# Nothing probed -> the vendored source route, exactly as before. The
# probe re-runs whenever EMBREE_PREBUILT_DIR is empty (a package fetched
# AFTER a first configure is picked up on reconfigure); to force the
# source route on a machine with a probed package, remove it (or unset
# $ENV{EMBREE_PREBUILT_DIR}) so the probe finds nothing.
if(NOT EMBREE_PREBUILT_DIR)
    set(_embree_probe "")
    if(DEFINED ENV{EMBREE_PREBUILT_DIR} AND NOT "$ENV{EMBREE_PREBUILT_DIR}" STREQUAL "")
        set(_embree_probe "$ENV{EMBREE_PREBUILT_DIR}")
    elseif(WIN32)
        if(EXISTS "${TOURMALINE_SOURCE_DIR}/external/embree-prebuilt/lib/cmake")
            set(_embree_probe "${TOURMALINE_SOURCE_DIR}/external/embree-prebuilt")
        elseif(EXISTS "C:/embree/lib/cmake")
            set(_embree_probe "C:/embree")
        endif()
    endif()
    if(_embree_probe)
        # A normal variable, deliberately NOT persisted to the cache: a
        # wiped/deleted package dir simply re-falls-back to source on the
        # next configure instead of pointing the cache at a ghost path.
        set(EMBREE_PREBUILT_DIR "${_embree_probe}")
        message(STATUS "Embree: prebuilt package auto-detected at ${_embree_probe} "
            "(pass -DEMBREE_PREBUILT_DIR=\"\" for the vendored source route)")
    endif()
    unset(_embree_probe)
endif()
set(EMBREE_PREBUILT_DIR "" CACHE PATH
    "Prebuilt Embree package root (contains lib/cmake/embree*); overrides the vendored source build")
if(EMBREE_PREBUILT_DIR)
    if(NOT EXISTS "${EMBREE_PREBUILT_DIR}/lib/cmake")
        message(FATAL_ERROR "EMBREE_PREBUILT_DIR does not look like an Embree package root "
            "(expected lib/cmake/ under it): ${EMBREE_PREBUILT_DIR}")
    endif()
    list(PREPEND CMAKE_PREFIX_PATH "${EMBREE_PREBUILT_DIR}")
    message(STATUS "Embree: prebuilt package preferred from ${EMBREE_PREBUILT_DIR}")
endif()
find_package(embree 4 CONFIG QUIET)
if(embree_FOUND)
    message(STATUS "Embree: PREBUILT package (dynamic + TBB; config at ${embree_DIR})")
else()
    message(STATUS "Embree: vendored source tree (static, internal tasking, triangle-only)")
    set(EMBREE_STATIC_LIB ON CACHE BOOL "" FORCE)
    set(EMBREE_TUTORIALS OFF CACHE BOOL "" FORCE)
    set(EMBREE_TASKING_SYSTEM "INTERNAL" CACHE STRING "" FORCE)
    set(EMBREE_GEOMETRY_CURVE OFF CACHE BOOL "" FORCE)
    set(EMBREE_GEOMETRY_SUBDIVISION OFF CACHE BOOL "" FORCE)
    set(EMBREE_GEOMETRY_USER OFF CACHE BOOL "" FORCE)
    set(EMBREE_GEOMETRY_INSTANCE OFF CACHE BOOL "" FORCE)
    set(EMBREE_GEOMETRY_INSTANCE_ARRAY OFF CACHE BOOL "" FORCE)
    set(EMBREE_RAY_MASK OFF CACHE BOOL "" FORCE)
    set(EMBREE_FILTER_FUNCTION OFF CACHE BOOL "" FORCE)
    add_subdirectory(external/embree)
endif()

# SDL3 - windowing, input (keyboard/mouse/gamepad) and audio.
# Windows: the vendored PREBUILT dev package (install_dependencies.ps1
# fetches external/SDL3-3.4.16: include/ + lib/<arch>/ + cmake/ configs).
# Linux: a system/distro SDL3 wins (find_package); when absent, the
# vendored SOURCE tree (install_dependencies.sh fetches the same-version
# source zip into external/SDL3-3.4.16) is built as a subproject.
if(WIN32)
    list(PREPEND CMAKE_PREFIX_PATH "${TOURMALINE_SOURCE_DIR}/external/SDL3-3.4.16")
    set(SDL3_DIR "${TOURMALINE_SOURCE_DIR}/external/SDL3-3.4.16/cmake" CACHE PATH "SDL3 config dir" FORCE)
    find_package(SDL3 CONFIG REQUIRED)
    # IMPORTED_GLOBAL: the host-staging genexes ($<TARGET_FILE:SDL3::SDL3>)
    # evaluate in GAME-HOST scopes (this tree add_subdirectory'd as a
    # submodule) — imported targets are otherwise directory-scoped and
    # invisible outside this tree. SDL3::SDL3 is the config's ALIAS; the
    # GLOBAL property goes on the underlying imported target (the alias
    # resolves through it).
    set_target_properties(SDL3::SDL3-shared PROPERTIES IMPORTED_GLOBAL TRUE)
else()
    find_package(SDL3 CONFIG QUIET)
    if(NOT SDL3_FOUND)
        if(NOT EXISTS "${TOURMALINE_SOURCE_DIR}/external/SDL3-3.4.16/CMakeLists.txt")
            message(FATAL_ERROR "SDL3 not found: install a system SDL3 (distro "
              "package / SDK) or run install_dependencies.sh, which fetches the "
              "3.4.16 source tree into external/SDL3-3.4.16 for an in-tree build.")
        endif()
        message(STATUS "SDL3: building the vendored source tree (external/SDL3-3.4.16)")
        # Shared only (the engine links SDL3::SDL3; the host staging copies
        # the .so next to the exes). SDL_STATIC would double the build for
        # zero consumers.
        set(SDL_SHARED ON CACHE BOOL "" FORCE)
        set(SDL_STATIC OFF CACHE BOOL "" FORCE)
        add_subdirectory(external/SDL3-3.4.16 sdl3-vendored)
    endif()
endif()
# (The SDL3 / Streamline runtime STAGING functions moved to
# cmake/HostSetup.cmake so game hosts can include them from their
# submodule copy of this tree — see the include below.)

# GLM (header-only, pinned git submodule)
add_subdirectory(external/glm)

# --- SQLite (vendored SQLiteCpp + sqlite3 amalgamation) ----------------------
# Backs the editor's artifact cache (registry). Plain static
# libs: sqlite3.c compiled once, the SQLiteCpp RAII wrapper on top. No
# shell/CLI pieces from the upstream project are built.
add_library(sqlite3_amalgamation STATIC external/SQLiteCpp/sqlite3/sqlite3.c)
target_include_directories(sqlite3_amalgamation
    PUBLIC external/SQLiteCpp/sqlite3)
# SQLiteCpp references the extension loader: the OMIT cuts break it.
target_compile_definitions(sqlite3_amalgamation PRIVATE
    SQLITE_ENABLE_COLUMN_METADATA)
if(MSVC)
    # Amalgamation is clean; keep the warning noise down.
    target_compile_options(sqlite3_amalgamation PRIVATE /W0)
endif()

add_library(SQLiteCpp STATIC
    external/SQLiteCpp/src/Backup.cpp
    external/SQLiteCpp/src/Column.cpp
    external/SQLiteCpp/src/Database.cpp
    external/SQLiteCpp/src/Exception.cpp
    external/SQLiteCpp/src/Savepoint.cpp
    external/SQLiteCpp/src/Statement.cpp
    external/SQLiteCpp/src/Transaction.cpp
)
target_include_directories(SQLiteCpp
    PUBLIC
        ${TOURMALINE_SOURCE_DIR}/external/SQLiteCpp/include
)
target_link_libraries(SQLiteCpp PUBLIC sqlite3_amalgamation)
if(MSVC)
    target_compile_options(SQLiteCpp PRIVATE /W3)
endif()


# --- KTX hinting --------------------------------------------------------------
# Users can point CMake at KTX in several ways:
#  1) -Dktx_DIR=/path/to/lib/cmake/ktx
#  2) -DCMAKE_PREFIX_PATH=/path/to/prefix
#  3) Env var KTX_ROOT=/path/to/prefix  (we'll translate it to CMAKE_PREFIX_PATH)
#
# A "prefix" typically contains: include/, lib/, and lib/cmake/ktx/ktxConfig.cmake

if(NOT DEFINED KTX_ROOT AND DEFINED ENV{KTX_ROOT})
  set(KTX_ROOT "$ENV{KTX_ROOT}")
endif()

if(DEFINED KTX_ROOT)
  # Prepend so it wins over system installs
  list(PREPEND CMAKE_PREFIX_PATH "${KTX_ROOT}")
endif()

# Now try to locate the config package. NOTE the capital-K package name:
# KTX-Software ships KtxConfig.cmake (capital K) - Windows' case-insensitive
# filesystem accepts the lowercase spelling, Linux does not.
find_package(Ktx CONFIG REQUIRED)
# IMPORTED_GLOBAL for the same reason as SDL3 above (the host-staging
# genexes evaluate in game-host scopes).
set_target_properties(KTX::ktx PROPERTIES IMPORTED_GLOBAL TRUE)

if(NOT Ktx_FOUND)
  message(FATAL_ERROR
    "KTX not found.\n"
    "Install KTX (KTX-Software) and make sure CMake can find KtxConfig.cmake.\n\n"
    "You can point CMake to it using ONE of:\n"
    "  - Set env var KTX_ROOT to the install prefix (contains include/ and lib/)\n"
    "  - Pass -DCMAKE_PREFIX_PATH=<prefix>\n"
    "  - Pass -DKtx_DIR=<prefix>/lib/cmake/ktx\n\n"
    "Example (PowerShell):\n"
    "  $env:KTX_ROOT='C:/SDKs/ktx'\n"
    "  cmake -S . -B build\n"
  )
endif()

# --- Boost hinting: REMOVED with the fibers backend -------------------------------
# The editor's job pool (editor/src/editor_fibers.cpp) is a plain
# std::thread worker pool now — nothing in the tree links Boost, so no
# stage/BOOST_ROOT hinting is needed (the HISTORY note in that file
# records the fiber-era reasoning and why the refactor went back to OS
# threads).

# nlohmann::json (pinned git submodule; required for tinygltf)
add_subdirectory(external/json)
add_subdirectory(external/volk)  # Vulkan loader (pinned git submodule)
# Single compiled Volk implementation with Win32 WSI entry points.
if(WIN32)
  target_compile_definitions(volk PUBLIC VK_USE_PLATFORM_WIN32_KHR)
endif()

# --- Deferred-shadow debug visualizers (paper 5.3/5.4) -------------------------
# Per-pixel pipeline diagnostics: light culling steps, light-list membership,
# per-Shadow-Tile light counts (see engine/shaders/deferredshadow.hlsli +
# the "DS visualizers" ImGui block). Compiled in via DS_DEBUG_VIZ for the
# App target (app/CMakeLists.txt) and for DXC (CompileShaders.cmake).
#   top-level editor builds (except shipping profile) -> always available
#   embedded/game-only builds -> auto: Debug unless overridden
#   runtime compute shaders use clean base variants when visualization is off
#   -DTOURMALINE_DS_VIZ=ON  -> force ON at any optimization level
#                     (the x64-Release-DSViz CMakeSettings preset: release
#                      -O2 C++ / -O3 shaders WITH visualizers)
#   -DTOURMALINE_DS_VIZ=OFF -> force OFF even in Debug trees
set(TOURMALINE_DS_VIZ "" CACHE BOOL
    "Deferred-shadow debug visualizers (empty = auto: Debug builds only)")

# --- Explicit build profiles -------------------------------------------------
# Distinct build directories are mandatory; never package diagnostics output.
set(TOURMALINE_BUILD_PROFILE "custom" CACHE STRING
    "Profile: custom, shipping, dev, diagnostics")
set_property(CACHE TOURMALINE_BUILD_PROFILE PROPERTY STRINGS custom shipping dev diagnostics)
if(NOT TOURMALINE_BUILD_PROFILE MATCHES "^(custom|shipping|dev|diagnostics)$")
  message(FATAL_ERROR "Unknown TOURMALINE_BUILD_PROFILE: ${TOURMALINE_BUILD_PROFILE}")
endif()
option(TOURMALINE_NSIGHT_MARKERS "Vulkan render-graph pass labels" OFF)
if(NOT TOURMALINE_BUILD_PROFILE STREQUAL "custom")
  if(NOT CMAKE_BUILD_TYPE STREQUAL "Release")
    message(FATAL_ERROR "Profile requires -DCMAKE_BUILD_TYPE=Release (use a separate build directory)")
  endif()
  if(TOURMALINE_BUILD_PROFILE STREQUAL "shipping")
    set(ENABLE_OPTICK OFF CACHE BOOL "" FORCE)
    set(TOURMALINE_SHADER_DEBUG OFF CACHE BOOL "" FORCE)
    set(TOURMALINE_NATIVE_SYMBOLS OFF CACHE BOOL "" FORCE)
    set(TOURMALINE_NSIGHT_MARKERS OFF CACHE BOOL "" FORCE)
    set(TOURMALINE_DS_VIZ OFF CACHE STRING "" FORCE)
  elseif(TOURMALINE_BUILD_PROFILE STREQUAL "dev")
    set(ENABLE_OPTICK OFF CACHE BOOL "" FORCE)
    set(TOURMALINE_SHADER_DEBUG OFF CACHE BOOL "" FORCE)
    set(TOURMALINE_NSIGHT_MARKERS ON CACHE BOOL "" FORCE)
  else()
    set(ENABLE_OPTICK ON CACHE BOOL "" FORCE)
    set(TOURMALINE_SHADER_DEBUG ON CACHE BOOL "" FORCE)
    set(TOURMALINE_NSIGHT_MARKERS ON CACHE BOOL "" FORCE)
  endif()
endif()
message(STATUS "Tourmaline profile: ${TOURMALINE_BUILD_PROFILE}; Nsight labels: ${TOURMALINE_NSIGHT_MARKERS}")

# Resolve visualization after profiles can force shipping settings.
# REVERTED to Debug-auto default (the b640cf15 broadening force-compiled
# DS_DEBUG_VIZ into EVERY shader of every top-level non-shipping tree,
# while plain App's C++ never allocates the viz telemetry buffers - the
# shaders' OOB telemetry stores corrupted host memory and crashed App
# with heap corruption / AVs, 100% reproducible, bisected + isolated).
# Editor-Release diagnostics need TARGET-SCOPED instrumentation (shader
# variants + editor C++ only) before this branch can return - see TODO.
if(TOURMALINE_DS_VIZ)
  set(DS_VIZ_ON ON)
elseif(TOURMALINE_DS_VIZ STREQUAL "" AND CMAKE_BUILD_TYPE MATCHES "Debug")
  set(DS_VIZ_ON ON)
else()
  set(DS_VIZ_ON OFF)
endif()
message(STATUS "Deferred-shadow visualizers: ${DS_VIZ_ON}"
  " (TOURMALINE_DS_VIZ='${TOURMALINE_DS_VIZ}', build type '${CMAKE_BUILD_TYPE}')")


# --- Shader debug information (-Zi) ---------------------------------------------
# Release tree whose shaders carry SPIR-V debug info (names/lines/source
# paths via NonSemantic.Shader.DebugInfo.100 — RenderDoc & friends) instead
# of the lean -Qstrip_debug modules. C++ codegen stays Release (-O2).
#   unset/-DTOURMALINE_SHADER_DEBUG=OFF -> OFF (Release keeps -O3 + strip)
#   Debug trees already carry debug info via their own CompileShaders branch
#   -DTOURMALINE_SHADER_DEBUG=ON -> shaders compile -O3 -Zi -fspv-debug=vulkan
#     in a Release tree (the x64-Release-ShaderDebug CMakeSettings preset).
# NOTE: DXC's -Zi and -Zs are mutually exclusive ("Cannot specify both");
# -Zi is the flag that embeds debug info in the SPIR-V itself, so that is
# what this flavor uses.
set(TOURMALINE_SHADER_DEBUG OFF CACHE BOOL
    "Compile shaders with -Zi SPIR-V debug info in Release trees")
if(TOURMALINE_SHADER_DEBUG AND NOT CMAKE_BUILD_TYPE MATCHES "Debug")
  set(SHADER_DEBUG_ON ON)
else()
  set(SHADER_DEBUG_ON OFF)
endif()
message(STATUS "Shader debug info (-Zi): ${SHADER_DEBUG_ON}"
  " (TOURMALINE_SHADER_DEBUG='${TOURMALINE_SHADER_DEBUG}', build type '${CMAKE_BUILD_TYPE}')")
# True when the SPIR-V this tree ships actually CARRIES that debug info:
# Debug trees do via their own CompileShaders branch (-Od -Zi
# -fspv-debug=vulkan), Release only via SHADER_DEBUG_ON above. Gates the
# driver-side Nsight Aftermath half of crash symbolication: with debug
# info present, the engine asks the NVIDIA driver to generate the
# GPU-machine-code -> SPIR-V line tables at device creation
# (VK_NV_device_diagnostics_config + shader debug info bit, see
# engine/src/Vulkan/impl.cpp device init + TOURMALINE_AFTERMATH=0 kill
# switch). Lean Release trees stay off — driver tables over stripped
# SPIR-V map nothing and only cost pipeline-compile time/memory.
if(SHADER_DEBUG_ON OR CMAKE_BUILD_TYPE MATCHES "Debug")
  set(SHADER_DEBUG_INFO_ON ON)
else()
  set(SHADER_DEBUG_INFO_ON OFF)
endif()

# --- Nsight Graphics SDK integration -------------------------------------------
# Procedural Graphics Capture / GPU Trace triggering + Vulkan frame boundaries
# from inside the engine (Engine/Utils/nsight_gfx.h). The SDK is header-only
# and vendored under external/nsight_graphics_sdk (Apache-2.0); this option
# gates its compile + the TOURMALINE_NGFX_SDK macro. OFF keeps the no-op stubs
# so shipping/custom builds never reference the NVIDIA headers. The SDK's
# library loading resolves the Nsight Graphics install at RUNTIME (no install
# needed to compile).
option(TOURMALINE_NGFX_SDK "Enable the Nsight Graphics SDK integration" OFF)

# --- Optick profiler ----------------------------------------------------------
option(ENABLE_OPTICK "Enable Optick CPU/GPU profiling" ON)
if(ENABLE_OPTICK)
  set(OPTICK_USE_VULKAN ON CACHE BOOL "" FORCE)
else()
  set(OPTICK_USE_VULKAN OFF CACHE BOOL "" FORCE)
endif()
set(OPTICK_USE_D3D12 OFF CACHE BOOL "" FORCE)
set(OPTICK_BUILD_GUI_APP OFF CACHE BOOL "" FORCE)
set(OPTICK_BUILD_CONSOLE_SAMPLE OFF CACHE BOOL "" FORCE)
set(OPTICK_INSTALL_TARGETS OFF CACHE BOOL "" FORCE)
if(NOT ENABLE_OPTICK)
  set(OPTICK_ENABLED OFF CACHE BOOL "" FORCE)
endif()
add_subdirectory(external/optick)

# Shader compile support
set(SHADER_SOURCE_DIR ${TOURMALINE_SOURCE_DIR}/shaders)
set(SHADER_BINARY_DIR ${CMAKE_BINARY_DIR}/shaders)
file(MAKE_DIRECTORY ${SHADER_BINARY_DIR})

# Shader compilation rule (loaded from custom cmake file)
include(cmake/CompileShaders.cmake)

# Shared HOST-EXE setup (runtime dir, DLL staging, content sync, engine
# link, shader dependency — used by app/ and asteroids/; see the function
# header in the file).
include(cmake/HostSetup.cmake)

# Content as code (the recipe pipeline's CMake layer):
# tourmaline_add_project(<Name> RECIPE ...) + tourmaline_attach_project
# (<target> <Name>) — the generated project.h (content ids from the
# asset db) + the on-demand <Name>_paks recipe build.
include(cmake/TourmalineProject.cmake)

# THE VULKAN LINK GUARD (see the module header for the failure record).
# Included BEFORE every target directory so hosts can assert at their own
# site — tourmaline_assert_no_vulkan_import(<target>) — and swept once at the
# end of this file for every final link the tree produces.
include(cmake/VulkanLinkGuard.cmake)

option(TRACE_INCLUDES "Print header include tree while compiling" OFF)

if (CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  if (TRACE_INCLUDES)
    add_compile_options(-H)        # GCC/Clang: show include stack
  endif()
elseif (MSVC)
  if (TRACE_INCLUDES)
    add_compile_options(/showIncludes)  # MSVC: show include stack
  endif()
endif()

# SPIRV-Reflect (pinned git submodule, CPU-only reflection for push/spec readback)
add_library(spirv_reflect STATIC external/SPIRV-Reflect/spirv_reflect.c)
target_include_directories(spirv_reflect PUBLIC
    ${TOURMALINE_SOURCE_DIR}/external/SPIRV-Reflect
    ${TOURMALINE_SOURCE_DIR}/external/SPIRV-Reflect/include
)
set_target_properties(spirv_reflect PROPERTIES C_STANDARD 11 LINKER_LANGUAGE C)

# CPU-only build tool: reflect compiled project HLSL/SPIR-V into a constexpr
# header. This does not depend on a Vulkan device or the engine renderer.
add_executable(tourmaline_shader_header tools/shader_header/main.cpp)
target_compile_features(tourmaline_shader_header PRIVATE cxx_std_20)
target_link_libraries(tourmaline_shader_header PRIVATE spirv_reflect)

# Jolt Physics (pinned git submodule, v5.6.0) — the CPU rigid-body backend
# for the scene-tables migration (docs/scene_tables_migration.md). Initial
# integration: CPU simulation ONLY — no GPU compute/hair (the v5.6
# JPH_USE_* compute backends stay off), none of Jolt's own
# samples/tests/viewer targets, no object-stream RTTI serialization, no
# install rules, no debug renderer / built-in profiler (the engine draws
# colliders with its own line renderer and profiles with Optick; an
# Optick<->JPH_PROFILE bridge can come later as a measured decision).
# Every option is FORCE-pinned in the cache so no host configuration can
# silently flip the engine's physics build.
set(OVERRIDE_CXX_FLAGS OFF CACHE BOOL "" FORCE)              # keep OUR CMAKE_CXX_FLAGS_* (Jolt replaces them when ON, its default)
set(INTERPROCEDURAL_OPTIMIZATION OFF CACHE BOOL "" FORCE)    # no LTO policy change from a vendored lib
set(ENABLE_ALL_WARNINGS OFF CACHE BOOL "" FORCE)             # Jolt's default treats warnings as errors; not enforced on vendored TUs
set(ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(ENABLE_OBJECT_STREAM OFF CACHE BOOL "" FORCE)            # Jolt's RTTI attribute serialization — unused by the engine
set(USE_STATIC_MSVC_RUNTIME_LIBRARY OFF CACHE BOOL "" FORCE) # match the app's dynamic MSVC CRT (/MD)
set(JPH_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)           # static lib inside the engine
set(DOUBLE_PRECISION OFF CACHE BOOL "" FORCE)                # single-precision world (the renderer/GPU side is float)
set(FLOATING_POINT_EXCEPTIONS_ENABLED OFF CACHE BOOL "" FORCE) # Jolt's test machinery; a vendored lib never flips FPE state
# CPU-only: the v5.6 GPU compute/hair backends stay off.
set(JPH_USE_DX12 OFF CACHE BOOL "" FORCE)
set(JPH_USE_VK OFF CACHE BOOL "" FORCE)
set(JPH_USE_MTL OFF CACHE BOOL "" FORCE)
set(JPH_USE_CPU_COMPUTE OFF CACHE BOOL "" FORCE)
# Jolt's own targets (all default ON) — never part of the embed.
set(TARGET_UNIT_TESTS OFF CACHE BOOL "" FORCE)
set(TARGET_HELLO_WORLD OFF CACHE BOOL "" FORCE)
set(TARGET_PERFORMANCE_TEST OFF CACHE BOOL "" FORCE)
set(TARGET_SAMPLES OFF CACHE BOOL "" FORCE)
set(TARGET_VIEWER OFF CACHE BOOL "" FORCE)
# Debug renderer + built-in profiler (both default ON in Debug/Release):
# the engine draws colliders with its own line renderer and profiles with
# Optick; Jolt's versions would be dead weight (an Optick<->JPH_PROFILE
# bridge via JPH_USE_EXTERNAL_PROFILE can come later, measured).
set(DEBUG_RENDERER_IN_DEBUG_AND_RELEASE OFF CACHE BOOL "" FORCE)
set(PROFILER_IN_DEBUG_AND_RELEASE OFF CACHE BOOL "" FORCE)
# Portability baseline: the SSE4.2 floor like the engine's own TUs (no
# /arch: change from a vendored lib). Jolt's AVX/AVX2/FMA paths exist and
# can be re-enabled later as a MEASURED decision.
set(USE_AVX OFF CACHE BOOL "" FORCE)
set(USE_AVX2 OFF CACHE BOOL "" FORCE)
set(USE_AVX512 OFF CACHE BOOL "" FORCE)
set(USE_F16C OFF CACHE BOOL "" FORCE)
set(USE_FMADD OFF CACHE BOOL "" FORCE)
set(USE_LZCNT OFF CACHE BOOL "" FORCE)
set(USE_TZCNT OFF CACHE BOOL "" FORCE)
add_subdirectory(external/JoltPhysics/Build)

add_subdirectory(external/imgui)
add_subdirectory(core)
# Opt in to one development asset store across build configurations.
# Never stage the store or mix build-specific shader packages into it.
set(TOURMALINE_CONTENT_DIR "$ENV{TOURMALINE_CONTENT_DIR}" CACHE PATH "Shared runtime content root (contains paks/, models/, gi/)")
if(TOURMALINE_CONTENT_DIR)
  get_filename_component(TOURMALINE_CONTENT_DIR "${TOURMALINE_CONTENT_DIR}" ABSOLUTE)
endif()
# The development path stays with the build, never in shipped binaries.
file(GENERATE OUTPUT "${TOURMALINE_RUNTIME_DIR}/tourmaline-content-dir.txt"
     CONTENT "${TOURMALINE_CONTENT_DIR}\n")
add_subdirectory(engine)
# Embree backend wiring (see the options block above): the engine links
# the static lib — Embree is the ONLY bake-transport backend (a hard
# dependency; the builtin binned-SAH nodes only back the cold
# ClosestDistance point-query path).
target_link_libraries(engine PRIVATE embree)
# Jolt: PRIVATE — the engine's public API exposes only Tourmaline-owned
# physics handles/descriptions (the migration's hard constraint: no JPH
# types in scene data or public headers); Jolt stays an implementation
# detail of the engine's physics subsystem.
target_link_libraries(engine PRIVATE Jolt)
add_subdirectory(tools/source_import)
add_subdirectory(tools/project_pipeline) # the canonical project pipeline (Project.exe + the editor use it)
add_subdirectory(tools/tooling) # linkable project/package/capture tooling core
# Opt-in native game host for external game repositories embedding Tourmaline.
# The editor/benchmarks/samples remain top-level only.
option(TOURMALINE_ENABLE_GAME_HOST
    "Build native game host and project tools when embedded" OFF)
if(TOURMALINE_IS_TOP_LEVEL OR TOURMALINE_ENABLE_GAME_HOST)
  add_subdirectory(tools/artifact_cache)
  add_subdirectory(tools/project)
  # The full stage-tool spawn set Project.exe build uses (Cook/GiBaker/Pak):
  # an embedded game project without Cook.exe or GiBaker.exe fails its own
  # recipe build at the first Cook stage (bake gi on needs GiBaker).
  add_subdirectory(tools/cook)
  add_subdirectory(tools/gi_baker)
  # pak_cooker BEFORE the hosts: it owns the ENGINE SHADER PACKAGE target
  # (EngineScene_shaderpak over the declared compiled-output list), and
  # HostSetup's deploy branch needs the target to exist at host setup.
  add_subdirectory(tools/pak_cooker)
  add_subdirectory(app)
  add_subdirectory(material_lab) # isolated toon material capture host
endif()
if(TOURMALINE_IS_TOP_LEVEL)
  add_subdirectory(tools/import)
  add_subdirectory(tools/tourinit)
  add_subdirectory(tools/reference_scene) # CPU Embree reference scene renderer for Material Lab
  # Demo content fetch: downloads the rolling 'demo-content' GitHub
  # release (the cooked sponza_10 project - .tapp manifest + its
  # content-addressed pak - and the Animated Knight's knight.pak,
  # SHA-256 verified) into the selected store's paks/ directory
  # so the viewer can launch the demos right after a fresh
  # checkout + build:
  #   cmake --build <build-dir> --target demo_content
  #   App --project content/paks/sponza_10.tapp   (from the build dir)
  #   App --pak content/paks/knight.pak
  # The ~100 MB cooked pak lives in the release, not the git tree (its
  # content-addressed name changes on every recook anyway - see
  # tools/fetch_demo_content.ps1 / .sh for the download + verify logic).
  set(_demo_root "${CMAKE_BINARY_DIR}/content")
  if(TOURMALINE_CONTENT_DIR)
    set(_demo_root "${TOURMALINE_CONTENT_DIR}")
    # Other manifests may still reference older content-addressed paks.
    set(_demo_keep_ps -KeepOld)
    set(_demo_keep_sh --keep-old)
  endif()
  if(WIN32)
    add_custom_target(demo_content
      COMMAND powershell -NoProfile -ExecutionPolicy Bypass
              -File ${CMAKE_SOURCE_DIR}/tools/fetch_demo_content.ps1
              -Dest "${_demo_root}/paks" ${_demo_keep_ps}
      VERBATIM)
  else()
    add_custom_target(demo_content
      COMMAND bash ${CMAKE_SOURCE_DIR}/tools/fetch_demo_content.sh
              "${_demo_root}/paks" ${_demo_keep_sh}
      VERBATIM)
  endif()
  add_subdirectory(tools/pager_bench) # standalone synthetic CPU/disk/Vulkan hardware baseline
  # Only an explicit packaging request materializes a standalone copy.
  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    add_custom_target(pack_content
      COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/tools/pack_content.py"
              --content-dir "${_demo_root}" --app "$<TARGET_FILE:App>"
      DEPENDS App
      VERBATIM)
  endif()
  add_subdirectory(editor)
  # (tools/gi_baker moved into the shared game-host block above: embedded
  # game projects need the GiBaker stage tool for 'bake gi' recipes.)
  add_subdirectory(tools/cubemap_baker)
  add_subdirectory(tools/cubemap_plan) # cascaded world-tile cubemap capture scoping aid (the #338 planner)
  add_subdirectory(tools/gi_decal_audit) # GI bake BVH occlusion audit (decal overlay classification)
  add_subdirectory(tools/pak_append) # append-grow merge of one PakAssetKind from a source pak into another
  add_subdirectory(samples/01_triangle)
  add_subdirectory(samples/02_blur)
  add_subdirectory(samples/03_fuzz) # the target-recreate/deferred-destroy hard fuzzer (see its .cpp header)
  add_subdirectory(samples/04_project_game) # the content-as-code sample (the generated project.h + the on-demand pak cook)
  add_subdirectory(samples/05_grass) # one-million-blade GPU instancing stress sample
  include(CTest)
  add_subdirectory(samples/05_asteroids) # SpriteSet and native GameUI demo over Sponza
  if(BUILD_TESTING)
    add_subdirectory(tests)
  endif()
endif()
# (The GAME HOSTS moved OUT of this repo into their own repos at F:/REPOS —
# asteroids (this tree as a pinned git submodule; the sponza invaders game)
# and spybotics_tourmaline (the standalone C++ battle-sim). This repo keeps
# the engine + the plain App viewer.)

set_property(CACHE ENGINE_BACKEND PROPERTY STRINGS
    "Vulkan"
)

if(ENGINE_BACKEND STREQUAL "Vulkan")
    target_compile_definitions(engine PRIVATE
        ENGINE_VULKAN=1
    )
else()
    message(FATAL_ERROR "Unsupported rendering backend: ${ENGINE_BACKEND}")
endif()

# --- The Vulkan link guard (cmake/VulkanLinkGuard.cmake) --------------------
# Deliberately the LAST thing in this file: it resolves the FINAL link line of
# every exe / shared library / module defined anywhere in this tree, so it has
# to run after every add_subdirectory. It fails the configure when a target
# would link volk and the Vulkan import library (vulkan-1.lib) together - the
# combination that turned volkInitialize()'s dispatch-table assignment into an
# AV write on a code page (the Editor.exe startup crash). Game hosts that embed
# this tree as a submodule call tourmaline_assert_no_vulkan_import(<their exe>)
# at their own target's site; see the module header.
tourmaline_assert_vulkan_link_guard()

