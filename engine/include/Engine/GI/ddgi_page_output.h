// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/GI/ddgi_page.h>
#include <Engine/Utils/file_update.h>
#include <filesystem>
#include <span>
#include <string>

namespace tour::gi {
// The in-memory renderer may also hold pages loaded from a pak. Only list
// pages actually installed in this output directory during the bake.
inline bool SaveDdgiPage(const std::filesystem::path& directory,
                         const smvk::ddgi::BakePageHeader& header,
                         std::span<const uint8_t> bytes,
                         std::string& diskManifest,
                         std::string& error) {
    namespace fs = std::filesystem;
    error.clear();
    if (directory.empty())
        return true;
    std::error_code ec;
    fs::create_directories(directory, ec);
    if (ec) {
        error =
            "Cannot create DDGI directory '" + directory.generic_string() + "': " + ec.message();
        return false;
    }
    const auto name = DdgiPageName(header);
    const auto entry = name + "\n";
    const auto previous = diskManifest.size();
    io::FileUpdate update(error);
    if (!update.Write(directory / name, bytes.data(), bytes.size()))
        return false;
    if (!diskManifest.starts_with(entry) && diskManifest.find("\n" + entry) == std::string::npos)
        diskManifest += entry;

    // Commit last even when refreshing the same page name. On failure
    // FileUpdate restores the old page, or removes a newly added page.
    io::StagedOutput manifest(directory / "ddgimanifest");
    if (!manifest.WriteAndPublish(diskManifest.data(), diskManifest.size(), error)) {
        diskManifest.resize(previous);
        return false;
    }
    update.Commit();
    return true;
}
} // namespace tour::gi
