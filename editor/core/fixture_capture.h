// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Asset/tour.h>
#include <Engine/GI/light_cookie_bake.h>
#include <Engine/Rendergraph/renderer.h>
#include <Engine/Rendergraph/rendergraph.h>

namespace editor {
struct CookieDraw {
    mutable smvk::ShaderProgram program;
    smvk::BufferHandle vertices, indices;
    uint32_t count;
    struct Push {
        float invTanOuter, nearPlane;
    } push;
};
static_assert(sizeof(CookieDraw::Push) == 8);

// RenderGraph::Execute only records. Keep every resource alive until the
// swapchain has submitted the frame and the synchronous readback completes.
struct FixtureCapture {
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

} // namespace editor
