// SPDX-License-Identifier: MIT
#include <SDL3/SDL.h>
#include <volk.h>
#include <Engine/App/world_page.h>
#include <Engine/RHI/resource_manager.h>
#include <Engine/RHI/swapchain.h>
#include <Engine/Rendergraph/rendergraph.h>
#include <Engine/Scene/scene.h>
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "MaterialSidecar.h"
#include <iostream>
#include <memory>

namespace {
using Primitive = app::ThumbnailGenerator::Primitive;

std::vector<uint8_t> Render(const std::string& path, Primitive primitive) {
    if (!SDL_Init(SDL_INIT_VIDEO))
        throw std::runtime_error(SDL_GetError());
    struct Quit {
        ~Quit() { SDL_Quit(); }
    } quit;
    std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window(
        SDL_CreateWindow("ThumbnailBaker", 64, 64, SDL_WINDOW_HIDDEN | SDL_WINDOW_VULKAN),
        SDL_DestroyWindow);
    if (!window)
        throw std::runtime_error(SDL_GetError());
    if (volkInitialize() != VK_SUCCESS)
        throw std::runtime_error("Vulkan loader unavailable");
    smvk::ResourceManager rm(window.get());
    smvk::Swapchain swap(rm, window.get());
    auto graph = std::make_unique<smvk::RenderGraph>(rm);
    auto page = std::make_unique<tour::WorldPage>(&rm);
    std::string error;
    auto handle = smvk::assets::ImportMaterialAssetToCluster(*page, path, &rm, error);
    if (handle.empty() || page->FindTextureByUri("editor://error_texture"))
        throw std::runtime_error("Invalid material or missing texture: " + error);
    auto* material = page->materials.get(handle);
    app::ThumbnailGenerator generator;
    graph->NewFrame();
    if (!material || !generator.Prepare(rm, *graph) || !generator.Record(*material, primitive))
        throw std::runtime_error("Failed to prepare thumbnail pass");
    rm.FlushUploads();
    rm.WaitForUploads();
    auto fb = swap.AcquireFramebuffer();
    rm.UpdateDescriptors(fb.frameIndex);
    smvk::FrameContext fc{};
    fc.rg = graph.get();
    graph->Execute(fb, &fc);
    swap.EndAndPresentFramebuffer(fb);
    std::vector<uint8_t> pixels;
    if (!generator.Readback(pixels))
        throw std::runtime_error("Thumbnail readback failed");
    return pixels;
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 4) {
        std::cerr << "thumbnailbaker PROJECT MATERIAL_GUID sphere|cube|plane\n";
        return 64;
    }
    const std::string shape(argv[3]);
    if (shape != "sphere" && shape != "cube" && shape != "plane")
        throw std::runtime_error("Expected sphere, cube or plane");
    const auto root = std::filesystem::canonical(argv[1]);
    std::string error, path;
    smvk::cache::AssetDatabase db;
    if (!db.Open((root / ".tourmaline").generic_string(), root.generic_string(), error,
                 smvk::cache::AssetDatabase::Access::ReadOnly))
        throw std::runtime_error(error);
    const auto target = app::preview::Sidecar(db, root.generic_string(), argv[2]);
    if (target.empty() || !db.PathForGuid(argv[2], path))
        throw std::runtime_error("Material GUID or source does not match the project registry");
    const auto pixels = Render(path, shape == "sphere" ? Primitive::Sphere :
                                     shape == "cube" ? Primitive::Cube : Primitive::Plane);
    if (app::preview::Sidecar(db, root.generic_string(), argv[2]) != target ||
        !app::preview::WriteThumbnail(target, pixels))
        throw std::runtime_error("Source changed or thumbnail publication failed");
    std::cout << target << '\n';
    return 0;
} catch (const std::exception& e) {
    std::cerr << "ThumbnailBaker: " << e.what() << '\n';
    return 1;
}
