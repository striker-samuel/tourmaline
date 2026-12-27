# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(TourmalineDx12Probe LANGUAGES CXX)
    enable_testing()
endif()

get_filename_component(probe_root "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
add_library(Dx12ProbeContracts INTERFACE)
target_include_directories(Dx12ProbeContracts INTERFACE "${probe_root}/engine/include")
target_compile_features(Dx12ProbeContracts INTERFACE cxx_std_20)
add_executable(Dx12ProbeTests Tests.cpp)
target_link_libraries(Dx12ProbeTests PRIVATE Dx12ProbeContracts)
add_test(NAME Dx12ProbeContractsTest COMMAND Dx12ProbeTests)

if(NOT WIN32)
    return()
endif()

find_program(DX12_PROBE_DXC NAMES dxc
    HINTS "${probe_root}/external/dxc/bin/x64" "$ENV{VULKAN_SDK}/Bin" REQUIRED)
add_executable(Dx12Probe Main.cpp)
target_compile_definitions(Dx12Probe PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(Dx12Probe PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(Dx12Probe PRIVATE Dx12ProbeContracts d3d12 dxgi dxguid)

function(probe_shader entry profile)
    set(header "${CMAKE_CURRENT_BINARY_DIR}/${entry}.h")
    add_custom_command(OUTPUT "${header}"
        COMMAND "${DX12_PROBE_DXC}" -T "${profile}" -E "${entry}" -HV 2021
                -WX -Fh "${header}" -Vn "dxil${entry}" "${CMAKE_CURRENT_SOURCE_DIR}/Probe.hlsl"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/Probe.hlsl" "${DX12_PROBE_DXC}"
        VERBATIM)
    target_sources(Dx12Probe PRIVATE "${header}")
endfunction()
probe_shader(Generate cs_6_0)
probe_shader(Vertex vs_6_0)
probe_shader(Pixel ps_6_0)
add_test(NAME Dx12ProbeWarp COMMAND Dx12Probe --warp)
set_tests_properties(Dx12ProbeWarp PROPERTIES TIMEOUT 60)
