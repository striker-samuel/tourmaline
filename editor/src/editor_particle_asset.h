// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "editor_particle_lab.h"
#include <filesystem>

namespace editor::particles {
// A project document is independent of the scene's particle graph. History
// and preview live here only, never on a runtime world or in a release.
struct Effect {
    Lab lab;
    std::filesystem::path path;
    std::string source, saved, error;
    std::string guid; // Registry identity when opened, independent of later rescans.
    bool dirty{}, external{};
    Effect();
    void blank();
    bool open(const std::filesystem::path& file, bool discard = false);
    bool write(const std::filesystem::path& file, bool create);
    void edited();
    std::string text() const;
};
} // namespace editor::particles
