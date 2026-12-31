# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

project(Import)

# import.exe: THE raw-3d -> engine-format converter (the asset
# creation). POSITIONAL grammar: import.exe <input.glb|gltf|gltf>
# [--settings] - parse + derive the Tourmaline artifact family next to
# the source (<stem>.geometry + .material/.anim + .gltf.meta, stable
# deterministic GUIDs; see source_import/asset_export.h). The ONE raw
# import surface: the editor's open/drop and the pak cook's
# derive-if-stale all run the SAME MeshImporter. import.exe is the
# headless/CLI form.
add_executable(Import main.cpp raster_impostor.cpp)
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_custom_target(check_import_shape
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/test_import_shape.py" "$<TARGET_FILE:Import>"
        DEPENDS Import VERBATIM)
endif()

# Matching offline pipeline for the vegetation generators and artists.
add_executable(CutoutMips cutout_cli.cpp)
target_link_libraries(CutoutMips PRIVATE source_import)
set_target_properties(CutoutMips PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_executable(CanopyCandidates canopy_candidates.cpp)
target_link_libraries(CanopyCandidates PRIVATE engine)
set_target_properties(CanopyCandidates PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_dependencies(Import CutoutMips CanopyCandidates)

# Offline seam extraction uses the same optional mesh/mesh backend as the editor.
add_executable(SeamBaker seam_baker.cpp)
target_link_libraries(SeamBaker PRIVATE engine source_import)
set_target_properties(SeamBaker PROPERTIES OUTPUT_NAME seambaker RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
tourmaline_stage_sdl3(SeamBaker)
if(TOURMALINE_EDITOR_CGAL_INTERSECTIONS)
    find_package(CGAL 6.2 REQUIRED)
    target_link_libraries(SeamBaker PRIVATE CGAL::CGAL)
    target_compile_definitions(SeamBaker PRIVATE TOURMALINE_EDITOR_WITH_CGAL=1)
endif()

# Explicit offline target for static block proxies. Outputs feed the normal importer.
add_executable(HlodBake EXCLUDE_FROM_ALL hlod_bake.cpp)
target_link_libraries(HlodBake PRIVATE source_import meshoptimizer nlohmann_json::nlohmann_json)
set_target_properties(HlodBake PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

target_link_libraries(Import
PRIVATE
source_import
nlohmann_json::nlohmann_json
engine
)
# The USD adapter is a SEPARATE shared library (usd_import.dll): Import.exe
# loads it lazily through source_import::LoadUsdAdapter only when a .usd source
# is dispatched, so it does NOT link OpenUSD here. The define gates the
# .usd/.usda/.usdc/.usdz source-format recognition in source_formats.h.
if(TOURMALINE_WITH_USD)
    target_compile_definitions(Import PRIVATE TOURMALINE_WITH_USD=1)
    # Build the adapter DLL alongside (a build-order dependency, NOT a link):
    # Import.exe loads usd_import.dll lazily at runtime.
    add_dependencies(Import usd_import)
endif()
# Live at the build root like Cook/Pak (RUNTIME_OUTPUT_DIRECTORY), where
# the App's POST_BUILD staging already drops SDL3.dll: import.exe links
# the engine (SDL3), so it needs that DLL next to it to run from its own
# directory.
set_target_properties(Import PROPERTIES
RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)
