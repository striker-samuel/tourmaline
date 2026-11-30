// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <volk.h>
#include <stdexcept>
#include <string>
#include <vector>

namespace smvk::detail {
// Count/data enumerations can change between calls. Retry VK_INCOMPLETE,
// never use data on error, and return only the reported element count.
template <class T, class F>
std::vector<T> EnumerateVulkan(F enumerate, const char* operation) {
    const auto error = [operation](VkResult result) {
        return std::runtime_error(std::string(operation) + " failed: VkResult " +
                                  std::to_string(static_cast<int>(result)));
    };
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        uint32_t count = 0;
        VkResult result = enumerate(&count, nullptr);
        if (result == VK_INCOMPLETE)
            continue;
        if (result != VK_SUCCESS)
            throw error(result);
        if (count == 0)
            return {};
        std::vector<T> values(count);
        result = enumerate(&count, values.data());
        if (result == VK_INCOMPLETE)
            continue;
        if (result != VK_SUCCESS)
            throw error(result);
        if (count > values.size())
            throw std::runtime_error(std::string(operation) + ": invalid returned count");
        values.resize(count);
        return values;
    }
    throw error(VK_INCOMPLETE);
}
} // namespace smvk::detail
