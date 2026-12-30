# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

project(game_project_sample)

# ---------------------------------------------------------------------------
# 04_project_game: the CONTENT-AS-CODE sample — a standalone project exe.
# The project (raw sources + the recipe) is checked in under project/;
# the build generates the GENERATION-STAMPED project/project.h (content
# ids ensured in the project's asset database by the GameProject_ids
# target — it IMPORTS + resolves on the first run). The header appears
# in the IDE and can be committed like any other project source file;
# project_plans.h stays ignored as private build output.
# GameProject_stamp forces a new catalog
# generation on demand, and GameProject_paks cooks the full content
# (recipe build -> verified paks + the appmanifest + a project.h
# re-stamp whose pak records go state=verified) next to the exe ON
# DEMAND.
#
#   cmake --build ... --target GameProject        (exe + generated project.h)
#   cmake --build ... --target GameProject_ids    (refresh the catalog only)
#   cmake --build ... --target GameProject_stamp  (force a new generation)
#   cmake --build ... --target GameProject_paks   (the content cook)
#   .../GameProject.exe                           (runs the entry scene)
#
# NOTE: the ids generation writes the project's OWN state (the asset db
# under project/.tourmaline + .meta sidecars) — build-time writes into
# the checked-in project, exactly like a developer running the pipeline
# by hand (both are gitignored).
# ---------------------------------------------------------------------------
tourmaline_add_project(GameProject
	RECIPE ${CMAKE_CURRENT_SOURCE_DIR}/project/game.tourrecipe
)

# ---------------------------------------------------------------------------
# THE PROJECT LIT FAMILY (docs/shader_library_design.md Phase B): the
# project-authored lit shaders under project/content/shaders — the
# three entry wrappers (project_lit / project_lit_a2c /
# gfxmesh_project_lit) + the project's hook implementation
# (lit_hooks_project.hlsli + effects/). The wrappers are THREE-LINE
# files over the engine's extracted glue (lit_dependencies.hlsli /
# gfxmesh_lit_decl.hlsli) and the SAME shared lit body the engine's
# StandardLit family compiles; the include order puts THIS directory
# first so lit_hooks_project.hlsli resolves from the project (the
# engine's lit_hooks_default.hlsli is never reached).
#
# Outputs land in the build's content/shaders tree (the dev-override
# namespace the shader library serves exe-relative) under their OWN
# names — project_lit.*.spv, never the engine's default_lit.* — and
# are NOT part of engine-shaders.pak (the engine's declared list never
# sees this target's outputs). TOURMALINE_DEMO=0 (or editing the
# sample) removes the family: the exe still runs, every material
# simply stays StandardLit.
#
# HEADER_DIRS carries BOTH trees: DXC emits no include-dependency
# files, and the family's wrappers include the ENGINE's headers across
# the -I boundary — without this, editing default_lit_body.hlsli
# would not rebuild project_lit.*.spv (a stale family shading against
# a shifted layout, the design doc §7 dependency gap).
# ---------------------------------------------------------------------------
tourmaline_project_lit_variants(GAME_PROJECT_LIT_VARIANTS)
# The project-lit family's fixed-lobe-count permutations (SG_LM_LOBE_COUNT)
# fail SPIR-V reflection under -O3: DXC's DCE drops a push-constant-referenced
# type/constant and SPIRV-Reflect then fails with "invalid ID reference".
# Compile the family unoptimized so the full type graph stays live. Sample-
# scoped, so the perf cost is irrelevant; the engine's own lit family is
# unaffected.
set(HLSL_FORCE_OD_FILES
    "project_lit.frag.hlsl;project_lit_a2c.frag.hlsl;gfxmesh_project_lit.frag.hlsl")
compile_shaders(
    "${CMAKE_CURRENT_SOURCE_DIR}/project/content/shaders"
    "${CMAKE_BINARY_DIR}/content/shaders"
    GameProjectLit
    INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/project/content/shaders"
        "${TOURMALINE_SOURCE_DIR}/engine/shaders"
    HEADER_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/project/content/shaders"
        "${TOURMALINE_SOURCE_DIR}/engine/shaders"
    VARIANTS ${GAME_PROJECT_LIT_VARIANTS}
    OUTPUT_HEADER "${CMAKE_CURRENT_BINARY_DIR}/generated/project_compiled_shaders.h"
    RUNTIME_ROOT "${CMAKE_BINARY_DIR}"
)

# Both the executable and the isolated gameplay target consume this exact
# layout. Reconfigure on header edits, including same-sized field reorders.
set(_abi_header "${TOURMALINE_SOURCE_DIR}/app/src/GameModule.h")
set(_game_header "${CMAKE_CURRENT_SOURCE_DIR}/game/GameContract.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_abi_header}" "${_game_header}")
file(SHA256 "${_abi_header}" _abi)
file(SHA256 "${_game_header}" _game)
string(TOUPPER "${CMAKE_BUILD_TYPE}" _cfg)
string(SHA256 _contract
    "${_abi}|${_game}|${CMAKE_SYSTEM_NAME}|${CMAKE_SYSTEM_PROCESSOR}|${CMAKE_SIZEOF_VOID_P}|${CMAKE_CXX_COMPILER_ID}|${CMAKE_CXX_COMPILER_VERSION}|${CMAKE_CXX_STANDARD}|${_cfg}|${CMAKE_CXX_FLAGS}|${CMAKE_CXX_FLAGS_${_cfg}}|${CMAKE_MSVC_RUNTIME_LIBRARY}")
string(SUBSTRING "${_contract}" 0 16 _contract_id)
add_library(sample_game_contract INTERFACE)
target_include_directories(sample_game_contract INTERFACE
    "${TOURMALINE_SOURCE_DIR}/app/src" "${CMAKE_CURRENT_SOURCE_DIR}/game")
target_compile_definitions(sample_game_contract INTERFACE GAME_CONTRACT_ID=0x${_contract_id}ULL)

add_executable(GameProject main.cpp)
target_link_libraries(GameProject PRIVATE sample_game_contract)
if(TOURMALINE_HOT_RELOAD)
    set(_publication "${CMAKE_CURRENT_BINARY_DIR}/live")
    set(_stage "${CMAKE_CURRENT_BINARY_DIR}/stage")
    add_library(GameCode MODULE game/Game.cpp)
    target_link_libraries(GameCode PRIVATE sample_game_contract)
    target_compile_definitions(GameCode PRIVATE TOUR_GAME_MODULE_EXPORT=1)
    set_target_properties(GameCode PROPERTIES
        PREFIX "" CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON
        RUNTIME_OUTPUT_DIRECTORY "${_stage}" LIBRARY_OUTPUT_DIRECTORY "${_stage}"
        PDB_OUTPUT_DIRECTORY "${_stage}")
    set(_publish "${TOURMALINE_SOURCE_DIR}/cmake/PublishGameModule.cmake")
    set(_args "-DROOT=${_publication}" "-DMODULE=$<TARGET_FILE:GameCode>")
    if(MSVC)
        # A debugger finds the immutable sibling PDB, never the linker's.
        target_link_options(GameCode PRIVATE "/PDBALTPATH:%_PDB%")
        list(APPEND _args "-DSYMBOLS=$<TARGET_PDB_FILE:GameCode>")
    endif()
    set_property(TARGET GameCode APPEND PROPERTY LINK_DEPENDS "${_publish}")
    add_custom_command(TARGET GameCode POST_BUILD
        COMMAND "${CMAKE_COMMAND}" ${_args} -P "${_publish}" VERBATIM)
    add_custom_target(GameCode_publish
        COMMAND "${CMAKE_COMMAND}" ${_args} -P "${_publish}"
        DEPENDS GameCode VERBATIM)
    add_custom_target(GameCode_prune
        COMMAND "${CMAKE_COMMAND}" "-DROOT=${_publication}"
            -P "${TOURMALINE_SOURCE_DIR}/cmake/PruneGameModules.cmake"
        COMMENT "Prune old GameCode generations after closing all games and debuggers"
        VERBATIM)

    add_dependencies(GameProject GameCode)
    target_compile_definitions(GameProject PRIVATE
        TOUR_GAME_PUBLICATION="${_publication}" TOUR_GAME_FILENAME="$<TARGET_FILE_NAME:GameCode>")
    target_link_libraries(GameProject PRIVATE tourmaline_game_reload)
else()
    target_sources(GameProject PRIVATE game/Game.cpp)
endif()
# The family .spv must exist before the exe runs (the renderer's
# onAttach loads them best-effort); the exe sits in the build root, so
# the BINARY_DIR tree above is already exe-relative content/shaders.
add_dependencies(GameProject GameProjectLit_shaders)
target_include_directories(GameProject PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/generated")

# The full HOST setup (the same one App.exe gets): runtime output dir,
# the staged shared DLLs (KTX/OptickCore/SDL3 — this exe renders at
# runtime, its imports must resolve from a bare tree), fonts/luts,
# the engine+source_import link and the shader dependency. (The ad-hoc
# setup this replaces only staged SDL3: the exe would have failed to
# start anywhere but a warm build dir.)
tourmaline_host_setup(GameProject)

target_link_libraries(GameProject
	PRIVATE
		tourmaline_apphost
)

tourmaline_attach_project(GameProject GameProject)
