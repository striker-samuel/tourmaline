// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace tour {
// CPU routing for the camera, before indirect counts are known. A tree
// layer can use different backends for solid geometry and fitted cards.
struct ProceduralPaths {
    struct Count {
        uint32_t mesh{}, fallback{};
        void add(bool taskMesh, uint32_t layers = 1) {
            (taskMesh ? mesh : fallback) += layers;
        }
    };
    Count trees, cards, opaque, scatter;

    void placement(bool canopy, bool hasCards, bool taskMesh, bool cardMesh) {
        (canopy ? trees : opaque).add(taskMesh);
        if (hasCards)
            cards.add(taskMesh && cardMesh);
    }
};
} // namespace tour
