# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

function(add_project_catalog_fixture)
    # Only authored inputs cross from the sample. In particular, never import its
    # local assets.db, generated headers, derived geometry or previous sidecars.
    set(fixture "${CMAKE_CURRENT_BINARY_DIR}/catalog_fixture")
    set(inputs)
    foreach(file IN ITEMS project.tourproj content/scenes/game.tour
            content/models/game/game.gltf content/models/game/game.bin
            content/models/game/shared/stone.png
            content/audio/forest.audiograph content/audio/bells.wav)
        configure_file("${CMAKE_SOURCE_DIR}/samples/04_project_game/project/${file}"
                       "${fixture}/${file}" COPYONLY)
        list(APPEND inputs "${fixture}/${file}")
    endforeach()

    # Keep both automatic scene references (the texture and sound) and explicit
    # claims for them. The other claims must ship even without a scene reference.
    file(CONFIGURE OUTPUT "${fixture}/catalog.tourrecipe" CONTENT [=[
recipe 1
entry content/scenes/game.tour
bake gi off
bake cubemaps off
[pak world]
output game.pak
scene content/scenes/game.tour
depends common
include content/models/game/shared/stone.png
include content/audio/*.wav
include content/audio/*.audiograph
include content/extra/**
[pak common]
output shared.pak
include content/floor.navmesh
]=])
    file(MAKE_DIRECTORY "${fixture}/content/extra")
    file(CONFIGURE OUTPUT "${fixture}/content/floor.navmesh" CONTENT
        "navmesh 1\nvertex 0 0 0\nvertex 1 0 0\nvertex 0 0 1\ntriangle 0 1 2\n")
    file(CONFIGURE OUTPUT "${fixture}/content/extra/box.shape" CONTENT "shape 1\nkind box\n")
    file(CONFIGURE OUTPUT "${fixture}/content/extra/actor.statemachine" CONTENT
        "statemachine 1\nstate idle\nentry idle\n")
    file(CONFIGURE OUTPUT "${fixture}/content/extra/icons.spriteset" CONTENT
        "spriteset 1\ntexture content/models/game/shared/stone.png\nsize 1 1\nsprite icon 0 0 1 1\n")
    # The GI catalog key addresses the manifest. The volume is an opaque payload
    # for the package test, which never constructs a GPU lighting volume.
    file(CONFIGURE OUTPUT "${fixture}/content/extra/day.givolumemanifest" CONTENT
        "content/extra/day.givolume\n")
    file(CONFIGURE OUTPUT "${fixture}/content/extra/day.givolume" CONTENT "probe payload\n")

    list(GET ENGINE_SHADER_OUTPUTS 0 fixture_shader)
    set(release_dir "${fixture}/release")
    set(project_args --project "${fixture}" --recipe "${fixture}/catalog.tourrecipe"
        --header "${fixture}/project.h")
    add_custom_command(
        OUTPUT "${fixture}/project.h" "${fixture}/project_c.h" "${fixture}/project_plans.h"
               "${release_dir}/catalog.tapp"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${fixture_shader}"
                "${fixture}/content/extra/module.spv"
        COMMAND Project ids ${project_args} --pak-dir "${release_dir}"
        COMMAND Project build ${project_args} --publish "${release_dir}"
        COMMAND "${CMAKE_COMMAND}" -E copy "${fixture}/project_plans.h" "${fixture}/cooked.h"
        COMMAND Project ids ${project_args} --pak-dir "${release_dir}"
        COMMAND "${CMAKE_COMMAND}" -E compare_files "${fixture}/cooked.h" "${fixture}/project_plans.h"
        DEPENDS Project Cook GiBaker Pak "${fixture_shader}" ${inputs} "${CMAKE_CURRENT_LIST_FILE}"
        COMMENT "Cooking and refreshing the 11-kind project catalog fixture"
        VERBATIM
    )
    add_executable(ProjectCatalogE2eTests test_project_catalog_e2e.cpp
        ../app/src/ProjectRuntime.cpp ../app/src/PakPreload.cpp
        "${fixture}/project.h" "${fixture}/project_c.h" "${fixture}/project_plans.h")
    target_include_directories(ProjectCatalogE2eTests PRIVATE "${fixture}" "${CMAKE_SOURCE_DIR}/app/src")
    target_link_libraries(ProjectCatalogE2eTests PRIVATE engine artifact_cache)
    set_target_properties(ProjectCatalogE2eTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
    tourmaline_stage_sdl3(ProjectCatalogE2eTests)
    add_test(NAME project_catalog_e2e_tests COMMAND ProjectCatalogE2eTests "${fixture}")
endfunction()

add_project_catalog_fixture()
