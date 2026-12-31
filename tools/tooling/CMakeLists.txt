# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

# Public, linkable C++20 tooling core: no CLI processes at API call sites.
add_library(tourmaline_tooling STATIC
    src/project_init.cpp
    src/tooling.cpp
)
add_library(tourmaline::tooling ALIAS tourmaline_tooling)

target_include_directories(tourmaline_tooling PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_features(tourmaline_tooling PUBLIC cxx_std_20)
target_link_libraries(tourmaline_tooling PUBLIC
    project_pipeline
    engine
)

# Optional native syntax check for tools/editor_cli.py.
add_executable(EditorValidate src/validate_tour.cpp)
target_link_libraries(EditorValidate PRIVATE engine source_import)
set_target_properties(EditorValidate PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
tourmaline_stage_sdl3(EditorValidate)

if(BUILD_TESTING OR TOURMALINE_IS_TOP_LEVEL)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_custom_target(check_editor_validate
            COMMAND ${CMAKE_COMMAND} -E env "EDITOR_VALIDATE_TEST=$<TARGET_FILE:EditorValidate>"
                "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/test_editor_cli.py"
                EditorTests.test_native -v
            DEPENDS EditorValidate VERBATIM)
    endif()
endif()
