# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

# The game consumes immutable cooked ranges. Keep the Level service, private
# workspace and wire codec off runtime link lines, even via static libraries.
# Reuse the configure-time link item helpers in VulkanLinkGuard.cmake.
function(tourmaline_check_runtime_dependencies)
    set(pending ${ARGN})
    set(visited "")
    while(pending)
        list(POP_FRONT pending node)
        if(node IN_LIST visited OR NOT TARGET "${node}")
            continue()
        endif()
        list(APPEND visited "${node}")
        foreach(property LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
            _tourmaline_target_links("${node}" "${property}" links)
            foreach(item IN LISTS links)
                _tourmaline_strip_link_genex("${item}" link)
                if(TARGET "${link}")
                    get_target_property(canonical "${link}" NAME)
                    if(canonical MATCHES "^(world_repository|world_repository_ipc|WorldPages|protobuf::libprotobuf)$")
                        message(FATAL_ERROR "Runtime dependency ${node} links authoring target ${canonical}")
                    endif()
                    list(APPEND pending "${canonical}")
                endif()
            endforeach()
        endforeach()
    endwhile()
endfunction()
