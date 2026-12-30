// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Rendergraph/ddgi.h>
#include <Engine/Rendergraph/ddgi_bake_pages.h>

namespace smvk::ddgi {

// A renderer-owned, fixed-world page baker. The host owns the page Volume,
// its GPU lifetime, scene inputs, graph execution and fence completion.
// A page never scrolls. One call records exactly one full probe iteration.
// Reuse the DDGI kernels rather than introduce a second transport shader.
inline bool AddBakePageIteration(Volume& page,
                                 RenderGraph& rg,
                                 const BakePageQueue::Job& job,
                                 uint64_t frameAddress,
                                 uint64_t rayMaterials,
                                 uint64_t positions,
                                 uint64_t indices) {
    if (!page.ready || job.iteration == UINT32_MAX)
        return false;
    if (page.backend == TraceBackend::HardwareRT && (!rayMaterials || !positions || !indices))
        return false;
    // The page owner supplies a stationary grid origin. The trace uses
    // grid.origin minus scroll delta as its previous origin.
    for (unsigned a = 0; a < 3; ++a)
        page.scroll[a] = page.scrollPrev[a] = 0;
    page.grid.traceAll = 1;
    // Cumulative average: first valid iteration initializes the history.
    // Keep a small nonzero update weight after many iterations.
    page.grid.hysteresis = std::min(0.999f, float(job.iteration) / (float(job.iteration) + 1.0f));
    return page.AddPasses(rg,
                          frameAddress,
                          job.iteration & 1u,
                          job.iteration,
                          job.iteration == 0,
                          rayMaterials,
                          positions,
                          indices,
                          true);
}

} // namespace smvk::ddgi
