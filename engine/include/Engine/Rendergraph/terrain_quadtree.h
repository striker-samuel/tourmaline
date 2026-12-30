// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

namespace tour::terrain_lod {

// A root covers one authored G-block. Each refinement halves the sample
// spacing. The same 16x16 index buffer covers every node without skirts.
inline constexpr unsigned Quads = 16, Depth = 3, Cells = 1u << Depth;
inline constexpr unsigned Side = Quads * Cells + 1;
inline constexpr unsigned PageCount = 64;

// Address the same leaf the terrain draws at an instance pivot. Coarse
// roots need one word. Only resident pages need an 8x8 second level.
struct SurfaceLookup {
    static constexpr uint32_t Missing = UINT32_MAX;
    static constexpr uint32_t Branch = 1u << 31;
    static constexpr size_t Capacity(size_t roots) {
        return roots + PageCount * Cells * Cells;
    }
    std::vector<uint32_t> entries;

    void Reset(size_t roots) {
        entries.assign(roots, Missing);
    }
    void Set(unsigned block, unsigned x, unsigned z, unsigned span, uint32_t patch) {
        if (span == Cells) {
            entries[block] = patch;
            return;
        }
        if (entries[block] == Missing) {
            entries[block] = Branch | uint32_t(entries.size());
            entries.resize(entries.size() + Cells * Cells, Missing);
        }
        const unsigned base = entries[block] & ~Branch;
        for (unsigned j = z; j < z + span; ++j)
            std::fill_n(entries.begin() + base + j * Cells + x, span, patch);
    }
};
inline constexpr unsigned PatchIndices = 6 * Quads * Quads;
// A vertex sits between four source texels. All eight neighbouring
// tiles can share a filtered edge or corner with the edited tile.
inline void MarkMaskEdit(std::span<uint64_t> revisions,
                         uint32_t width,
                         uint32_t tile,
                         uint64_t serial) {
    if (!width || tile >= revisions.size())
        return;
    const auto x = tile % width, z = tile / width;
    for (auto j = z ? z - 1 : z; j <= z + 1; ++j)
        for (auto i = x ? x - 1 : x; i < width && i <= x + 1; ++i) {
            const size_t id = size_t(j) * width + i;
            if (id < revisions.size())
                revisions[id] = serial;
        }
}

// One extra 16x16 grid per cell, only within a fraction of a leaf width.
// Diameter < one leaf bounds the extra draws to four leaves per camera.
// Keep the bit packing in sync with terrain_grid.hlsli.
// Only parent records are uploaded. The indirect compute pass and direct
// draws both replace each selected parent by 256 consecutive instance IDs.
// Bit 30 distinguishes these from ordinary patch indices (including roots).
struct Refinements {
    static constexpr uint32_t Children = Quads * Quads;
    static constexpr uint32_t Tag = 1u << 30;
    std::array<uint32_t, 4> parents{UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
    uint32_t count = 0;
    struct Cell {
        int x, z;
    };
    std::array<Cell, 4> cells{};

    bool Add(uint32_t parent, int x, int z) {
        if (count == parents.size())
            return false;
        cells[count] = {x, z};
        parents[count++] = parent;
        return true;
    }
    // A refined leaf has 16 segments in place of each ordinary edge.
    // Only keep them where the adjacent leaf is also drawn refined.
    // Global leaf coordinates make the join independent of page residency.
    unsigned Boundary(unsigned i) const {
        unsigned mask = 15u;
        for (unsigned j = 0; j < count; ++j) {
            const int dx = cells[j].x - cells[i].x;
            const int dz = cells[j].z - cells[i].z;
            if (dz == 0 && dx == -1)
                mask &= ~1u;
            if (dz == 0 && dx == 1)
                mask &= ~2u;
            if (dx == 0 && dz == -1)
                mask &= ~4u;
            if (dx == 0 && dz == 1)
                mask &= ~8u;
        }
        return mask;
    }
    uint32_t Instances(uint32_t patches) const {
        return patches + count * (Children - 1);
    }
    template <class Draw> void DrawRanges(uint32_t patches, Draw draw) const {
        uint32_t start = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t parent = parents[i];
            if (start < parent)
                draw(start, parent - start);
            draw(Tag | (parent << 8), Children);
            start = parent + 1;
        }
        if (start < patches)
            draw(start, patches - start);
    }
};
inline constexpr unsigned Refined = 1u << 28;
// Paint comes from the coarse root while height uses the resident atlas.
// An ordinary 17-wide leaf may have a nonzero step too.
inline constexpr unsigned RootPaint = 1u << 29;
inline constexpr float ReliefBound = 0.14f;
constexpr float RefinementRadius(float leafWidth, float requested = 42.f) {
    return std::clamp(requested, 0.f, leafWidth * 0.4f);
}
// Normalize geometric error to the tree's four-pixel split threshold.
// Keep the displacement support rings and cold-page bridge independent.
inline constexpr float SplitPixels = 4.f;
constexpr float BudgetedError(float pixels, float budget) {
    return pixels * (SplitPixels / std::clamp(budget, .5f, 16.f));
}
// A finest leaf touching the camera radius needs a ring of neighbours
// at span <= 2, which in turn needs span <= 4. Reserve these rings in XZ
// before balancing. An adjacent steep slope may be far away in Y.
inline float RefinementPixels(float unit,
                              unsigned span,
                              float radius,
                              float distance,
                              float horizontal) {
    if (radius <= 0.f)
        return 0.f;
    if (span == 2)
        return (8.f * radius + 1.f) / std::max(0.1f, distance);
    const float ring = span == 4 ? unit : 3.f * unit;
    return 8.f * (radius + ring) / std::max(0.1f, horizontal);
}
// A coarse neighbour can force the entire adjacent quadrant back to
// span four. Include the enclosing half block plus room for a span-two
// transition around the camera's detail radius, even on steep slopes.
constexpr float AtlasPatchReach(float unit, float radius) {
    return unit * (Cells / 2 + 2) + radius;
}
inline float AtlasPatchPixels(float unit, unsigned span, float horizontal) {
    return 8.f * span * unit / std::max(horizontal, 1.f);
}
static_assert(Quads == 16);
struct Sample {
    float height;
    uint32_t mask;
};
static_assert(sizeof(Sample) == 8);

struct Node {
    float lo = 0, hi = 0, error = 0;
};
constexpr unsigned Index(unsigned x, unsigned z, unsigned span) {
    unsigned width = Cells / span;
    return (width * width - 1) / 3 + (z / span) * width + x / span;
}
using Metrics = std::array<Node, Index(Cells - 1, Cells - 1, 1) + 1>;

// Half-open sample bounds. Shared endpoints belong to both adjacent
// nodes. A coverage edit crossing the clip threshold affects refinement
// even when neither height nor material changed.
struct ChangedSamples {
    unsigned x0 = Side, z0 = Side, x1 = 0, z1 = 0;
    bool empty() const {
        return x0 >= x1 || z0 >= z1;
    }
    void include(unsigned x, unsigned z) {
        x0 = std::min(x0, x);
        z0 = std::min(z0, z);
        x1 = std::max(x1, x + 1);
        z1 = std::max(z1, z + 1);
    }
    void update(Sample& old, Sample sample, unsigned x, unsigned z) {
        if (old.height != sample.height || ((old.mask ^ sample.mask) & 0x80000000u))
            include(x, z);
        old = sample;
    }
};

// Compare against the actual triangle diagonal of BuildBlockIndices.
// Measuring only an immediate child would miss peaks at finer resolutions.
inline void Remeasure(Metrics& result,
                      std::span<const Sample, Side * Side> samples,
                      ChangedSamples dirty) {
    if (dirty.empty())
        return;
    for (unsigned span = Cells; span; span /= 2)
        for (unsigned z = 0; z < Cells; z += span)
            for (unsigned x = 0; x < Cells; x += span) {
                if (x * Quads >= dirty.x1 || z * Quads >= dirty.z1 ||
                    (x + span) * Quads < dirty.x0 || (z + span) * Quads < dirty.z0)
                    continue;
                auto& node = result[Index(x, z, span)];
                node.error = 0;
                const auto* base = samples.data() + (z * Side + x) * Quads;
                node.lo = node.hi = base->height;
                for (unsigned j = 0; j <= Quads * span; ++j)
                    for (unsigned i = 0; i <= Quads * span; ++i) {
                        const auto& sample = base[j * Side + i];
                        node.lo = std::min(node.lo, sample.height);
                        node.hi = std::max(node.hi, sample.height);
                        if (span == 1)
                            continue;
                        const unsigned u = std::min(i / span, Quads - 1) * span;
                        const unsigned v = std::min(j / span, Quads - 1) * span;
                        const float fx = float(i - u) / span, fz = float(j - v) / span;
                        const auto* p = base + v * Side + u;
                        const float a = p->height, b = p[span].height, c = p[Side * span].height,
                                    d = p[(Side + 1) * span].height;
                        const float h = fx + fz <= 1 ? a + (b - a) * fx + (c - a) * fz
                                                     : d + (c - d) * (1 - fx) + (b - d) * (1 - fz);
                        node.error = std::max(node.error, std::abs(sample.height - h));
                        // Keep authored holes eligible for refinement on flat ground.
                        if (((sample.mask ^ p->mask) & 0x80000000u) != 0)
                            node.error = std::max(node.error, 1.0f);
                    }
            }
}
inline Metrics Measure(std::span<const Sample, Side * Side> samples) {
    Metrics result{};
    Remeasure(result, samples, {0, 0, Side, Side});
    return result;
}

struct Tree {
    uint32_t block = 0;
    std::array<uint8_t, Cells * Cells> sizes{};
    std::array<float, Metrics{}.size()> morph{};

    void Leaf(unsigned x, unsigned z, unsigned span, float blend = 0) {
        for (unsigned j = z; j < z + span; ++j)
            std::fill_n(sizes.begin() + j * Cells + x, span, uint8_t(span));
        morph[Index(x, z, span)] = blend;
    }

    // projected() returns the error of this node in output pixels.
    template <class Project>
    void Select(Project&& projected,
                unsigned x = 0,
                unsigned z = 0,
                unsigned span = Cells,
                float blend = 0) {
        const float px = span == 1 ? 0.0f : projected(x, z, span);
        constexpr float threshold = SplitPixels;
        if (px <= threshold) {
            Leaf(x, z, span, blend);
            return;
        }
        const float parentMix = std::clamp(2.0f - px / threshold, 0.0f, 1.0f);
        const unsigned half = span / 2;
        for (unsigned i = 0; i < 4; ++i)
            Select(projected, x + (i % 2) * half, z + (i / 2) * half, half, parentMix);
    }
    template <class Visit> void Leaves(Visit&& visit) const {
        for (unsigned z = 0; z < Cells; ++z)
            for (unsigned x = 0; x < Cells;) {
                unsigned span = sizes[z * Cells + x];
                if (z % span == 0)
                    visit(x, z, span);
                x += span;
            }
    }
};

// A visible nonresident neighbour is a coarse root. Coarsening aligned
// siblings only ever removes splits, so balancing cannot cycle or request
// a missing page. Check all edge cells, including across root boundaries.
struct Forest {
    // A frustum-culled root emits no edge. Treating it as a drawn coarse
    // neighbour can collapse a whole quadrant next to the camera.
    static constexpr int Culled = -2;
    uint32_t width;
    std::span<Tree> trees;
    std::span<const int> lookup;
    unsigned At(const Tree& tree, int x, int z) const {
        const int wx = int(tree.block % width) * int(Cells) + x;
        const int wz = int(tree.block / width) * int(Cells) + z;
        if (wx < 0 || wz < 0 || wx >= int(width * Cells) || wz >= int(width * Cells))
            return 0;
        const int i = lookup[(wz / Cells) * width + wx / Cells];
        if (i == Culled)
            return 0;
        return i < 0 ? Cells : trees[i].sizes[(wz % Cells) * Cells + wx % Cells];
    }
    unsigned Edges(const Tree& t, int x, int z, int span) const {
        const unsigned s = unsigned(span);
        return (At(t, x - 1, z) > s ? 1u : 0u) | (At(t, x + span, z) > s ? 2u : 0u) |
               (At(t, x, z - 1) > s ? 4u : 0u) | (At(t, x, z + span) > s ? 8u : 0u);
    }
    void Balance() {
        bool changed;
        do {
            changed = false;
            for (auto& tree : trees)
                for (int z = 0; z < int(Cells); ++z)
                    for (int x = 0; x < int(Cells); ++x) {
                        unsigned s = tree.sizes[z * Cells + x];
                        if (s >= Cells / 2)
                            continue;
                        unsigned adjacent = std::max({At(tree, x - 1, z),
                                                      At(tree, x + 1, z),
                                                      At(tree, x, z - 1),
                                                      At(tree, x, z + 1)});
                        if (adjacent > 2 * s) {
                            s *= 2;
                            tree.Leaf((x / s) * s, (z / s) * s, s);
                            changed = true;
                        }
                    }
        } while (changed);
    }
};
} // namespace tour::terrain_lod
