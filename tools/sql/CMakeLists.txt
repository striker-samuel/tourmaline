# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

add_library(inspection_sql STATIC query.cpp)
target_include_directories(inspection_sql PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(inspection_sql PUBLIC sqlite3_amalgamation PRIVATE nlohmann_json::nlohmann_json)

if(TARGET world_repository)
    add_executable(project_sql project.cpp)
    target_include_directories(project_sql PRIVATE ../../engine/include)
    target_link_libraries(project_sql PRIVATE inspection_sql world_repository SQLiteCpp)
    set_target_properties(project_sql PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
endif()
