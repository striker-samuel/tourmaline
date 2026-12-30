// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <string>

namespace editor::ecotope {
// Snapshot for the dialog and TCP. A zero width denotes a derived field
// or a spatial provider with no raster. Never retain a live provider.
struct GridChannel {
    std::string id, name, packing, precision;
    unsigned width{}, cooked{};
    double metres{};
    double density(unsigned cells) const {
        return metres > 0 ? cells / metres : 0.;
    }
};
} // namespace editor::ecotope
