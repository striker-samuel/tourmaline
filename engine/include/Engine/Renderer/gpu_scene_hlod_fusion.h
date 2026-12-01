// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Non-destructive counterpart of CollapseStaticSubtrees. The caller supplies
// a verified static opaque subtree, compatible batch IDs and original bounds.
// Never mutates the source mesh, hierarchy, material or LOD family.
#include <Engine/Renderer/gpu_scene_hlod_recipe.h>
#include <Engine/Renderer/mesh.h>
#include <glm/gtc/matrix_inverse.hpp>
#include <map>
#include <span>
#include <utility>
#include <vector>

namespace tour::gpu_scene::hlod_recipe {
struct LodSource {
    uint32_t level = 0;
    const MeshData* mesh = nullptr;
};
struct Source {
    uint32_t node = 0;
    uint64_t batch = 0; // caller-resolved material + compatible raster state
    glm::mat4 rootFromMesh{1};
    Vec originalLo{}, originalHi{}; // world AABB before selecting LOD
    bool eligible = false; // false for dynamic, skin, blend, etc.
    bool protect = false;
    std::span<const LodSource> lods;
};
struct Block {
    uint64_t batch = 0;
    MeshData mesh;
};
struct Fusion {
    std::vector<Block> blocks;
    std::vector<uint32_t> replaced, omitted, independent;
};
inline const MeshData* Coarsest(std::span<const LodSource> lods) {
    const LodSource* best = nullptr;
    for (const auto& l : lods)
        if (l.mesh && !l.mesh->vertices.empty() && !l.mesh->indices.empty() &&
            (!best || l.level > best->level)) best = &l;
    return best ? best->mesh : nullptr;
}
// Append indexed triangle surfaces, respecting firstIndex/baseVertex. Keep
// UV/color seams (no positional-only welding); a meshopt full-vertex remap
// and simplification may run afterwards. Clear old lightmap charts: the
// proxy requires its own chart bake or probe lighting.
inline bool Append(MeshData& dst, const MeshData& src, const glm::mat4& m) {
    if (!src.skin.empty() || src.vertices.empty() || src.indices.empty() ||
        dst.vertices.size() > UINT32_MAX || src.vertices.size() > UINT32_MAX-dst.vertices.size())
        return false;
    const glm::mat3 linear(m);
    const float det=glm::determinant(linear);
    if (!std::isfinite(det) || std::abs(det)<1e-12f) return false;
    const auto normal=glm::transpose(glm::inverse(linear));
    const uint32_t base=uint32_t(dst.vertices.size());
    const auto finite=[](const glm::vec3& v) {
        return std::isfinite(v.x)&&std::isfinite(v.y)&&std::isfinite(v.z);
    };
    for (auto v:src.vertices) {
        v.pos=glm::vec3(m*glm::vec4(v.pos,1));
        const auto n=normal*v.normal;
        if (!finite(v.pos)||!finite(n)||glm::length(n)<1e-12f) return false;
        v.normal=glm::normalize(n);
        auto t=linear*glm::vec3(v.tangent);
        t-=v.normal*glm::dot(t,v.normal);
        if (!finite(t)||glm::length(t)<1e-12f||!std::isfinite(v.tangent.w)) return false;
        v.tangent=glm::vec4(glm::normalize(t),v.tangent.w*(det<0?-1.0f:1.0f));
        v.chartId=UINT32_MAX;
        v.texCoord2=glm::vec2(0);
        if (dst.vertices.empty()) dst.aabbMin=dst.aabbMax=v.pos;
        else { dst.aabbMin=glm::min(dst.aabbMin,v.pos); dst.aabbMax=glm::max(dst.aabbMax,v.pos); }
        dst.vertices.push_back(v);
    }
    const auto appendRange=[&](uint32_t first,uint32_t count,int32_t offset) {
        if (first>src.indices.size()||count>src.indices.size()-first||count%3 ||
            dst.indices.size()>UINT32_MAX||count>UINT32_MAX-dst.indices.size()) return false;
        for (size_t i=first;i<size_t(first)+count;i+=3) {
            uint32_t tri[3]{};
            for (unsigned j=0;j<3;++j) {
                const int64_t idx=int64_t(src.indices[i+j])+offset;
                if (idx<0||uint64_t(idx)>=src.vertices.size()) return false;
                tri[j]=base+uint32_t(idx);
            }
            if (det<0) std::swap(tri[1],tri[2]);
            dst.indices.insert(dst.indices.end(),tri,tri+3);
        }
        return true;
    };
    if (src.surfaces.empty()) {
        if (src.indices.size()>UINT32_MAX ||
            !appendRange(0,uint32_t(src.indices.size()),0)) return false;
    } else for (const auto& s:src.surfaces)
        if (!appendRange(s.firstIndex,s.indexCount,s.baseVertex)) return false;
    return true;
}
// All-or-nothing publication: an invalid eligible input cannot silently
// disappear from a substitute. Explicitly independent objects remain live
// at all distances. Empty/all-omitted results do not grant ownership.
inline bool Fuse(const Recipe& r,std::span<const Source> input,Fusion& out) {
    out={};
    if (!r.enabled||!Valid(r)) return false;
    std::vector<const Source*> sorted;
    for (const auto& s:input) sorted.push_back(&s);
    std::sort(sorted.begin(),sorted.end(),[](auto* a,auto* b){return a->node<b->node;});
    Fusion result;
    std::map<std::pair<uint64_t,uint32_t>,MeshData> groups;
    for (size_t i=0;i<sorted.size();++i) {
        const auto& s=*sorted[i];
        if (i&&sorted[i-1]->node==s.node) return false;
        if (!s.eligible) {result.independent.push_back(s.node);continue;}
        if (!ValidBox(s.originalLo,s.originalHi)) return false;
        if (Omit(r,s.originalLo,s.originalHi,s.protect)) {
            result.omitted.push_back(s.node);continue;
        }
        const auto* mesh=Coarsest(s.lods);
        if (!mesh||!Append(groups[{s.batch,r.fuseSurfaces?0u:s.node}],*mesh,s.rootFromMesh))
            return false;
        result.replaced.push_back(s.node);
    }
    for (auto& [key,mesh]:groups) {
        if (mesh.indices.empty()) return false;
        mesh.surfaces.push_back({0,uint32_t(mesh.indices.size()),0});
        result.blocks.push_back({key.first,std::move(mesh)});
    }
    if (result.blocks.empty()) return false;
    out=std::move(result);
    return true;
}
} // namespace tour::gpu_scene::hlod_recipe
