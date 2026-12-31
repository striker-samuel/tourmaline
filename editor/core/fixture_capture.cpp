// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "fixture_capture.h"
#include <Engine/Renderer/vertex_layouts.h>
#include <Engine/Utils/shader_library.h>

namespace editor {
namespace {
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

bool FixtureCapture::Record(smvk::ResourceManager& rm,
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

} // namespace editor
