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

# The authoring bridge uses the same header-only placement compiler as Pak.
# No runtime target links these libraries.
add_library(level_snapshot STATIC src/level_snapshot.cpp)
target_include_directories(level_snapshot PRIVATE ../../engine/include)
target_link_libraries(level_snapshot PUBLIC world_repository PRIVATE glm)

add_executable(WorldPages src/main.cpp src/ledger_maintenance.cpp)
target_link_libraries(WorldPages PRIVATE level_snapshot nlohmann_json::nlohmann_json SQLiteCpp)

option(TOURMALINE_WORLD_SERVICE "Build the same-user Level ledger service and client" OFF)
if(TOURMALINE_WORLD_SERVICE)
    set(TOURMALINE_PROTOBUF_ROOT "" CACHE PATH "Optional Protobuf install prefix for WorldPages only")
    if(TOURMALINE_PROTOBUF_ROOT)
        list(PREPEND CMAKE_PREFIX_PATH "${TOURMALINE_PROTOBUF_ROOT}")
    endif()
    find_package(Threads REQUIRED)
    find_package(Protobuf CONFIG REQUIRED)
    set(wire_files "${CMAKE_CURRENT_SOURCE_DIR}/../../docs/world_repository.proto"
                   "${CMAKE_CURRENT_SOURCE_DIR}/src/local.proto")
    add_custom_command(
        OUTPUT world_repository.pb.cc world_repository.pb.h local.pb.cc local.pb.h
        COMMAND protobuf::protoc "--cpp_out=${CMAKE_CURRENT_BINARY_DIR}"
                "--proto_path=${CMAKE_CURRENT_SOURCE_DIR}/../../docs"
                "--proto_path=${CMAKE_CURRENT_SOURCE_DIR}/src" ${wire_files}
        DEPENDS protobuf::protoc ${wire_files} VERBATIM)
    add_library(world_repository_ipc STATIC src/rpc.cpp src/transport.cpp world_repository.pb.cc local.pb.cc)
    target_include_directories(world_repository_ipc PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_compile_definitions(WorldPages PRIVATE TOURMALINE_WORLD_SERVICE=1)
    target_link_libraries(world_repository_ipc PUBLIC world_repository PRIVATE protobuf::libprotobuf Threads::Threads)
    target_link_libraries(WorldPages PRIVATE world_repository_ipc)
    if(WIN32)
        target_link_libraries(world_repository_ipc PRIVATE advapi32)
    endif()
endif()
