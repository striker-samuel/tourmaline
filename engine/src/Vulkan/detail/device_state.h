// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <Engine/RHI/compute_capabilities.h>
#include <Engine/RHI/resource_manager.h>
#include <atomic>

namespace smvk::detail::vulkan {

// Read only for the lifetime of the selected device. The owner initializes
// these fields before publishing the context, then joins users before reset.
struct DeviceCapabilities {
    // Set at device creation (see VulkanCore init): true when the device
    // supports VK multiDrawIndirect (drawCount > 1 in a single indirect call).
    bool multiDrawIndirect = false;
    // True when the device supports non-zero firstInstance in indirect draws
    // (the gfx filter packs cluster ids there). Without it the filter's
    // commands are invalid — see the feature gate in VulkanCore init.
    bool multiDrawIndirectFirstInstance = false;
    uint32_t maxDrawIndirectCount = 0;
    bool shaderDrawParameters = false;
    bool drawIndirectCount = false;
    // True when the device supports shaderDemoteToHelperInvocation (the MASK
    // alpha-test shaders compile clip/discard to OpDemoteToHelperInvocation).
    bool shaderDemoteToHelperInvocation = false;
    // True when the device was created with fillModeNonSolid enabled
    // (PolygonMode::Line/Point in graphics pipelines). BuildGraphicsPipeline
    // clamps non-solid modes back to Fill when this is false.
    bool fillModeNonSolid = false;
    // True when VK_EXT_device_fault was enabled at device creation (probed,
    // never required). Gates DumpDeviceFaultInfo below.
    bool deviceFaultSupported = false;
    // True when VK_EXT_mesh_shader was enabled at device creation (probed,
    // never required): taskShader + meshShader features. Gates the
    // mesh-shader gfx filter path (DrawMeshTasks); the compute+indexed CPU
    // fallback stays otherwise.
    bool meshShaderSupported = false;
    bool meshQueriesEnabled = false;
    bool primitiveQueriesEnabled = false;
    // VK_EXT_mesh_shader device limits (VkPhysicalDeviceMeshShaderPropertiesEXT),
    // captured at device creation. The task-dispatch X/Y grid is sized from
    // maxTaskWorkGroupCount; the old hardcoded 1024x1024 silently zeroed the
    // dispatch (y > maxY) on scenes exceeding 1M task groups.
    ComputeCapabilities computeCapabilities{};
    MeshShaderLimits meshShaderLimits{};
    bool rayQueriesSupported = false;
    bool opacityMicromapsSupported = false;
    // The ACTIVE physical device's name (captured at the device pick from
    // the real VkPhysicalDeviceProperties — never guessed, never hardcoded;
    // the single-device engine makes the process-global the honest scope).
    // Serves ActiveDeviceName() (the stats HUD's GPU line).
    char activeDeviceName[256] = "unknown";
};

// Volk dispatch and the device capability snapshot have one owner. A
// rejected second core must leave both untouched. Clearing the entire
// record also covers a failure halfway through physical device selection.
class DeviceState {
  public:
    bool TryAcquire() {
        return !active_.exchange(true);
    }

    bool Active() const {
        return active_.load();
    }

    void Release() {
        caps = {};
        active_.store(false);
    }

    DeviceCapabilities caps;

  private:
    std::atomic_bool active_{false};
};

} // namespace smvk::detail::vulkan
