// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/App/SettingsRegistry.h>
#include <Engine/Asset/content_registry.h>
#include <Engine/Asset/pak.h>
#include <Engine/Asset/pak_pager.h>

#include <cstdio>
#include <exception>
#include <string>

namespace app {

// Resolve one complete registry before attachment. The session already mounted
// these directories during discovery. Only fetch the selected settings page.
inline tour::SettingsRegistry LoadSessionSettings(tour::ContentRegistry& registry, bool pakOnly) {
    tour::SettingsRegistry loose;
    if (!pakOnly && tour::SettingsRegistry::TryLoadLoose(loose))
        return loose;

    for (const auto& provider : registry.ProviderInfos()) {
        if (!provider.enabled || provider.type != tour::ContentProvider::Type::Pak)
            continue;
        std::string error;
        auto pager = registry.PagerFor(provider.name, error);
        if (pager) {
            const auto* entry =
                pager->Reader().Find(tour::PakAssetKind::Settings, tour::kPakSettingsPath);
            if (!entry)
                continue;
            auto page = pager->Read(*entry, error);
            if (page) {
                try {
                    auto result = tour::SettingsRegistry::ParseBytes(page.bytes());
                    result.source = "pak:" + provider.name + "/settings.ini";
                    std::fprintf(
                        stderr, "[Settings] Loaded %s/settings.ini\n", provider.name.c_str());
                    return result;
                } catch (const std::exception& e) {
                    error = e.what();
                }
            }
        }
        std::fprintf(stderr, "[Settings] %s: %s\n", provider.name.c_str(), error.c_str());
    }
    return {};
}

} // namespace app
