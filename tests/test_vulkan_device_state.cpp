// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "device_state.h"

#include <cstdio>
#include <cstring>

int main() {
    smvk::detail::vulkan::DeviceState device;
    auto& caps = device.caps;
    const auto empty = [&] {
        return !device.Active() && !caps.multiDrawIndirect &&
               !caps.multiDrawIndirectFirstInstance && !caps.maxDrawIndirectCount &&
               !caps.drawIndirectCount && !caps.shaderDemoteToHelperInvocation &&
               !caps.fillModeNonSolid && !caps.deviceFaultSupported && !caps.meshShaderSupported &&
               !caps.meshQueriesEnabled && !caps.primitiveQueriesEnabled &&
               !caps.computeCapabilities.maxWidth &&
               !caps.meshShaderLimits.maxTaskWorkGroupTotalCount && !caps.rayQueriesSupported &&
               !caps.opacityMicromapsSupported &&
               std::strcmp(caps.activeDeviceName, "unknown") == 0;
    };
    if (!empty() || !device.TryAcquire())
        return 1;
    // Simulate a first device exposing every optional path.
    std::snprintf(caps.activeDeviceName, sizeof(caps.activeDeviceName), "Full");
    caps.multiDrawIndirect = caps.multiDrawIndirectFirstInstance = caps.drawIndirectCount = true;
    caps.maxDrawIndirectCount = 100;
    caps.shaderDemoteToHelperInvocation = caps.fillModeNonSolid = caps.deviceFaultSupported = true;
    caps.meshShaderSupported = caps.meshQueriesEnabled = caps.primitiveQueriesEnabled = true;
    caps.computeCapabilities.maxWidth = 128;
    caps.meshShaderLimits.maxTaskWorkGroupTotalCount = 4096;
    caps.rayQueriesSupported = caps.opacityMicromapsSupported = true;
    if (device.TryAcquire() || !device.Active() || !caps.meshShaderSupported ||
        std::strcmp(caps.activeDeviceName, "Full") != 0)
        return 2;
    device.Release();
    if (!empty() || !device.TryAcquire())
        return 3;
    // Feature probing failed before creating the logical device.
    caps.computeCapabilities.maxWidth = 32;
    caps.deviceFaultSupported = true;
    device.Release();
    if (!empty() || !device.TryAcquire())
        return 4;
    caps.multiDrawIndirectFirstInstance = true;
    if (caps.computeCapabilities.maxWidth || caps.deviceFaultSupported ||
        caps.meshShaderSupported || caps.rayQueriesSupported ||
        !caps.multiDrawIndirectFirstInstance)
        return 5;
    device.Release();
    return empty() ? 0 : 6;
}
