// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Asset/tour.h>
#include <Engine/Utils/staged_output.h>
#include <filesystem>
#include <fstream>
#include <source_import/reference_layout.h>
#include <string>

namespace editor::prefab {
inline bool FingerprintFile(const std::filesystem::path& path, uint64_t& fingerprint) {
    std::ifstream input(path, std::ios::binary);
    if (!input)
        return false;
    uint64_t hash = 14695981039346656037ull;
    char bytes[65536];
    while (input) {
        input.read(bytes, sizeof(bytes));
        for (std::streamsize i = 0; i < input.gcount(); ++i)
            hash = (hash ^ static_cast<uint8_t>(bytes[i])) * 1099511628211ull;
    }
    if (!input.eof() || input.bad())
        return false;
    fingerprint = hash;
    return true;
}
inline bool CheckSources(const std::vector<tour::PrefabBinding::Layer>& layers,
                         std::string& error) {
    for (const auto& layer : layers) {
        uint64_t current{};
        if (!layer.fingerprint || !FingerprintFile(layer.path, current) ||
            current != layer.fingerprint) {
            error = std::filesystem::path(layer.path).filename().string() +
                    " changed or is unavailable. Reload the reference first.";
            return false;
        }
    }
    return true;
}
// A variant uses create-only publication. Apply checks the entire chain
// again immediately before replacement, including layers above the target.
inline bool Publish(const std::filesystem::path& path,
                    const tour::Doc& doc,
                    const std::vector<tour::PrefabBinding::Layer>& layers,
                    bool replace,
                    std::string& error) {
    tour::io::StagedOutput staged(path);
    if (!staged.Close()) {
        error = "Cannot create a staging file beside the prefab.";
        return false;
    }
    if (!tour::SaveTour(staged.Path().string(),
                        doc,
                        error,
                        tour::HeightEncoding::Individual,
                        path.filename().string()))
        return false;
    tour::Doc verified;
    std::vector<std::string> warnings;
    if (!tour::LoadTour(staged.Path().string(), verified, error, &warnings))
        return false;
    if (!warnings.empty()) {
        error = "Prefab failed verification. " + warnings.front();
        return false;
    }
    if (!CheckSources(layers, error))
        return false;
    std::error_code ec;
    if (!staged.Publish(replace, ec)) {
        error = "Cannot publish " + path.filename().string() + ". " + ec.message();
        return false;
    }
    return true;
}
} // namespace editor::prefab
