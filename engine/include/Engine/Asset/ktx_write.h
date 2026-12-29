// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct ktxTexture2;

namespace tour {
// Write the existing KTX2 payload and metadata into caller-owned storage.
// Clears bytes on failure. No libktx allocation escapes the DLL.
bool WriteKtx2Blob(ktxTexture2& texture, std::vector<uint8_t>& bytes, std::string* err = nullptr);
} // namespace tour
