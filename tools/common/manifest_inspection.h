// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <iosfwd>
#include <span>

namespace tour {
class PakReader;
}

namespace tool {
// Keep presentation policy in the CLI. Both tools decode the same records.
enum class NodeDetail { Translation, TransformColumns };

void DumpManifestFromPak(std::ostream& out,
                         const tour::PakReader& reader,
                         NodeDetail detail,
                         std::span<const uint32_t> onlyNodes = {});
} // namespace tool
