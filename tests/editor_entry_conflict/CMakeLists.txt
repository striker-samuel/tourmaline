# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.21)
project(EditorEntryConflict LANGUAGES NONE)

# Only configuration should run. The positive C and C++ link fixtures in
# the parent project compile the real editor entry translation unit.
include("../../editor/GameEntry.cmake")
add_executable(Editor)
add_library(OFF INTERFACE)
add_library(Game INTERFACE)
if(PLAY_FIRST)
    tourmaline_editor_link_play_v1(OFF)
    tourmaline_editor_link_game(Game)
else()
    tourmaline_editor_link_game(OFF)
    tourmaline_editor_link_play_v1(Game)
endif()
message(FATAL_ERROR "Second game entry was accepted")
