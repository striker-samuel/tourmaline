// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "loader_enumeration.h"
#include <cstdio>

int main() {
    using smvk::detail::EnumerateVulkan;
    int calls = 0;
    auto values = EnumerateVulkan<int>([&](uint32_t* count, int* data) {
        ++calls;
        if (!data) {
            *count = calls == 1 ? 1 : 3;
            return VK_SUCCESS;
        }
        if (calls == 2)
            return VK_INCOMPLETE;
        data[0] = 17;
        data[1] = 42;
        *count = 2;
        return VK_SUCCESS;
    }, "retry");
    if (calls != 4 || values != std::vector<int>{17, 42})
        return 1;
    values = EnumerateVulkan<int>([](uint32_t* count, int*) {
        *count = 0;
        return VK_SUCCESS;
    }, "empty");
    if (!values.empty())
        return 2;
    try {
        EnumerateVulkan<int>([](uint32_t*, int*) { return VK_ERROR_INITIALIZATION_FAILED; },
                             "count error");
        return 3;
    } catch (const std::runtime_error&) {}
    try {
        EnumerateVulkan<int>([](uint32_t* count, int* data) {
            *count = 1;
            return data ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_SUCCESS;
        }, "data error");
        return 4;
    } catch (const std::runtime_error&) {}
    calls = 0;
    try {
        EnumerateVulkan<int>([&](uint32_t* count, int* data) {
            ++calls;
            *count = 1;
            return data ? VK_INCOMPLETE : VK_SUCCESS;
        }, "bounded retries");
        return 5;
    } catch (const std::runtime_error&) {}
    if (calls != 16)
        return 6;
    std::puts("Vulkan loader enumeration tests passed");
    return 0;
}
