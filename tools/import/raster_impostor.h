// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <filesystem>

// Generate and import a sibling card model for the first count mesh prototypes.
// A zero count selects every mesh in the input.
void BakeRasterImpostors(const std::filesystem::path& input, unsigned resolution, unsigned count);
