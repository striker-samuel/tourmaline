// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_app.h"
#include <Engine/GI/light_cookie_bake.h>
#include <Engine/Renderer/vertex_layouts.h>
#include <Engine/Scene/scene_tables.h>
#include <Engine/Utils/LutIo.h>
#include <Engine/Utils/shader_library.h>
#include <algorithm>
#include <artifact_cache/assetdb.h>
#include <cmath>
#include <filesystem>
#include <imgui.h>
#include <source_import/asset_export.h>

namespace editor {
namespace {
struct CookieDraw {
    mutable smvk::ShaderProgram program;
    smvk::BufferHandle vertices, indices;
    uint32_t count;
    struct Push {
        float invTanOuter, nearPlane;
    } push;
};
static_assert(sizeof(CookieDraw::Push) == 8);

void RecordCookie(smvk::CommandBuffer& cmd, const smvk::FrameContext&, const smvk::PassData& pd) {
    const auto& draw = *static_cast<const CookieDraw*>(pd.config);
    static const smvk::VertexLayoutDesc layout{
        .bindings = {{.binding = 0,
                      .stride = sizeof(glm::vec3),
                      .inputRate = smvk::VertexInputRate::Vertex,
                      .attributes = {{.semantic = smvk::VertexSemantic::Position,
                                      .location = 0,
                                      .format = smvk::Format::RGB32_Float,
                                      .offset = 0}}}}};
    cmd.BindVertexBuffer(draw.vertices, 0, 0);
    cmd.BindIndexBuffer(draw.indices, 0);
    cmd.BindRenderPipeline(draw.program,
                           layout,
                           smvk::DepthSettings{.depthFunc = smvk::CompareOp::Greater,
                                               .writeEnable = true,
                                               .depthTestEnable = true},
                           smvk::StencilSettings::DefaultDisabled(),
                           smvk::BlendSettings::Opaque(),
                           smvk::MSAASettings::Count1(),
                           smvk::RasterSettings{.cullMode = smvk::CullMode::None});
    cmd.PushConstants(0, sizeof(draw.push), &draw.push, smvk::ShaderStage::All);
    cmd.DrawIndexed(draw.count, 1, 0, 0);
}

} // namespace

// RenderGraph::Execute only records. Keep every resource alive until the
// swapchain has submitted the frame and the synchronous readback completes.
struct EditorApp::FixtureCapture {
    smvk::Holder<smvk::ShaderModuleHandle> vs;
    smvk::Holder<smvk::BufferHandle> vb, ib;
    smvk::Holder<smvk::ImageHandle> image;
    smvk::Holder<smvk::ImageViewHandle> view;
    smvk::LogicalImageViewHandle target;
    CookieDraw draw;
    tour::LightCookieBake recipe;
    bool Record(smvk::ResourceManager& rm,
                smvk::RenderGraph& graph,
                const tour::SpotCookieCapture& geo);
};

bool EditorApp::FixtureCapture::Record(smvk::ResourceManager& rm,
                                       smvk::RenderGraph& graph,
                                       const tour::SpotCookieCapture& geo) {
    using namespace smvk;
    const auto res = recipe.resolution;
    vs = rm.CreateShaderModule(tour::Read("content/shaders/fixture_cookie.vert.hlsl.spv"),
                               "fixture cookie");
    const size_t vbSize = geo.vertices.size() * sizeof(glm::vec3);
    const size_t ibSize = geo.indices.size() * sizeof(uint32_t);
    vb = rm.CreateBuffer(vbSize, BufferType_Vertex, "cookie positions");
    ib = rm.CreateBuffer(ibSize, BufferType_Index, "cookie indices");
    image = rm.CreateImage({.extent = {res, res, 1},
                            .format = Format::D32_Float,
                            .usage = ImageUsage::DepthStencilAttachment | ImageUsage::TransferSrc,
                            .name = "fixture depth"});
    if (vs.empty() || vb.empty() || ib.empty() || image.empty())
        return false;
    view = rm.CreateImageView(image,
                              {.format = Format::D32_Float,
                               .subresourceRange = {ImageAspect::Depth, 0, 1, 0, 1},
                               .name = "fixture depth view"});
    if (view.empty())
        return false;
    rm.UploadDataToBuffer(vb,
                          geo.vertices.data(),
                          vbSize,
                          PipelineStageBit_AllGraphics,
                          AccessFlags::VertexAttributeRead);
    rm.UploadDataToBuffer(
        ib, geo.indices.data(), ibSize, PipelineStageBit_AllGraphics, AccessFlags::IndexRead);
    const Shader shader{.module = vs, .entryPoint = "mainVS", .stage = ShaderStage::Vertex};
    draw = CookieDraw{{.shaders = {shader}, .shaderCount = 1},
                      vb,
                      ib,
                      uint32_t(geo.indices.size()),
                      {1.f / geo.tanOuter, geo.nearPlane}};
    target = graph.AddExternalImageView(view, Format::D32_Float, "fixture depth");
    if (target.empty())
        return false;
    graph.AddPass("FixtureCookie")
        .SetOffset(0, 0)
        .SetExtent({res, res})
        .SetDepth(
            target, AttachmentLoadOp::Clear, AttachmentStoreOp::Store, ClearDepthStencil(0, 0))
        .SetRecordFn(&RecordCookie, &draw);
    return true;
}

void EditorApp::DrawFixtureCookie(uint32_t node) {
    if (!ImGui::TreeNode("Bake fixture cookie"))
        return;
    auto& scene = m_world->m_hierarchy;
    const auto& id = tour::GetNodeUuid(scene, node);
    auto& draft = m_cookieDraft;
    if (draft.lightUuid != id) {
        const auto it = std::find_if(m_lightCookieBakes.begin(),
                                     m_lightCookieBakes.end(),
                                     [&](const auto& b) { return b.lightUuid == id; });
        draft = it == m_lightCookieBakes.end() ? tour::LightCookieBake{} : *it;
        draft.lightUuid = id;
        m_cookieStatus.clear();
    }
    int level = int(std::log2(draft.resolution)) - 4;
    if (ImGui::Combo("Resolution",
                     &level,
                     "16\0"
                     "32\0"
                     "64\0"
                     "128\0"
                     "256\0"
                     "512\0"
                     "1024\0"
                     "2048\0"
                     "4096\0"))
        draft.resolution = 16u << level;
    ImGui::SliderFloat(
        "Softness (px)", &draft.softnessPixels, 0, 32, "%.1f", ImGuiSliderFlags_AlwaysClamp);
    ImGui::DragFloat("Receiver (m)",
                     &draft.captureDistance,
                     0.01f,
                     0.001f,
                     10000.f,
                     "%.3f",
                     ImGuiSliderFlags_AlwaysClamp);
    ImGui::TextWrapped("Select fixture meshes, then Ctrl-click this spot last. Only selected mesh "
                       "nodes cast shadows.");
    std::vector<uint32_t> meshes;
    for (auto n : m_selection)
        if (n != node && tour::IsNodeAlive(scene, n) && tour::FindMesh(scene, n))
            meshes.push_back(n);
    ImGui::Text("%zu selected / %zu saved", meshes.size(), draft.occluderUuids.size());
    if (m_projectRoot.empty())
        ImGui::TextDisabled("Open a project to write the texture.");
    ImGui::BeginDisabled(m_projectRoot.empty() || m_cookieRequest.has_value());
    ImGui::BeginDisabled(meshes.empty() || meshes.size() > 4096);
    if (ImGui::Button("Bake Selection")) {
        auto key = [&](uint32_t n) {
            if (tour::GetNodeUuid(scene, n).empty())
                tour::SetNodeUuid(scene, n, tour::GenerateUuid());
            return tour::GetNodeUuid(scene, n);
        };
        draft.lightUuid = key(node);
        auto request = draft;
        request.occluderUuids.clear();
        for (auto n : meshes)
            request.occluderUuids.push_back(key(n));
        m_cookieRequest = std::move(request);
    }
    ImGui::EndDisabled();
    ImGui::BeginDisabled(draft.occluderUuids.empty());
    if (ImGui::Button("Rebake Saved Meshes"))
        m_cookieRequest = draft;
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (!m_cookieStatus.empty())
        ImGui::TextWrapped("%s", m_cookieStatus.c_str());
    if (!draft.output.empty() && !m_world->pages.empty() && m_world->pages[0]) {
        if (auto h = m_world->pages[0]->FindTextureByUri(draft.output))
            if (const ImTextureID thumb = TextureThumb(*h).id)
                ImGui::Image(thumb, ImVec2(128, 128));
    }
    ImGui::TreePop();
}

void EditorApp::ReportCookie(std::string message) {
    m_cookieStatus = std::move(message);
    Log("Fixture cookie: " + m_cookieStatus);
}

void EditorApp::RecordFixtureCookie() {
    auto capture = std::make_shared<FixtureCapture>();
    capture->recipe = std::move(*m_cookieRequest);
    m_cookieRequest.reset();
    if (!m_world || m_projectRoot.empty())
        return ReportCookie("No project open.");
    tour::SpotCookieCapture geo;
    std::string err;
    if (!tour::PrepareSpotCookieCapture(*m_world, capture->recipe, geo, err))
        return ReportCookie(err);
    try {
        if (!capture->Record(*m_context, *m_rendergraph, geo))
            return ReportCookie("Depth capture failed. Check shaders and GPU resources.");
    } catch (const std::exception& e) {
        return ReportCookie(e.what());
    }
    m_fixtureCapture = std::move(capture);
}

void EditorApp::FinishFixtureCookie() {
    namespace fs = std::filesystem;
    auto capture = std::move(m_fixtureCapture);
    m_rendergraph->FreeImageView(capture->target);
    auto& recipe = capture->recipe;
    auto& scene = m_world->m_hierarchy;
    uint32_t node = 0;
    while (node < scene.hierarchy.size() &&
           (!tour::IsNodeAlive(scene, node) || tour::GetNodeUuid(scene, node) != recipe.lightUuid))
        ++node;
    if (node == scene.hierarchy.size())
        return ReportCookie("Light no longer exists.");
    auto saved = std::find_if(m_lightCookieBakes.begin(),
                              m_lightCookieBakes.end(),
                              [&](const auto& b) { return b.lightUuid == recipe.lightUuid; });
    if (saved == m_lightCookieBakes.end() && m_lightCookieBakes.size() >= 4096)
        return ReportCookie("Recipe limit reached.");
    std::vector<float> depth(size_t(recipe.resolution) * recipe.resolution);
    if (!m_context->DownloadDataFromImage(capture->image,
                                          smvk::ImageLayout::DepthStencilAttachmentOptimal,
                                          depth.data(),
                                          depth.size() * sizeof(float)))
        return ReportCookie("Depth readback failed.");
    std::string err;
    std::vector<uint8_t> pixels;
    if (!tour::ResolveSpotCookie(depth,
                                 recipe.resolution,
                                 capture->draw.push.nearPlane,
                                 recipe.captureDistance,
                                 recipe.softnessPixels,
                                 pixels,
                                 err))
        return ReportCookie(err);

    // Only overwrite our generated pair. Never use an arbitrary recipe path
    // as a filesystem write target.
    const std::string prefix = "content/textures/fixture_";
    const auto token = fs::path(recipe.output).stem().string();
    const bool generated =
        token.size() == 40 && token.starts_with("fixture_") &&
        token.find_first_not_of("0123456789abcdefABCDEF", 8) == std::string::npos &&
        recipe.output == "content/textures/" + token + ".texture";
    if (!generated)
        recipe.output = prefix + tour::GenerateUuid() + ".texture";
    const auto tex = fs::path(m_projectRoot) / recipe.output;
    auto png = tex;
    png.replace_extension(".png");
    std::error_code ec;
    fs::create_directories(tex.parent_path(), ec);
    if (ec)
        return ReportCookie(ec.message());
    smvk::assets::TextureAsset asset;
    const bool existing = fs::exists(tex, ec);
    if (ec)
        return ReportCookie(ec.message());
    if (existing) {
        if (!smvk::assets::LoadTextureAsset(tex, asset, err) ||
            asset.source != png.filename().string() || asset.colorspace != 1 || asset.wrap != 1 ||
            asset.format != 0)
            return ReportCookie("Output conflicts with an existing asset.");
    } else {
        if (fs::exists(png, ec))
            return ReportCookie("Output image already exists.");
        asset.guid = tour::GenerateUuid();
    }
    asset.name = tex.stem().string();
    asset.source = png.filename().string();
    asset.colorspace = 1;
    asset.wrap = 1;
    // Stage the PNG and keep the last good source until the live import
    // succeeds. A normal rebake never rewrites the descriptor or its GUID.
    const auto temp = tex.parent_path() / (tour::GenerateUuid() + ".tmp");
    const auto backup = tex.parent_path() / (tour::GenerateUuid() + ".bak");
    const bool hadImage = fs::exists(png, ec);
    if (ec)
        return ReportCookie(ec.message());
    if (!tour::LutWritePng(
            temp.string().c_str(), recipe.resolution, recipe.resolution, pixels.data())) {
        fs::remove(temp, ec);
        return ReportCookie("Could not write " + asset.source);
    }
    if (hadImage)
        fs::rename(png, backup, ec);
    if (ec) {
        fs::remove(temp, ec);
        return ReportCookie("Could not replace " + asset.source);
    }
    fs::rename(temp, png, ec);
    if (ec || (!existing && !smvk::assets::SaveTextureAsset(tex, asset, err)) ||
        !ImportCookieTexture(recipe.output, true)) {
        if (ec)
            err = ec.message();
        fs::remove(temp, ec);
        if (!existing)
            fs::remove(tex, ec);
        fs::remove(png, ec);
        if (hadImage) {
            fs::rename(backup, png, ec);
            if (ec)
                return ReportCookie("Restore previous image from " + backup.string());
        }
        return ReportCookie(err.empty() ? "Texture import failed. See console." : err);
    }
    if (hadImage)
        fs::remove(backup, ec);

    if (!existing) {
        if (!smvk::cache::WriteAssetMeta(tex.generic_string(), asset.guid, "texture", err))
            Log("Cookie metadata: " + err);
        AdoptProjectAsset(tex.generic_string(), "texture");
    }
    NotifyAssetChanged(
        tex.generic_string(), AssetUpdates::Kind::Texture, AssetUpdates::Source::Editor, 0);
    if (saved == m_lightCookieBakes.end())
        m_lightCookieBakes.push_back(recipe);
    else
        *saved = recipe;
    m_cookieDraft = recipe;
    m_tourDirty = true;
    EditCmd c{};
    c.verb = EditVerb::SetLightAttr;
    c.node = node;
    c.lightAttr = "cookie";
    c.afterText = recipe.output;
    ReadNodeLightAttr(node, "cookie", c.beforeVec4, c.beforeNum, c.beforeFlag, c.beforeText);
    if (c.beforeText != c.afterText)
        Do(c);
    ReportCookie("Baked " + recipe.output);
}
} // namespace editor
