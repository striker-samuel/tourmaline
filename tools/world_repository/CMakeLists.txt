# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

# Top-level authoring tool only. No game, renderer or Vulkan dependency.
if(NOT WIN32)
    find_package(OpenSSL QUIET COMPONENTS Crypto)
    if(NOT TARGET OpenSSL::Crypto)
        message(STATUS "Level repository tooling skipped (OpenSSL Crypto unavailable)")
        return()
    endif()
endif()

add_library(world_repository STATIC src/world_repository.cpp)
target_compile_features(world_repository PUBLIC cxx_std_20)
target_include_directories(world_repository PUBLIC include PRIVATE ../../engine/include)
target_link_libraries(world_repository PRIVATE SQLiteCpp nlohmann_json::nlohmann_json)
if(WIN32)
    target_link_libraries(world_repository PRIVATE bcrypt)
else()
    target_link_libraries(world_repository PRIVATE OpenSSL::Crypto)
endif()

add_executable(WorldPages src/main.cpp)
target_link_libraries(WorldPages PRIVATE world_repository nlohmann_json::nlohmann_json)
