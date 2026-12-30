# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

# Linked once when the editor hosts both tools. No engine-to-tool dependency.
add_library(tourmaline_manifest STATIC manifest_inspection.cpp)
target_compile_features(tourmaline_manifest PUBLIC cxx_std_20)
target_link_libraries(tourmaline_manifest PRIVATE engine)
target_include_directories(tourmaline_manifest PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
