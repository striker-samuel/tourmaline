// SPDX-License-Identifier: MIT
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../external/stb/stb_image_write.h"
#include "lm_png.h"
#include <iostream>

int main(int argc, char** argv) {
    if (argc != 3)
        return 64;
    tour::SgLightmapAtlas atlas;
    std::string err;
    if (!tour::SgLightmapAtlas::ReadFile(argv[1], atlas, err) || atlas.chunks.size() != 1) {
        std::cerr << "Expected one baked chart: " << err << '\n';
        return 1;
    }
    // Same dark payload, now deliberately mark its only chart as unrasterized.
    if (!pakcook::WriteLightmapPinkPng(atlas, {0}, argv[2], err)) {
        std::cerr << err << '\n';
        return 1;
    }
    std::cout << atlas.width << ' ' << atlas.height << '\n';
    return 0;
}
