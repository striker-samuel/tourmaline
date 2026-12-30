# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

add_executable(pak_sql main.cpp)
target_compile_definitions(pak_sql PRIVATE ENGINE_VULKAN)
target_link_libraries(pak_sql PRIVATE engine volk sqlite3_amalgamation nlohmann_json::nlohmann_json)
set_target_properties(pak_sql PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
