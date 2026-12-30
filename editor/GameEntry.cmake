# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

# Only the application entry TU looks up the chosen symbol. The editor
# core and CPU fixtures can always link without a game implementation.
function(_tourmaline_editor_link HOST_TARGET GAME_TARGET DEFINITION)
    if(NOT TARGET "${HOST_TARGET}" OR NOT TARGET "${GAME_TARGET}")
        message(FATAL_ERROR "Editor and game target ${GAME_TARGET} must exist before linking")
    endif()
    # A legitimate target can have a CMake false value, such as OFF.
    get_property(_has_entry TARGET "${HOST_TARGET}" PROPERTY TOURMALINE_GAME_ENTRY SET)
    if(_has_entry)
        get_property(_entry TARGET "${HOST_TARGET}" PROPERTY TOURMALINE_GAME_ENTRY)
        message(FATAL_ERROR "Editor already has a game entry (${_entry}). Select exactly one.")
    endif()
    set_property(TARGET "${HOST_TARGET}" PROPERTY TOURMALINE_GAME_ENTRY "${GAME_TARGET}")
    target_link_libraries("${HOST_TARGET}" PRIVATE ${GAME_TARGET})
    target_compile_definitions("${HOST_TARGET}" PRIVATE ${DEFINITION}=1)
endfunction()

function(tourmaline_editor_link_game GAME_TARGET)
    _tourmaline_editor_link(Editor "${GAME_TARGET}" TOURMALINE_EDITOR_GAME_LINKED)
endfunction()

function(tourmaline_editor_link_play_v1 GAME_TARGET)
    _tourmaline_editor_link(Editor "${GAME_TARGET}" TOURMALINE_EDITOR_PLAY_V1_LINKED)
endfunction()
