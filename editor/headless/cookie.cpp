// SPDX-License-Identifier: MIT
#include <SDL3/SDL.h>
#include <volk.h>
#include "session.h"
#include "fixture_capture.h"
#include <Engine/RHI/resource_manager.h>
#include <Engine/RHI/swapchain.h>
#include <Engine/Utils/LutIo.h>
#include <artifact_cache/assetdb.h>
#include <source_import/asset_export.h>
#include <algorithm>
#include <iostream>

namespace editor {
namespace {
std::vector<uint8_t> Capture(tour::World& world, const tour::LightCookieBake& recipe) {
    std::string error;
    tour::SpotCookieCapture geometry;
    if (!tour::PrepareSpotCookieCapture(world, recipe, geometry, error))
        throw std::runtime_error(error);
    if (!SDL_Init(SDL_INIT_VIDEO))
        throw std::runtime_error(SDL_GetError());
    struct Quit {
        ~Quit() { SDL_Quit(); }
    } quit;
    std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window(
        SDL_CreateWindow("Cookie", 64, 64, SDL_WINDOW_HIDDEN | SDL_WINDOW_VULKAN),
        SDL_DestroyWindow);
    if (!window)
        throw std::runtime_error(SDL_GetError());
    if (volkInitialize() != VK_SUCCESS)
        throw std::runtime_error("GPU unavailable: Vulkan loader failed");
    smvk::ResourceManager rm(window.get());
    smvk::Swapchain swap(rm, window.get());
    auto graph = std::make_unique<smvk::RenderGraph>(rm);
    FixtureCapture capture;
    capture.recipe = recipe;
    graph->NewFrame();
    if (!capture.Record(rm, *graph, geometry))
        throw std::runtime_error("GPU cookie pass unavailable");
    rm.FlushUploads();
    rm.WaitForUploads();
    auto fb = swap.AcquireFramebuffer();
    rm.UpdateDescriptors(fb.frameIndex);
    smvk::FrameContext fc{};
    fc.rg = graph.get();
    graph->Execute(fb, &fc);
    swap.EndAndPresentFramebuffer(fb);
    std::vector<float> depth(size_t(recipe.resolution) * recipe.resolution);
    if (!rm.DownloadDataFromImage(capture.image, smvk::ImageLayout::DepthStencilAttachmentOptimal,
                                  depth.data(), depth.size() * sizeof(float)))
        throw std::runtime_error("GPU depth readback failed");
    graph->FreeImageView(capture.target);
    std::vector<uint8_t> pixels;
    if (!tour::ResolveSpotCookie(depth, recipe.resolution, geometry.nearPlane,
                                 recipe.captureDistance, recipe.softnessPixels, pixels, error))
        throw std::runtime_error(error);
    return pixels;
}
} // namespace

void BakeCookie(const Session& session, const std::string& light) {
    namespace fs = std::filesystem;
    const auto& recipes = session.document().lightCookieBakes;
    const auto recipe = std::find_if(recipes.begin(), recipes.end(),
                                     [&](const auto& r) { return r.lightUuid == light; });
    if (recipe == recipes.end())
        throw std::runtime_error("No saved cookie recipe for this light");
    const auto tex = session.root() / recipe->output;
    const auto stem = tex.stem().string();
    if (stem.size() != 40 || !stem.starts_with("fixture_") ||
        stem.find_first_not_of("0123456789abcdefABCDEF", 8) != std::string::npos ||
        recipe->output != "content/textures/" + stem + ".texture" ||
        fs::is_symlink(tex) || fs::is_symlink(tex.parent_path()) ||
        fs::is_symlink(session.root() / "content"))
        throw std::runtime_error("Expected a generated fixture texture inside project content");
    auto png = tex;
    png.replace_extension(".png");
    smvk::assets::TextureAsset asset;
    std::string error;
    if (!smvk::assets::LoadTextureAsset(tex, asset, error) ||
        asset.source != png.filename().string() || asset.colorspace != 1 || asset.wrap != 1 ||
        asset.format != 0 || fs::is_symlink(png))
        throw std::runtime_error("Rebake requires an existing fixture descriptor: " + error);
    const auto pixels = Capture(session.world(), *recipe);
    const auto stage = tex.parent_path() / (tour::GenerateUuid() + ".tmp");
    try {
        if (!tour::LutWritePng(stage.string().c_str(), recipe->resolution,
                               recipe->resolution, pixels.data()))
            throw std::runtime_error("Could not stage cookie image");
        smvk::assets::TextureAsset check;
        if (!smvk::assets::LoadTextureAsset(tex, check, error) || check.guid != asset.guid ||
            check.source != asset.source)
            throw std::runtime_error("Fixture descriptor changed during capture");
        fs::rename(stage, png);
    } catch (...) {
        std::error_code ec;
        fs::remove(stage, ec);
        throw;
    }
    std::cout << "Rebaked " << png << '\n';
}
} // namespace editor
