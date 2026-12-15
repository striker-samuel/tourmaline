# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

# --- THE VULKAN LINK GUARD ---------------------------------------------------
#
# THE RULE: no final link may contain BOTH volk's dispatch globals AND the
# Vulkan import library (Vulkan::Vulkan == vulkan-1.lib on Windows,
# libvulkan.so on Linux).
#
# WHY (the failure this guard exists for): volk declares every Vulkan entry
# point as a DATA symbol under the API's own name -
#      PFN_vkCreateInstance vkCreateInstance;
#      PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr;
#      ... 700 more
# - because that IS the dispatch table. Windows' vulkan-1.lib defines the
# same names too, but as .text import thunks (`jmp [__imp_vkCreateInstance]`).
# Nothing diagnoses the duplicate: the linker silently binds the name to
# whichever library it saw first. With vulkan-1.lib ahead of volk.lib, the
# exe's `vkGetInstanceProcAddr` is a CODE PAGE, and the first thing
# volkInitialize() does is assign to it:
#
#     vkGetInstanceProcAddr = GetProcAddress(module, "vkGetInstanceProcAddr");
#     -> exception 0xC0000005 (AV WRITE) before the window opens
#
# Editor.exe died exactly that way (its RIP was volkInitialize+0x46 and the
# fault target the vkGetInstanceProcAddr thunk; found by relinking with /MAP
# and walking the crash handler's module base). The trigger was innocent
# looking: editor/CMakeLists.txt linked Vulkan::Vulkan to get Vulkan HEADERS
# for <imgui_impl_vulkan.h>. Headers are the legitimate need, and they have a
# header-only home:
#     Vulkan::Headers (CMake 3.24+)     or Vulkan_INCLUDE_DIRS on older CMake
#
# WHAT COUNTS AS AN ENGINE HOST: `engine` carries volk PRIVATE, and because
# volk is a STATIC library the volk.c object (and therefore the dispatch
# globals) lands in every exe/shared library that links the engine - either
# directly or through tourmaline_apphost. A static library defines no final
# link line, so only EXECUTABLE / SHARED_LIBRARY / MODULE_LIBRARY targets are
# resolved and checked.
#
# THE CHECK IS TRANSITIVE, the way CMake resolves a link: for a target in the
# graph that is a STATIC library, its PRIVATE dependencies arrive in
# INTERFACE_LINK_LIBRARIES wrapped as `$<LINK_ONLY:...>` (the consumer must
# link them), while a SHARED library's PRIVATE dependencies stay private.
# The walk follows exactly that rule, so
#     add_executable(G Game.cpp)
#     target_link_libraries(G PRIVATE engine Vulkan::Vulkan)
# is caught even though no single target names both. Conditional generator
# expressions we cannot evaluate at configure time are skipped: this is a
# configure-time gate, not a proof.
#
# Legitimate exception: a standalone tool that does NOT contain volk.c may
# link Vulkan::Vulkan freely - tools/pager_bench is the only one today (no
# engine dependency, plain loader calls, no volk globals to collide with).

# Strips the wrapper genexes CMake puts around link items we can resolve
# statically: $<LINK_ONLY:x> (a static library's PRIVATE dependency),
# $<BUILD_INTERFACE:x>, $<INSTALL_INTERFACE:x>. One nesting level is enough
# for all three; anything still carrying `$<` after this is treated as
# unevaluable by the walker.
function(_tourmaline_strip_link_genex entry outVar)
    set(value "${entry}")
    foreach(iteration RANGE 2)
        if(value MATCHES "^\\$<(LINK_ONLY|BUILD_INTERFACE|INSTALL_INTERFACE):(.*)>$")
            set(value "${CMAKE_MATCH_2}")
        endif()
    endforeach()
    set(${outVar} "${value}" PARENT_SCOPE)
endfunction()

# Reads a target property into a list, normalizing the NOTFOUND sentinel (a
# truthy string, so `if(props)` alone would lie).
function(_tourmaline_target_links target property outVar)
    set(links "")
    get_target_property(links ${target} ${property})
    if(links STREQUAL "links-NOTFOUND")
        set(links "")
    endif()
    set(${outVar} "${links}" PARENT_SCOPE)
endfunction()

# Is this link item the Vulkan LOADER import (the thing that must never share
# a link line with volk)? Matches the imported target under both spellings
# FindVulkan has used, plus a textual fallback for hand-written paths.
function(_tourmaline_is_vulkan_import item outVar)
    set(result FALSE)
    if(item STREQUAL "Vulkan::Vulkan" OR item STREQUAL "vulkan::vulkan")
        set(result TRUE)
    elseif(item MATCHES "(^|[/\\\\])vulkan-1(\\.lib|\\.a)?$" OR
           item MATCHES "(^|[/\\\\])libvulkan(\\.so[0-9.]*|\\.a)?$" OR
           item MATCHES "(^|[/\\\\])vulkan\\.lib$")
        set(result TRUE)
    endif()
    set(${outVar} "${result}" PARENT_SCOPE)
endfunction()

function(_tourmaline_is_volk item outVar)
    set(result FALSE)
    if(item STREQUAL "volk" OR item STREQUAL "volk::volk")
        set(result TRUE)
    elseif(item MATCHES "(^|[/\\\\])volk(\\.lib|\\.a)?$")
        set(result TRUE)
    endif()
    set(${outVar} "${result}" PARENT_SCOPE)
endfunction()

# Reconstructs root -> ... -> node from the parent map the breadth-first walk
# fills in. CMake functions are dynamically scoped, so the map (plain
# variables set in the caller) is readable here.
function(_tourmaline_vk_chain node outVar)
    set(chain "")
    set(cursor "${node}")
    set(depth 0)
    while(cursor AND depth LESS 64)
        math(EXPR depth "${depth} + 1")
        list(INSERT chain 0 "${cursor}")
        set(cursor "${_tm_vk_parent_${cursor}}")
    endwhile()
    set(${outVar} "${chain}" PARENT_SCOPE)
endfunction()

# THE GATE. Call with any target the caller owns. FATAL_ERRORs when the
# target's final link would carry both volk and the Vulkan import library.
#
# `tourmaline_assert_no_vulkan_import(Editor)` at the target's own site is
# the STRONG form for hosts built outside this tree (a game repo embedding
# this engine as a submodule): its sweep only sees targets that exist when
# the tail sweep runs.
function(tourmaline_assert_no_vulkan_import target)
    if(NOT TARGET ${target})
        message(FATAL_ERROR "tourmaline_assert_no_vulkan_import: '${target}' "
            "is not a target (typo? the check must come after its "
            "add_executable/add_library).")
    endif()

    # Breadth-first over the resolved link graph. The root contributes its
    # LINK_LIBRARIES (everything on its own link line); every other target
    # contributes INTERFACE_LINK_LIBRARIES, which is how a static library's
    # PRIVATE dependencies reach a consumer and a shared library's do not.
    set(queue "${target}")
    set(visited "")
    set(volk_item "")
    set(import_item "")
    while(queue)
        list(POP_FRONT queue node)
        if(node IN_LIST visited)
            continue()
        endif()
        list(APPEND visited "${node}")

        if(NOT volk_item)
            _tourmaline_is_volk("${node}" node_is_volk)
            if(node_is_volk)
                set(volk_item "${node}")
            endif()
        endif()
        if(NOT import_item)
            _tourmaline_is_vulkan_import("${node}" node_is_import)
            if(node_is_import)
                set(import_item "${node}")
            endif()
        endif()

        if(NOT TARGET ${node})
            continue() # a plain file name / flag on some target's link line
        endif()
        if(node STREQUAL target)
            _tourmaline_target_links(${node} LINK_LIBRARIES links)
        else()
            _tourmaline_target_links(${node} INTERFACE_LINK_LIBRARIES links)
        endif()
        foreach(link IN LISTS links)
            _tourmaline_strip_link_genex("${link}" clean)
            if(clean STREQUAL "" OR clean MATCHES "\\$<" OR clean STREQUAL target)
                continue() # unevaluable conditional / self alias
            endif()
            set("_tm_vk_parent_${clean}" "${node}")
            if(NOT clean IN_LIST visited)
                list(APPEND queue "${clean}")
            endif()
        endforeach()
    endwhile()

    if(volk_item AND import_item)
        _tourmaline_vk_chain("${volk_item}" volk_chain)
        _tourmaline_vk_chain("${import_item}" import_chain)
        string(REPLACE ";" " -> " volk_path "${volk_chain}")
        string(REPLACE ";" " -> " import_path "${import_chain}")
        message(FATAL_ERROR
            "\n"
            "  VULKAN LINK GUARD: '${target}' would link volk AND the Vulkan import library.\n"
            "\n"
            "    volk path      : ${volk_path}\n"
            "    import library : ${import_path}\n"
            "\n"
            "  volk declares every Vulkan entry point as a DATA global under the API's\n"
            "  own name; vulkan-1.lib declares the same names as .text import thunks.\n"
            "  The linker binds the duplicate silently to whichever it saw first, so\n"
            "  volkInitialize()'s first assignment writes into a code page:\n"
            "      exception 0xC0000005 (AV WRITE) before any window opens.\n"
            "\n"
            "  FIX: if the target only needs Vulkan DECLARATIONS (<vulkan/vulkan.h>\n"
            "  via <imgui_impl_vulkan.h>, VkFormat conversions, ...), link the\n"
            "  header-only target instead:\n"
            "      Vulkan::Headers            (CMake 3.24+)\n"
            "      Vulkan_INCLUDE_DIRS        (older CMake, as include dirs)\n"
            "  A target that genuinely needs the loader must not contain volk.c at\n"
            "  all (tools/pager_bench is the only such tool: no engine dependency).\n"
            "  See cmake/VulkanLinkGuard.cmake for the full failure record.\n")
    endif()
endfunction()

# Recursive directory walk: BUILDSYSTEM_TARGETS is a per-directory property,
# so every directory that created a target has to be visited.
function(_tourmaline_collect_directories dir outVar)
    get_property(subdirs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
    set(collected "${dir}")
    foreach(sub IN LISTS subdirs)
        _tourmaline_collect_directories("${sub}" sub_collected)
        list(APPEND collected ${sub_collected})
    endforeach()
    set(${outVar} "${collected}" PARENT_SCOPE)
endfunction()

# THE SWEEP: run once at the very end of the root CMakeLists (after every
# add_subdirectory) so every final link in the tree is resolved.
function(tourmaline_assert_vulkan_link_guard)
    _tourmaline_collect_directories("${TOURMALINE_SOURCE_DIR}" all_dirs)
    set(checked 0)
    foreach(dir IN LISTS all_dirs)
        get_property(dir_targets DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
        foreach(t IN LISTS dir_targets)
            get_target_property(t_type ${t} TYPE)
            # Static libraries own no link line; interface libraries no code.
            if(NOT t_type MATCHES "^(EXECUTABLE|SHARED_LIBRARY|MODULE_LIBRARY)$")
                continue()
            endif()
            math(EXPR checked "${checked} + 1")
            tourmaline_assert_no_vulkan_import(${t})
        endforeach()
    endforeach()
    message(STATUS
        "Vulkan link guard: ${checked} final-link target(s) verified "
        "(volk and the Vulkan import library never share a link line)")
endfunction()
