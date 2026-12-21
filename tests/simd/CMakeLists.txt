# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

# Small standalone build for testing dispatch without the Vulkan SDK.
cmake_minimum_required(VERSION 3.22)
project(TourmalineSimdTests LANGUAGES CXX)
enable_testing()
get_filename_component(root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(dir "${root}/engine/src/Utils/simd")
include("${root}/cmake/SimdKernels.cmake")
tourmaline_configure_simd("${dir}")
add_executable(SimdTests test_simd.cpp test_shader_masks.cpp test_shared_rules.cpp test_algorithms.cpp
    test_algorithm_profile.cpp "${dir}/dispatch.cpp" "${dir}/sse2.cpp"
    "${dir}/avx2.cpp" "${dir}/avx512.cpp")
find_package(Threads REQUIRED)
target_link_libraries(SimdTests PRIVATE Threads::Threads)
target_compile_features(SimdTests PRIVATE cxx_std_20)
target_include_directories(SimdTests PRIVATE "${root}/engine/include" "${dir}")
add_test(NAME simd_tests COMMAND SimdTests)
