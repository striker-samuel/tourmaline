# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

# This file is also used by the standalone, device-free SIMD tests.
function(tourmaline_configure_simd dir)
    set(sources "${dir}/dispatch.cpp" "${dir}/sse2.cpp" "${dir}/avx2.cpp" "${dir}/avx512.cpp")
    set_source_files_properties(${sources} PROPERTIES
        SKIP_PRECOMPILE_HEADERS ON SKIP_UNITY_BUILD_INCLUSION ON)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64|X86_64)$"
            AND CMAKE_SIZEOF_VOID_P EQUAL 8)
        set_source_files_properties(${sources} PROPERTIES COMPILE_DEFINITIONS TOUR_SIMD_X64)
        if(MSVC)
            set_source_files_properties("${dir}/avx2.cpp" PROPERTIES COMPILE_OPTIONS "/arch:AVX2;/fp:precise")
            set_source_files_properties("${dir}/avx512.cpp" PROPERTIES COMPILE_OPTIONS "/arch:AVX512;/fp:precise")
        else()
            set_source_files_properties("${dir}/avx2.cpp" PROPERTIES COMPILE_OPTIONS "-mavx2;-mpopcnt;-ffp-contract=off")
            set_source_files_properties("${dir}/avx512.cpp" PROPERTIES COMPILE_OPTIONS "-mavx512f;-mpopcnt;-ffp-contract=off")
        endif()
    endif()
endfunction()
