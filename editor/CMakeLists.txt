# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

project(Editor)

# (The Boost.Fibers job backend was REFACTORED OUT: editor_fibers.cpp is
# a plain std::thread worker pool now — jobs never yielded, so the fiber
# layer carried zero concurrent benefit while its custom stacks caused
# the deep-job heap overruns; see the HISTORY note there. NOTHING in the
# tree links Boost anymore.)

file(GLOB_RECURSE EDITOR_SOURCES CONFIGURE_DEPENDS
    src/*.cpp
    src/*.h
)

add_executable(Editor ${EDITOR_SOURCES})

# Keep shipped presets separate from edits in the user's asset directory.
add_custom_command(TARGET Editor POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/brush_presets"
        "$<TARGET_FILE_DIR:Editor>/brush_defaults"
    COMMENT "Staging editor brush presets")

# Opt-in statically linked game entry. Generic Editor has no game symbol.
add_library(tourmaline_editor_entry INTERFACE)
add_library(tourmaline::editor_entry ALIAS tourmaline_editor_entry)
target_include_directories(tourmaline_editor_entry INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(Editor PRIVATE tourmaline_editor_entry)

function(tourmaline_editor_link_game GAME_TARGET)
    if(NOT TARGET Editor OR NOT TARGET "${GAME_TARGET}")
        message(FATAL_ERROR "tourmaline_editor_link_game requires Editor and ${GAME_TARGET}")
    endif()
    target_link_libraries(Editor PRIVATE ${GAME_TARGET})
    target_compile_definitions(Editor PRIVATE TOURMALINE_EDITOR_GAME_LINKED=1)
endfunction()

target_compile_definitions(Editor PRIVATE ENGINE_VULKAN)

# MUST match the engine's DS_DEBUG_VIZ gate (engine/CMakeLists.txt) — the
# DS_VIZ-gated FrameUniforms/WorldRenderer members shift the engine classes'
# LAYOUT, and the editor's TUs ALLOCATE those classes (MakeProcess<
# WorldRenderer>). Without the define the editor's sizeof(WorldRenderer)
# was 48 B SMALLER than the engine's member offsets: the hosted
# WorldRenderer's member writes landed PAST its arena allocation, into the
# next arena object (the hosted RenderGraph — topoHeap_._Myproxy stomped
# to 1, then the sort's wild-proxy crash took the device down; caught by a
# Dr0 hardware write watchpoint: UpdateGfxTextureDemand ->
# m_gfxMetaEpochUploaded = epoch at graph+32). Same DS_VIZ_ON gate as
# engine/App (root CMakeLists: Debug trees unless forced).
if(DS_VIZ_ON)
    target_compile_definitions(Editor PRIVATE DS_DEBUG_VIZ=1)
endif()

target_include_directories(Editor
    PRIVATE
        ${CMAKE_SOURCE_DIR}/external/clay
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        # Reuses the engine's ABI-checked FrameUniforms + PushConstants
        # (common.hlsli layout, static_asserted in WorldRenderer.h).
        # (Was app/include + app/vendor before the renderer moved to engine;
        # stb headers now live in external/stb.)
        ${CMAKE_SOURCE_DIR}/external/stb
        # nanosvg (pinned git submodule; editor/icons/*.svg rasterization
        # for the asset browser).
        ${CMAKE_SOURCE_DIR}/external/nanosvg/src
        # ImGui Vulkan backend header (ImGui_ImplVulkan_AddTexture for the
        # rasterized SVG icons as ImGui user textures).
        ${CMAKE_SOURCE_DIR}/external/imgui
        ${CMAKE_SOURCE_DIR}/external/imgui/backends
        # In-process baker libs (the editor links the tools; their CLIs
        # stay thin user interfaces over the same Run entry points).
        ${CMAKE_SOURCE_DIR}/tools/gi_baker
        ${CMAKE_SOURCE_DIR}/tools/cook/src
        ${CMAKE_SOURCE_DIR}/tools/common
)

# Optional GPL/commercial CGAL Polygon Mesh Processing dependency.
# OFF by default: never pull CGAL into normal MIT engine/editor builds.
option(TOURMALINE_EDITOR_CGAL_INTERSECTIONS
    "Enable CGAL GPL/commercial mesh intersection tools in Editor" OFF)
if(TOURMALINE_EDITOR_CGAL_INTERSECTIONS)
    find_package(CGAL 6.2 REQUIRED)
    target_link_libraries(Editor PRIVATE CGAL::CGAL)
    target_compile_definitions(Editor PRIVATE TOURMALINE_EDITOR_WITH_CGAL=1)
endif()

target_link_libraries(Editor
    PRIVATE
        engine
        source_import
        project_pipeline
        artifact_cache
        GiBakerLib
        CookLib
        PakLib
        KTX::ktx
        OptickCore
)

# Vulkan HEADERS ONLY (svg_icons.cpp/editor_ui.cpp include
# <imgui_impl_vulkan.h>, which pulls <vulkan/vulkan.h>; the backend TU itself
# is compiled into the engine). NEVER link Vulkan::Vulkan (vulkan-1.lib) into
# the editor: the engine resolves EVERY Vulkan entry point through volk's
# dispatch globals, and volk declares them with the API's own names
# (`PFN_vkCreateInstance vkCreateInstance;`). An import library placed ahead
# of volk.lib in the link line binds those same names to vulkan-1.dll import
# thunks in .text, so volkInitialize() ends up writing its globals into a
# read-only code page: the editor died with an AV WRITE at the
# vkGetInstanceProcAddr thunk before the window opened (RVA 0x728129, caught
# with /MAP + the crash handler). volk.lib must stay the ONLY Vulkan import
# on this link line - every other target (App, the tests, the tools) already
# links it that way.
if(TARGET Vulkan::Headers) # CMake 3.24+, header-only interface target
    target_link_libraries(Editor PRIVATE Vulkan::Headers)
elseif(Vulkan_INCLUDE_DIRS)
    target_include_directories(Editor PRIVATE ${Vulkan_INCLUDE_DIRS})
endif()
# The gate at the exact site that broke (cmake/VulkanLinkGuard.cmake): fails
# the CONFIGURE if anything - here, transitively through the engine's volk -
# would put the Vulkan import library on this link line. Checked here as well
# as in the root-tail sweep because a game host embedding this tree as a
# submodule configures its own root, where the sweep may run without us.
tourmaline_assert_no_vulkan_import(Editor)
if(WIN32)
    # main.cpp crash stack writer (SymFromAddr/SymGetLineFromAddr64);
    # the Linux counterpart uses glibc's execinfo backtrace (in libc).
    target_link_libraries(Editor PRIVATE Dbghelp)
endif()

set_target_properties(Editor PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

# Linux: the staged .so's (SDL3 / OptickCore / KTX / libdxcompiler) sit
# next to the exe - $ORIGIN keeps them loadable (App gets this via
# cmake/HostSetup.cmake's tourmaline_host_setup; the editor wires its own
# properties).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set_target_properties(Editor PROPERTIES
        BUILD_RPATH "\$ORIGIN"
        INSTALL_RPATH "\$ORIGIN"
    )
endif()

# KTX / OptickCore are SHARED: stage next to Editor.exe (same as App).
add_custom_command(TARGET Editor POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:KTX::ktx>"
        "$<TARGET_FILE_DIR:Editor>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:OptickCore>"
        "$<TARGET_FILE_DIR:Editor>"
)

# SVG icon set (the asset browser grid): staged exe-relative as
# editor/icons/ next to Editor.exe (read at startup, rasterized once).
add_custom_command(TARGET Editor POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/icons"
            "$<TARGET_FILE_DIR:Editor>/editor/icons"
    COMMENT "Syncing SVG icons next to Editor.exe"
)

# Editor-only UI font (Roboto Medium, already licensed and checked in).
# ImGuiOverlay uses the exe-relative path; standalone App keeps its own font.
add_custom_command(TARGET Editor POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_FILE_DIR:Editor>/content/fonts"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/app/content/fonts/Roboto-Medium.ttf"
            "$<TARGET_FILE_DIR:Editor>/content/fonts/Roboto-Medium.ttf"
    COMMENT "Staging the editor UI font"
)

# Branding: the checked-in logo raster (the 256px crystal mark,
# branding/tourmaline-icon-256.png — also tracked as the repo-root
# tourmaline_logo.png) staged next to Editor.exe as
# tourmaline_logo.png: the editor loads it as the SDL window icon
# (editor_branding.cpp). The hand-rasterized fallback only fires when
# this sync is absent (standalone/source-tree runs).
add_custom_command(TARGET Editor POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/tourmaline_logo.png"
            "$<TARGET_FILE_DIR:Editor>/tourmaline_logo.png"
    COMMENT "Syncing the Tourmaline logo next to Editor.exe"
)

# DCC export runner scripts are executable build inputs, staged beside
# Editor; they are not part of the cooked/published asset runtime.
add_custom_command(TARGET Editor POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_SOURCE_DIR}/tools/dcc"
        "$<TARGET_FILE_DIR:Editor>/tools/dcc"
    COMMENT "Staging DCC glTF export runners"
)

tourmaline_stage_sdl3(Editor)

# ---------------------------------------------------------------------------
# THE EDITOR LAUNCHER (the editor/launcher split): a standalone project
# picker (editor/launcher/main.cpp — console v1, zero engine deps) that
# owns PROJECT SELECTION and spawns Editor.exe --project <dir>. The editor
# REQUIRES the --project arg (see its main.cpp): no launcher, no launch.
# Shares the editor.prefs recents (the same [projects] rows).
# ---------------------------------------------------------------------------
add_executable(EditorLauncher launcher/main.cpp)
set_target_properties(EditorLauncher PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

# The editor renders with the same compiled shaders as App
# (default.vert / default_unlit / default_lit / shadow.vert / ...).
# They are built by the engine's EngineScene_shaders target (compile_shaders()'s
# own ALL target) into ${CMAKE_BINARY_DIR}/content/shaders; sync them next to
# Editor.exe.
if(TARGET EngineScene_shaders)
    add_dependencies(Editor EngineScene_shaders)
endif()
add_custom_command(TARGET Editor POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:Editor>/content/shaders"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_BINARY_DIR}/content/shaders"
            "$<TARGET_FILE_DIR:Editor>/content/shaders"
    COMMENT "Syncing compiled shaders next to Editor.exe"
)

# ---------------------------------------------------------------------------
# Experimental, opt-in native Win32 editor host smoke test.
# Deliberately separate from Editor: the SDL3-based game/App and editor
# lifecycles are not switched in this prototype.
# ---------------------------------------------------------------------------
option(TOURMALINE_EXPERIMENTAL_WIN32_EDITOR_HOST
    "Build experimental native Win32 editor host smoke executable" OFF)
if(TOURMALINE_EXPERIMENTAL_WIN32_EDITOR_HOST)
    if(NOT WIN32)
        message(FATAL_ERROR "Experimental Win32 editor host requires Windows")
    endif()
    add_executable(EditorWin32HostSmoke WIN32
        experimental/win32_host.cpp
        experimental/win32_host.h
        experimental/win32_smoke.cpp
    )
    target_compile_definitions(EditorWin32HostSmoke PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX VK_USE_PLATFORM_WIN32_KHR)
    target_link_libraries(EditorWin32HostSmoke PRIVATE Vulkan::Vulkan user32)
    set_target_properties(EditorWin32HostSmoke PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
endif()

# Native Win32 authoring experiment: deliberately has no SDL3 or Dear ImGui.
# It is separate from Editor.exe until feature parity is implemented.
if(WIN32 AND TOURMALINE_EXPERIMENTAL_WIN32_EDITOR_HOST)
    add_executable(EditorWin32Native WIN32 experimental/native_authoring.cpp)
    target_compile_features(EditorWin32Native PRIVATE cxx_std_20)
    target_compile_definitions(EditorWin32Native PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(EditorWin32Native PRIVATE comctl32 comdlg32 shell32 ole32 user32 gdi32)
    set_target_properties(EditorWin32Native PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
endif()
