// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "ThumbnailGenerator.h"
#include <Engine/Camera/camera.h>
#include <Engine/Renderer/vertex_layouts.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <exception>
#include <vector>

#include <glm/gtc/matrix_transform.hpp>

#include <Engine/Renderer/mesh.h> // TerrainVertex + TerrainFullLayout
#include <Engine/Rendergraph/renderer.h>
#include <Engine/Utils/shader_library.h> // the unified shader reader (dev trees + engine-shaders.pak)
#include <Engine/platform.h>             // readFile (the .spv loader)

namespace app {

// Match both shader stages. MaterialValues already owns the complete
// channel layout, including custom scalar packing and two-channel normals.
struct alignas(16) MatBallPush {
    glm::mat4 viewProj;
    glm::vec4 eye;
    tour::MaterialValues material;
};
static_assert(offsetof(MatBallPush, eye) == 64 && offsetof(MatBallPush, material) == 80);
static_assert(sizeof(MatBallPush) == 208 && sizeof(MatBallPush) <= smvk::kEnginePushConstantSize);

namespace {
// TerrainFull uses a normalized tangent. This pass reuses its first two
// halves as texture coordinates, which must retain their original lengths.
void PackPreviewVertex(const tour::TerrainVertexSrc& src, tour::TerrainVertex& out) {
    tour::PackTerrainVertex(src, out);
    out.tangent[0] = glm::packHalf1x16(src.tangent.x);
    out.tangent[1] = glm::packHalf1x16(src.tangent.y);
}

struct MatBallFrame {
    smvk::ShaderProgram* program = nullptr;
    MatBallPush push{};
    smvk::BufferHandle skyVB{}, sphereVB{}, sphereIB{};
    uint32_t sphereIdx = 0, firstIndex = 0;
};
void RecordMatBall(smvk::CommandBuffer& cmd,
                   const smvk::FrameContext& fc,
                   const smvk::PassData& pd) {
    const MatBallFrame& f = fc.rg->FrameData().Get<MatBallFrame>(pd.frameSlot);
    smvk::RasterSettings raster{};
    raster.cullMode = smvk::CullMode::None;
    cmd.BindRenderPipeline(*f.program,
                           ::tour::TerrainFull,
                           smvk::DepthSettings::Disabled(),
                           smvk::StencilSettings::DefaultDisabled(),
                           smvk::BlendSettings::Opaque(),
                           smvk::MSAASettings::Count1(),
                           raster);
    cmd.PushConstants(0, sizeof(MatBallPush), &f.push, smvk::ShaderStage::All);
    cmd.BindVertexBuffer(f.skyVB, 0, 0);
    cmd.Draw(3, 1, 0, 0);
    cmd.BindVertexBuffer(f.sphereVB, 0, 0);
    cmd.BindIndexBuffer(f.sphereIB, 0);
    cmd.DrawIndexed(f.sphereIdx, 1, f.firstIndex, 0, 0);
}
} // namespace

ThumbnailGenerator::~ThumbnailGenerator() {
    if (!m_matBallLogical.empty())
        m_rendergraph->FreeImageView(m_matBallLogical);
}

bool ThumbnailGenerator::Prepare(smvk::ResourceManager& context, smvk::RenderGraph& graph) {
    if (m_matBallReady)
        return m_context == &context && m_rendergraph == &graph;
    // A previous attempt can have failed partway through setup. Release
    // the old view before replacing its backing image.
    m_matBallView = {};
    m_context = &context;
    m_rendergraph = &graph;
    const auto exhausted = [] {
        smvk::OnResourceExhaustion("ThumbnailGenerator::Prepare");
        return false;
    };
    // The sRGB attachment encodes the shader's linear tonemapped output.
    {
        smvk::ImageCreateInfo ci{};
        ci.extent = {Size, Size, 1};
        ci.format = smvk::Format::RGBA8_SRGB;
        ci.usage = smvk::ImageUsage::ColorAttachment | smvk::ImageUsage::TransferSrc |
                   smvk::ImageUsage::Sampled;
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.name = "matBall";
        m_matBallImage = m_context->CreateImage(ci, nullptr);
        if (m_matBallImage.empty())
            return exhausted();
        smvk::ImageViewCreateInfo vci{};
        vci.viewType = smvk::ImageViewType::View2D;
        vci.format = smvk::Format::Undefined; // inherit
        vci.subresourceRange = {smvk::ImageAspect::Color, 0, 1, 0, 1};
        vci.name = "matBallView";
        m_matBallView = m_context->CreateImageView(m_matBallImage, vci);
        if (m_matBallView.empty()) {
            m_matBallImage = {};
            return exhausted();
        }
    }
    // ---- Geometry: the sphere + the fullscreen-sky tri, both in
    // TerrainVertex (the probeball sphere recipe — the uv rides the
    // tangent halves' xy, the draw FLAG rides color.a: 255 = sphere,
    // 0 = sky).
    {
        constexpr int kSlices = 48;
        constexpr int kStacks = 32;
        constexpr float kPi = 3.14159265359f;
        const uint32_t rows = uint32_t(kStacks) + 1u;
        const uint32_t cols = uint32_t(kSlices) + 1u;
        const uint32_t verts = rows * cols;
        const uint32_t tris = uint32_t(kStacks) * uint32_t(kSlices) * 2u;
        // (Plain-size locals: `std::vector<T> v(size_t(n))` parses as a
        // function declaration — the most vexing parse; same as
        // probeball.cpp.)
        const size_t vertCountSz = size_t(verts);
        const size_t idxCountSz = size_t(tris) * 3u;
        std::vector<tour::TerrainVertex> sv(vertCountSz);
        std::vector<uint32_t> si(idxCountSz);
        {
            tour::TerrainVertex* out = sv.data();
            for (int j = 0; j <= kStacks; ++j) {
                const float phi = kPi * float(j) / float(kStacks);
                for (int i = 0; i <= kSlices; ++i) {
                    const float theta = 2.0f * kPi * float(i) / float(kSlices);
                    const glm::vec3 n(std::sin(phi) * std::cos(theta),
                                      std::cos(phi),
                                      std::sin(phi) * std::sin(theta));
                    tour::TerrainVertexSrc src{};
                    src.pos = n; // the unit sphere: pos == normal
                    src.normal = n;
                    // The sphere's analytic uv (equi): u = theta/2pi,
                    // v = phi/pi — packed into the tangent slot's xy.
                    src.tangent = glm::vec3(theta / (2.0f * kPi), phi / kPi, 0.0f);
                    src.color = glm::vec4(1.0f, 1.0f, 1.0f, 1.0f); // flag=1
                    PackPreviewVertex(src, *out);
                    ++out;
                }
            }
        }
        {
            uint32_t k = 0;
            for (int j = 0; j < kStacks; ++j) {
                for (int i = 0; i < kSlices; ++i) {
                    const uint32_t a = uint32_t(j) * cols + uint32_t(i);
                    const uint32_t b = a + 1u;
                    const uint32_t c = a + cols;
                    const uint32_t d = c + 1u;
                    // (The probeball winding note: the mirrored (a, +col,
                    // +row) order keeps the normal OUTWARD.)
                    si[k++] = a;
                    si[k++] = b;
                    si[k++] = c;
                    si[k++] = b;
                    si[k++] = d;
                    si[k++] = c;
                }
            }
        }
        m_matBallSphereVB = m_context->CreateBuffer(
            sizeof(tour::TerrainVertex) * sv.size(), smvk::BufferType_Vertex, "matBall sphere");
        m_matBallSphereIB = m_context->CreateBuffer(
            sizeof(uint32_t) * si.size(), smvk::BufferType_Index, "matBall indices");
        if (m_matBallSphereVB.empty() || m_matBallSphereIB.empty()) {
            m_matBallSphereVB = {};
            m_matBallSphereIB = {};
            return exhausted();
        }
        m_context->UploadDataToBuffer(m_matBallSphereVB,
                                      sv.data(),
                                      sizeof(tour::TerrainVertex) * sv.size(),
                                      smvk::PipelineStage(smvk::PipelineStageBit_AllGraphics),
                                      smvk::AccessFlags::VertexAttributeRead);
        m_context->UploadDataToBuffer(m_matBallSphereIB,
                                      si.data(),
                                      sizeof(uint32_t) * si.size(),
                                      smvk::PipelineStage(smvk::PipelineStageBit_AllGraphics),
                                      smvk::AccessFlags::IndexRead);
        m_matBallSphereIdx = uint32_t(si.size());
    }
    // A seventh quad shares the cube buffers. Face it squarely toward the same
    // camera so the plane shows UV 0..1 without perspective distortion.
    const glm::vec3 eye(2.0f, 1.52f, 2.9f);
    constexpr float fov = glm::radians(38.0f);
    {
        std::vector<tour::TerrainVertex> vertices;
        std::vector<uint32_t> indices;
        const glm::vec3 normals[] = {{1, 0, 0},
                                     {-1, 0, 0},
                                     {0, 1, 0},
                                     {0, -1, 0},
                                     {0, 0, 1},
                                     {0, 0, -1},
                                     glm::normalize(eye)};
        for (const glm::vec3& n : normals) {
            const glm::vec3 u = std::abs(n.y) > 0.5f ? glm::vec3(1, 0, 0) : glm::vec3(0, 1, 0);
            const glm::vec3 right = glm::normalize(glm::cross(u, n));
            const glm::vec3 up = glm::cross(n, right);
            const uint32_t base = uint32_t(vertices.size());
            const bool plane = base == 6 * 4;
            const float halfSize = plane ? .94f * glm::length(eye) * std::tan(fov * .5f) : .66f;
            for (int k = 0; k < 4; ++k) {
                const float x = (k == 0 || k == 3) ? -1.0f : 1.0f;
                const float y = (k < 2) ? -1.0f : 1.0f;
                tour::TerrainVertexSrc src{};
                src.pos = halfSize * (right * x + up * y + (plane ? glm::vec3(0) : n));
                src.normal = n;
                src.tangent = glm::vec3((x + 1.0f) * 0.5f, (1.0f - y) * 0.5f, 0.0f);
                src.color = glm::vec4(1.0f);
                tour::TerrainVertex packed{};
                PackPreviewVertex(src, packed);
                vertices.push_back(packed);
            }
            indices.insert(indices.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
        }
        m_matBallCubeVB = m_context->CreateBuffer(sizeof(tour::TerrainVertex) * vertices.size(),
                                                  smvk::BufferType_Vertex,
                                                  "material preview cube");
        m_matBallCubeIB = m_context->CreateBuffer(sizeof(uint32_t) * indices.size(),
                                                  smvk::BufferType_Index,
                                                  "material preview cube indices");
        if (m_matBallCubeVB.empty() || m_matBallCubeIB.empty())
            return exhausted();
        m_context->UploadDataToBuffer(m_matBallCubeVB,
                                      vertices.data(),
                                      sizeof(tour::TerrainVertex) * vertices.size(),
                                      smvk::PipelineStage(smvk::PipelineStageBit_AllGraphics),
                                      smvk::AccessFlags::VertexAttributeRead);
        m_context->UploadDataToBuffer(m_matBallCubeIB,
                                      indices.data(),
                                      sizeof(uint32_t) * indices.size(),
                                      smvk::PipelineStage(smvk::PipelineStageBit_AllGraphics),
                                      smvk::AccessFlags::IndexRead);
        m_matBallCubeIdx = uint32_t(indices.size()) - 6;
    }
    // ---- The sky triangle: NDC corners + the CPU-built world RAYS in
    // the normal slot. Leave a margin around both primitives.
    // Position the eye beyond all three visible faces of the cube.
    glm::vec3 at(0.0f, 0.0f, 0.0f);
    glm::vec3 up(0.0f, 1.0f, 0.0f);
    const glm::mat4 view = glm::lookAtRH(eye, at, up);
    glm::mat4 proj = tour::MakeReversedZProjRH(fov, 1.0f, 0.05f, 20.0f);
    proj[1][1] *= -1.0f; // Vulkan Y-flip before applying the view rotation
    m_matBallViewProj = proj * view;
    m_matBallEye = eye;
    {
        // Corner rays: unproject the NDC corners through the inverse
        // viewProj on the w=1 plane (a ray per corner; the FS normalizes
        // the interpolated ray).
        const glm::mat4 invVP = glm::inverse(m_matBallViewProj);
        const glm::vec2 corners[3] = {{-1.0f, -1.0f}, {3.0f, -1.0f}, {-1.0f, 3.0f}};
        tour::TerrainVertex tv[3]{};
        for (int c = 0; c < 3; ++c) {
            glm::vec4 wp = invVP * glm::vec4(corners[c], 1.0f, 1.0f);
            wp /= wp.w;
            tour::TerrainVertexSrc src{};
            src.pos = glm::vec3(corners[c], 0.0f);            // NDC through the VS
            src.normal = glm::normalize(glm::vec3(wp) - eye); // the ray
            src.tangent = glm::vec3(0.0f);
            src.color = glm::vec4(0.0f, 0.0f, 0.0f, 0.0f); // flag=0
            tour::PackTerrainVertex(src, tv[c]);
        }
        m_matBallSkyVB =
            m_context->CreateBuffer(sizeof(tv), smvk::BufferType_Vertex, "matBall sky tri");
        if (m_matBallSkyVB.empty())
            return exhausted();
        m_context->UploadDataToBuffer(m_matBallSkyVB,
                                      tv,
                                      sizeof(tv),
                                      smvk::PipelineStage(smvk::PipelineStageBit_AllGraphics),
                                      smvk::AccessFlags::VertexAttributeRead);
    }
    // ---- The program (the compiled shader pair — the engine's shader
    // set, matball.vert/frag.hlsl).
    try {
        m_matBallVsModule = m_context->CreateShaderModule(
            tour::Read("content/shaders/matball.vert.hlsl.spv"), "matBallVS");
        m_matBallFsModule = m_context->CreateShaderModule(
            tour::Read("content/shaders/matball.frag.hlsl.spv"), "matBallFS");
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[MatBall] shader compile: %s\n", e.what());
        return false;
    }
    if (m_matBallVsModule.empty() || m_matBallFsModule.empty())
        return exhausted();
    const smvk::Shader vs{
        .module = m_matBallVsModule, .entryPoint = "mainVS", .stage = smvk::ShaderStage::Vertex};
    const smvk::Shader fs{
        .module = m_matBallFsModule, .entryPoint = "mainPS", .stage = smvk::ShaderStage::Fragment};
    m_matBallProgram.shaders[0] = vs;
    m_matBallProgram.shaders[1] = fs;
    m_matBallProgram.shaderCount = 2;
    // Register last so failed allocations can be retried without leaving
    // dangling external views in the graph.
    m_matBallLogical =
        graph.AddExternalImageView(m_matBallView, smvk::Format::RGBA8_SRGB, "matBallLogical");
    if (m_matBallLogical.empty())
        return exhausted();
    m_matBallReady = true;
    return true;
}

bool ThumbnailGenerator::Record(const tour::Material& material, Primitive primitive) {
    if (!m_matBallReady)
        return false;
    MatBallPush push{};
    push.viewProj = m_matBallViewProj;
    push.eye = glm::vec4(m_matBallEye, 1.0f);
    push.material = material.values;

    // The recorded pass borrows these handles from the generator.
    const smvk::BufferHandle skyVB = m_matBallSkyVB;
    const bool cube = primitive != Primitive::Sphere;
    const smvk::BufferHandle sphereVB =
        cube ? smvk::BufferHandle(m_matBallCubeVB) : smvk::BufferHandle(m_matBallSphereVB);
    const smvk::BufferHandle sphereIB =
        cube ? smvk::BufferHandle(m_matBallCubeIB) : smvk::BufferHandle(m_matBallSphereIB);
    const uint32_t sphereIdx = cube ? m_matBallCubeIdx : m_matBallSphereIdx;
    auto& rg = *m_rendergraph;
    auto& matBallPass = rg.AddPass("MatBall")
                            .SetExtent(smvk::Extent2D{Size, Size})
                            .SetColor({m_matBallLogical},
                                      smvk::AttachmentLoadOp::Clear,
                                      smvk::AttachmentStoreOp::Store,
                                      smvk::ClearColor(0.03f, 0.03f, 0.05f, 1.0f));
    MatBallFrame& frame = rg.PassFrameData<MatBallFrame>(matBallPass);
    frame.program = &m_matBallProgram;
    frame.push = push;
    frame.skyVB = skyVB;
    frame.sphereVB = sphereVB;
    frame.sphereIB = sphereIB;
    frame.firstIndex = primitive == Primitive::Plane ? m_matBallCubeIdx : 0;
    frame.sphereIdx = primitive == Primitive::Plane ? 6 : sphereIdx;
    matBallPass.SetRecordFn(&RecordMatBall);
    m_recorded = true;

    smvk::ImageSyncRequest read{};
    read.layout = smvk::ImageLayout::ShaderReadOnlyOptimal;
    read.barrierMasks.stageMask = smvk::PipelineStageBit_Fragment;
    read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
    rg.AddComputePass("MaterialPreviewRelease")
        .AddImageHint(m_matBallLogical, read)
        .SetRecordFn(&smvk::RecordNoop);
    return true;
}

bool ThumbnailGenerator::Readback(std::vector<uint8_t>& pixels) const {
    pixels.clear();
    if (!m_recorded)
        return false;
    pixels.resize(Size * Size * 4);
    if (!m_context->DownloadDataFromImage(m_matBallImage,
                                          smvk::ImageLayout::ShaderReadOnlyOptimal,
                                          pixels.data(),
                                          pixels.size())) {
        pixels.clear();
        return false;
    }
    return true;
}

} // namespace app
