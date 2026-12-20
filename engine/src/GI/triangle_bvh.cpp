// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "tiny_bvh_kernel.h"
#include <limits>
#include <stdexcept>
#include <utility>
#if defined(TOUR_BVH_X86) && defined(_MSC_VER)
#include <intrin.h>
#endif

namespace tour {
namespace {
detail::BuildTriangles* SelectBuilder() {
#ifdef TOUR_BVH_X86
#if defined(_MSC_VER)
    int regs[4]{};
    __cpuid(regs, 0);
    if (regs[0] >= 7) {
        __cpuid(regs, 1);
        constexpr int mask = (1 << 12) | (1 << 27) | (1 << 28); // FMA, OSXSAVE, AVX
        if ((regs[2] & mask) == mask && (_xgetbv(0) & 6) == 6) {
            __cpuidex(regs, 7, 0);
            if (regs[1] & (1 << 5))
                return &detail::BuildAvx2;
        }
    }
#else
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma"))
        return &detail::BuildAvx2;
#endif
#endif
    return &detail::BuildPortable;
}
} // namespace

TriangleBvh::TriangleBvh() = default;
TriangleBvh::~TriangleBvh() = default;
TriangleBvh::TriangleBvh(TriangleBvh&& other) noexcept
    : tree_(std::move(other.tree_)), triCount_(std::exchange(other.triCount_, 0)) {}
TriangleBvh& TriangleBvh::operator=(TriangleBvh&& other) noexcept {
    if (this != &other) {
        tree_ = std::move(other.tree_);
        triCount_ = std::exchange(other.triCount_, 0);
    }
    return *this;
}

void TriangleBvh::Build(std::span<const glm::vec3> positions, std::span<const uint32_t> indices) {
    if (indices.size() < 3) {
        tree_.reset();
        triCount_ = 0;
        return;
    }
    if (positions.size() > UINT32_MAX || indices.size() > UINT32_MAX)
        throw std::length_error("Triangle BVH exceeds 32-bit index range");
    const auto count = uint32_t(indices.size() / 3);
    static const auto build = SelectBuilder();
    tree_ = build(positions, indices.first(size_t(count) * 3));
    triCount_ = count;
}
void TriangleBvh::TriangleVertices(uint32_t k, glm::vec3& a, glm::vec3& b, glm::vec3& c) const {
    tree_->TriangleVertices(k, a, b, c);
}
bool TriangleBvh::Raycast(const glm::vec3& origin,
                          const glm::vec3& dir,
                          float limit,
                          Hit& out) const {
    return tree_ && tree_->Raycast(origin, dir, limit, out);
}
bool TriangleBvh::AnyHit(const glm::vec3& origin, const glm::vec3& dir, float limit) const {
    return tree_ && tree_->AnyHit(origin, dir, limit);
}
float TriangleBvh::ClosestDistance(const glm::vec3& p, glm::vec3* closest) const {
    return tree_ ? tree_->ClosestDistance(p, closest) : std::numeric_limits<float>::infinity();
}
} // namespace tour
