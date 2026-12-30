# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

add_executable(tourscene main.cpp ${TOURMALINE_SOURCE_DIR}/engine/src/Asset/scene_database.cpp)
target_include_directories(tourscene PRIVATE ${TOURMALINE_SOURCE_DIR}/engine/include)
target_link_libraries(tourscene PRIVATE sqlite3_amalgamation)
set_target_properties(tourscene PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
