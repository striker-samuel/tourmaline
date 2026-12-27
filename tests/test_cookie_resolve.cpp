// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// No Vulkan host required. Feed the resolver the same reversed D32 samples
// the position-only capture writes.
#include <Engine/GI/light_cookie_bake.h>
#include <algorithm>
#include <iostream>
#include <limits>

int main() {
    int failures = 0;
    auto check = [&](bool ok, const char* name) {
        if (!ok) {
            std::cerr << "FAIL " << name << '\n';
            ++failures;
        }
    };
    constexpr unsigned size = 64;
    constexpr float nearPlane = 0.0001f;
    std::vector<float> depth(size * size);
    std::vector<uint8_t> pixels;
    std::string err;
    auto resolve = [&](float radius) {
        return tour::ResolveSpotCookie(depth, size, nearPlane, 5, radius, pixels, err);
    };
    auto at = [&](unsigned x, unsigned y) { return pixels.at(4 * (y * size + x)); };
    for (unsigned y = 8; y < 32; ++y)
        for (unsigned x = 16; x < 48; ++x)
            depth[y * size + x] = nearPlane / 2;
    depth[48 * size + 32] = nearPlane / 6;
    check(resolve(0), "hard resolve");
    check(at(32, 8) == 0 && at(32, 7) == 255, "hard edge and row orientation");
    check(at(32, 48) == 255, "behind receiver");
    check(resolve(4), "soft resolve");
    check(at(32, 7) > at(32, 8) && at(32, 7) < 255 && at(32, 8) > 0, "penumbra");
    check(at(32, 16) == 0 && at(0, 0) == 255, "opaque and clear interiors");
    check(at(32, 7) == at(15, 20), "isotropic filter");
    check(at(32, 2) == 255 && resolve(12) && at(32, 2) < 255, "wider penumbra");
    for (size_t i = 0; i < pixels.size(); i += 4)
        check(pixels[i] == pixels[i + 1] && pixels[i] == pixels[i + 2] && pixels[i + 3] == 255,
              "opaque grayscale");
    auto previous = pixels;
    check(resolve(12) && pixels == previous, "deterministic rebake");
    std::fill(depth.begin(), depth.end(), 0);
    check(resolve(32) && std::all_of(pixels.begin(), pixels.end(), [](auto c) { return c == 255; }),
          "clear at maximum radius");
    check(!resolve(-1) && pixels.empty() && !err.empty(), "negative softness");
    check(!resolve(33), "excessive softness");
    depth[0] = std::numeric_limits<float>::quiet_NaN();
    check(!resolve(1), "invalid readback");
    depth.clear();
    check(!resolve(1), "missing readback");
    std::cout << failures << " cookie resolve failures\n";
    return failures != 0;
}
