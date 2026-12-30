# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

# Called with the absolute staged library, optional linker PDB and a trusted
# per-build publication directory. One publisher per target. Never mutate an
# existing image, even when repairing a missing manifest.
cmake_minimum_required(VERSION 3.20)
if(NOT IS_ABSOLUTE "${ROOT}" OR NOT IS_ABSOLUTE "${MODULE}" OR NOT EXISTS "${MODULE}")
    message(FATAL_ERROR "GameCode publication needs an absolute build root and a linked module")
endif()
get_filename_component(_name "${MODULE}" NAME)
if(NOT _name MATCHES "^GameCode\\.(dll|so)$")
    message(FATAL_ERROR "Unexpected gameplay module name: ${_name}")
endif()
string(RANDOM LENGTH 32 ALPHABET "0123456789abcdef" _generation)
set(_image "${ROOT}/images/${_generation}")
if(EXISTS "${_image}" OR IS_SYMLINK "${_image}")
    message(FATAL_ERROR "GameCode generation already exists. Retry GameCode_publish.")
endif()
file(MAKE_DIRECTORY "${_image}")
configure_file("${MODULE}" "${_image}/${_name}" COPYONLY)
if(DEFINED SYMBOLS AND NOT SYMBOLS STREQUAL "" AND EXISTS "${SYMBOLS}")
    get_filename_component(_pdb "${SYMBOLS}" NAME)
    configure_file("${SYMBOLS}" "${_image}/${_pdb}" COPYONLY)
endif()

# Close the copies and the temporary manifest before exposing this build.
set(_pending "${ROOT}/current-${_generation}.tmp")
file(WRITE "${_pending}" "{\"format\":1,\"generation\":\"${_generation}\",\"file\":\"${_name}\"}\n")
file(RENAME "${_pending}" "${ROOT}/current.json")
message(STATUS "GameCode published ${_generation} (${_name})")
