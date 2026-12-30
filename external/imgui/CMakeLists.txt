# external/imgui/CMakeLists.txt
cmake_minimum_required(VERSION 3.16)

# Options so you can toggle pieces without touching callers
option(IMGUI_ENABLE_DEMO "Compile imgui_demo.cpp" OFF)
option(IMGUI_BACKEND_SDL3 "Add the SDL3 platform backend sources" ON)
option(IMGUI_BACKEND_VULKAN "Add the Vulkan renderer backend sources" ON)
option(IMGUI_USE_VOLK "Define IMGUI_IMPL_VULKAN_NO_PROTOTYPES for volk" ON)


# Path to this folder (the ImGui repo root)
set(IMGUI_DIR ${CMAKE_CURRENT_LIST_DIR})

# ---- Core (no external deps) ----
set(IMGUI_CORE_SOURCES
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
)
if(IMGUI_ENABLE_DEMO)
    list(APPEND IMGUI_CORE_SOURCES ${IMGUI_DIR}/imgui_demo.cpp)
endif()

add_library(imgui_core STATIC ${IMGUI_CORE_SOURCES})
target_include_directories(imgui_core PUBLIC ${IMGUI_DIR})

# ---- Backends as INTERFACE (no forced link deps) ----
# SDL3 backend just contributes sources/includes; you link SDL3 yourself in your app/engine.
if(IMGUI_BACKEND_SDL3)
    add_library(imgui_backend_sdl3 INTERFACE)
    target_sources(imgui_backend_sdl3 INTERFACE
        ${IMGUI_DIR}/backends/imgui_impl_sdl3.cpp
    )
    target_include_directories(imgui_backend_sdl3 INTERFACE
        ${IMGUI_DIR} ${IMGUI_DIR}/backends
    )
endif()

# Vulkan backend contributes sources/includes; you link volk or Vulkan::Vulkan in your app/engine.
if(IMGUI_BACKEND_VULKAN)
     add_library(imgui_backend_vulkan INTERFACE)
     # The pinned docking backend submits transitions for every detached
     # window image before acquisition. Both rendering paths discard/clear
     # on entry. Start the acquired image in UNDEFINED just like the render
     # pass path. Keep the fetched source pristine and retire this workaround
     # when updating ImGui to a version without the eager transition.
     set(_backend "${IMGUI_DIR}/backends/imgui_impl_vulkan.cpp")
     set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_backend}")
     file(READ "${_backend}" _src)
     string(REPLACE "\r\n" "\n" _src "${_src}")
     string(FIND "${_src}" "// FIXME: to submit the command buffer, we need a queue." _begin)
     string(FIND "${_src}" "queue = VK_NULL_HANDLE;\n}" _end)
     if(_begin GREATER -1 AND _end GREATER _begin)
         string(FIND "${_src}" "barrier.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;" _present)
         if(_present LESS _end)
             message(FATAL_ERROR "Review the ImGui swapchain workaround for this backend version")
         endif()
         string(SUBSTRING "${_src}" 0 ${_begin} _prefix)
         string(SUBSTRING "${_src}" ${_end} -1 _tail)
         string(FIND "${_tail}" "}" _close)
         string(SUBSTRING "${_tail}" ${_close} -1 _tail)
         string(REPLACE "barrier.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;"
                        "barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;" _tail "${_tail}")
         set(_src "${_prefix}${_tail}")
     endif()
     # The pinned backend continues into vkUpdateDescriptorSets even after
     # an allocation failure. Return a null texture so the caller can draw
     # its fallback. Apply this to the build copy only.
     set(_alloc "VkResult err = vkAllocateDescriptorSets(v->Device, &alloc_info, &descriptor_set);")
     string(FIND "${_src}" "${_alloc}" _alloc_pos)
     if(_alloc_pos LESS 0)
         message(FATAL_ERROR "Review the ImGui texture allocation guard for this backend version")
     endif()
     string(REPLACE "${_alloc}\n        check_vk_result(err);"
                    "${_alloc}\n        check_vk_result(err);\n        if (err != VK_SUCCESS) return VK_NULL_HANDLE;"
                    _guarded "${_src}")
     if(_guarded STREQUAL _src)
         message(FATAL_ERROR "ImGui allocation guard was not applied")
     endif()
     set(_backend "${CMAKE_CURRENT_BINARY_DIR}/imgui_impl_vulkan.cpp")
     file(GENERATE OUTPUT "${_backend}" CONTENT "${_guarded}")
     target_sources(imgui_backend_vulkan INTERFACE "${_backend}")
     target_include_directories(imgui_backend_vulkan INTERFACE
         ${IMGUI_DIR} ${IMGUI_DIR}/backends
     )
     if(IMGUI_USE_VOLK)
         # If you use volk, ImGui's Vulkan backend must not include prototypes
         target_compile_definitions(imgui_backend_vulkan INTERFACE IMGUI_IMPL_VULKAN_NO_PROTOTYPES)
         target_compile_definitions(imgui_backend_vulkan INTERFACE IMGUI_IMPL_VULKAN_USE_VOLK)
     endif()

     target_compile_definitions(imgui_backend_vulkan INTERFACE IMGUI_IMPL_VULKAN_HAS_DYNAMIC_RENDERING)

 endif()

# Nice-to-have: hide these from install/export unless you want them
set_target_properties(imgui_core PROPERTIES EXPORT_NAME imgui_core)
if(TARGET imgui_backend_sdl3)
    set_target_properties(imgui_backend_sdl3 PROPERTIES EXPORT_NAME imgui_backend_sdl3)
endif()
if(TARGET imgui_backend_vulkan)
    set_target_properties(imgui_backend_vulkan PROPERTIES EXPORT_NAME imgui_backend_vulkan)
endif()
