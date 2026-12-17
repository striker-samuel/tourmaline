// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Standalone texture exporter. See docs/bistro_terrain.md for invocation.
#include <Engine/Rendergraph/terrain_relief.h>
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#include <cstdio>
#include <filesystem>

int main(int argc, char** argv) {
    using namespace tour::terrain_relief;
    namespace fs = std::filesystem;
    if (argc != 2) {
        std::fprintf(stderr, "Usage: terrain_relief <output-directory>\n");
        return 2;
    }
    // Reference linear colours only. In game the world palette supplies them.
    constexpr float base[Count][4] = {{0.135f, 0.198f, 0.047f, 0.9f},
                                      {0.24f, 0.107f, 0.049f, 0.84f},
                                      {0.089f, 0.062f, 0.035f, 0.48f},
                                      {0.086f, 0.081f, 0.093f, 0.78f}};
    const auto srgb = [](float v) {
        return Byte(v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(v, 1.f / 2.4f) - 0.055f);
    };
    constexpr unsigned pixels = Size * Size;
    std::vector<uint8_t> preview(4 * pixels * 3);
    for (unsigned k = 0; k < Count; ++k) {
        const auto dir = fs::path(argv[1]) / Names[k];
        fs::create_directories(dir);
        const auto tex = Bake(Material(k));
        std::vector<uint8_t> albedo(3 * pixels), normals(3 * pixels), height(pixels),
            roughness(pixels);
        for (unsigned i = 0; i < pixels; ++i) {
            const auto t = tex[i];
            const float dx = t.x * (2.f / 255.f) - 1.f, dy = t.y * (2.f / 255.f) - 1.f;
            const float dz = std::sqrt(Sat(1.f - dx * dx - dy * dy));
            normals[3 * i] = t.x;
            normals[3 * i + 1] = t.y;
            normals[3 * i + 2] = Byte(0.5f + 0.5f * dz);
            height[i] = t.height;
            const float pigment = t.pigment / 255.f - 0.5f;
            roughness[i] = Byte(base[k][3] - 0.18f * pigment);
            const float light = 0.26f + 1.35f * Sat(0.52f * dz - 0.48f * dx - 0.707f * dy);
            const unsigned p = ((k / 2 * Size + i / Size) * 2 * Size + k % 2 * Size + i % Size) * 3;
            for (unsigned c = 0; c < 3; ++c) {
                const float v = base[k][c] * (1.f + 1.28f * pigment);
                albedo[i * 3 + c] = srgb(v);
                preview[p + c] = srgb(v * light);
            }
        }
        const auto write = [&](const char* name, int channels, const void* bytes) {
            return stbi_write_png((dir / name).string().c_str(), Size, Size, channels, bytes, 0) !=
                   0;
        };
        if (!write("normal.png", 3, normals.data()) || !write("albedo.png", 3, albedo.data()) ||
            !write("roughness.png", 1, roughness.data()) ||
            !write("height.png", 1, height.data()) || !write("packed.png", 4, tex.data()))
            return 1;
        std::printf("%s: %.2f m repeat, %.3f m relief\n", Names[k], Period[k], Relief[k]);
    }
    return stbi_write_png((fs::path(argv[1]) / "preview.png").string().c_str(),
                          2 * Size,
                          2 * Size,
                          3,
                          preview.data(),
                          0)
               ? 0
               : 1;
}
