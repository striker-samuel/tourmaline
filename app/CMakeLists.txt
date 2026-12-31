# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

project(App)

set(APP_DIR "${CMAKE_CURRENT_SOURCE_DIR}")

message(STATUS "APP_DIR = ${APP_DIR}")

# ---------------------------------------------------------------------------
# tourmaline_apphost: the pak-viewer HOST as a LIBRARY — the plain
# viewer's own layer (CLI parsing, pak preload/path resolution, world
# loading + scene prep, the viewer host wiring/lifecycle; see
# src/Host.h). App.exe is its thin main; PROJECT EXES (the content-as-
# code sample, samples/04_project_game — and any game built by
# tourmaline_attach_project) link the same host and drive it with their
# own PakAppConfig (mount the project's paks, load the entry scene by
# identity from the generated project.h).
# The engine renders worlds; this library owns everything app-specific.
# Content/shader staging lives in the shared cmake/HostSetup.cmake (see
# the root CMakeLists include).
# ---------------------------------------------------------------------------
add_library(tourmaline_thumbnails STATIC src/ThumbnailGenerator.cpp)
target_include_directories(tourmaline_thumbnails PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(tourmaline_thumbnails PUBLIC engine)

add_executable(ThumbnailBaker src/thumbnail_baker.cpp)
target_link_libraries(ThumbnailBaker PRIVATE tourmaline_thumbnails source_import artifact_cache volk)
target_include_directories(ThumbnailBaker PRIVATE ${TOURMALINE_SOURCE_DIR}/external/stb)
set_target_properties(ThumbnailBaker PROPERTIES OUTPUT_NAME thumbnailbaker
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
tourmaline_stage_sdl3(ThumbnailBaker)
if(TARGET EngineScene_shaders)
    add_dependencies(ThumbnailBaker EngineScene_shaders)
endif()
if(TARGET vulkan_headers_iface)
    target_link_libraries(ThumbnailBaker PRIVATE vulkan_headers_iface)
endif()

add_library(tourmaline_apphost STATIC
    src/PakApp.cpp
    src/Viewer.cpp
    src/RenderSettingsUi.cpp
    src/PakAppArgs.cpp
    src/PakPreload.cpp
    src/PakWorldLoader.cpp
    src/ProjectRuntime.cpp
    src/ProjectScenes.cpp
    src/AudioRuntime.cpp
    src/AudioGraphs.cpp
    src/AssetManager.cpp
    src/DeployCheck.cpp
    # THE APPLICATION-FACING RUNTIME (app::RunGame — Runtime.h): the
    # game-host convenience adapter (the context, the game element,
    # the packaged-default entry + the FATAL compiled-catalog gate).
    # App.exe stays its thin viewer main; PROJECT EXES drive THIS.
    src/AssetStore.cpp
    src/Runtime.cpp
    src/RuntimeC.cpp
)

target_compile_definitions(tourmaline_apphost PRIVATE
    TOURMALINE_DEV_SHADERS="${TOURMALINE_SOURCE_DIR}/engine/shaders")
target_include_directories(tourmaline_apphost
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(tourmaline_apphost
    PUBLIC
        engine
        tourmaline_thumbnails
        source_import
    PRIVATE
        # DeployCheck's content-address digest (the pak name hash):
        # HashBytes. PRIVATE — the gate is host-internal.
        artifact_cache
)

option(TOURMALINE_HOT_RELOAD "Enable standalone native gameplay reload for trusted local builds" OFF)
if(TOURMALINE_HOT_RELOAD)
    if(NOT (WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
        message(FATAL_ERROR "GameCode hot reload is available on Windows and Linux")
    endif()
    add_library(tourmaline_game_reload STATIC
        src/GameModuleLoader.cpp
        src/HotReloadGame.cpp)
    target_include_directories(tourmaline_game_reload PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(tourmaline_game_reload PRIVATE engine SDL3::SDL3)
endif()

# Only the reusable tourmaline_apphost is built for external game projects.
if(TOURMALINE_IS_TOP_LEVEL)
option(TOURMALINE_DX12_PROBE "Build the experimental D3D12 graph probe" OFF)
if(TOURMALINE_DX12_PROBE)
    add_subdirectory(dx12)
endif()

# ---------------------------------------------------------------------------
# App.exe: the plain viewer main over the host library.
# ---------------------------------------------------------------------------
add_executable(App
    src/main.cpp
)

find_package(Vulkan REQUIRED)
message(STATUS "Vulkan_FOUND: ${Vulkan_FOUND}")
message(STATUS "Vulkan_INCLUDE_DIRS: ${Vulkan_INCLUDE_DIRS}")
message(STATUS "Vulkan_LIBRARIES: ${Vulkan_LIBRARIES}")

target_link_libraries(App
    PRIVATE
        tourmaline_apphost
)

tourmaline_host_setup(App)

# Dedicated profiling target: the same cooked-pak host, but no game
# sample/audio element. It requires a bounded --bench invocation so agents
# never accidentally launch an unbounded GUI workload.
add_executable(Benchmark src/benchmark_main.cpp)
target_link_libraries(Benchmark PRIVATE tourmaline_apphost)
target_include_directories(Benchmark PRIVATE "${TOURMALINE_SOURCE_DIR}/tools/capture")
tourmaline_host_setup(Benchmark)

# Synthetic CPU scene benchmark. No apphost, window, Vulkan device or shader
# setup is constructed at runtime. Runs World draw-item iteration and CPU
# renderer bounds/frustum helpers to isolate scene-size scaling.
add_executable(CpuBenchmark src/cpu_benchmark_main.cpp)
target_link_libraries(CpuBenchmark PRIVATE engine)
target_compile_features(CpuBenchmark PRIVATE cxx_std_20)

# Convenience launcher for saved Nsight GPU Trace scenarios. It is a tiny
# Windows-only exe that invokes the existing stdlib-only Python harness,
# so we don't duplicate scene validation or link any GPU profiler SDK.
# Strictly excluded from shipping build graphs.
if(WIN32 AND NOT TOURMALINE_BUILD_PROFILE STREQUAL "shipping")
    add_executable(NsightTrace "${TOURMALINE_SOURCE_DIR}/tools/nsight_trace_cli.cpp")
    target_compile_features(NsightTrace PRIVATE cxx_std_20)
    set_target_properties(NsightTrace PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    )
    add_dependencies(NsightTrace Benchmark)
endif()

endif() # TOURMALINE_IS_TOP_LEVEL
