# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.21)
project(TourmalineGaclProbe LANGUAGES CXX)

# Standalone by design: do not introduce a Windows dependency, a second
# DirectXTex implementation or a new codec into the engine/runtime build.
if(NOT WIN32 OR NOT MSVC)
    message(FATAL_ERROR "The initial GACL probe requires Windows/MSVC.")
endif()
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
    message(FATAL_ERROR "Use an out-of-source build.")
endif()

find_package(GACL CONFIG REQUIRED)
find_package(DirectXTex CONFIG REQUIRED)
add_executable(TourGaclProbe main.cpp)
set_target_properties(TourGaclProbe PROPERTIES OUTPUT_NAME tourgaclprobe)
target_compile_features(TourGaclProbe PRIVATE cxx_std_20)
target_compile_definitions(TourGaclProbe PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(TourGaclProbe PRIVATE GACL::gacl_lib Microsoft::DirectXTex)

include(CTest)
if(BUILD_TESTING)
    add_test(NAME gacl_probe_self_test COMMAND TourGaclProbe --self-test)
endif()
