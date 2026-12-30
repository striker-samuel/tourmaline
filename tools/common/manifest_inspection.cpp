// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "manifest_inspection.h"
#include <Engine/App/world_page.h>
#include <Engine/Asset/cluster_serializer.h>
#include <Engine/Asset/pak.h>
#include <Engine/Camera/physical_camera.h>
#include <Engine/Renderer/mesh.h>
#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <ostream>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace tool {
// Little-endian cursor over a MeshBlob payload for manifest printing. Mesh
// blob layout is defined by cluster_serializer.cpp (see the MeshBlob block):
//   str uri | u32 vertCount | u32 indexCount | u32 surfCount | surfaces |
//   vec3 aabbMin | vec3 aabbMax | f32 sphere | u32 topology |
//   LodInfo{groupId,lodIndex,candidateCount,f32 simplifyError,
//           f32 screenThreshold,triCount,f32 acmr,shadowOnly} | lightmap | streams
namespace {
struct DumpCursor {
    std::span<const uint8_t> img;
    size_t off = 0;
    bool ok = true;
    uint32_t u32() {
        uint32_t v = 0;
        if (off + 4 > img.size())
            ok = false;
        else {
            memcpy(&v, img.data() + off, 4);
            off += 4;
        }
        return v;
    }
    int32_t i32() {
        return static_cast<int32_t>(u32());
    }
    uint64_t u64() {
        uint64_t v = 0;
        if (off + 8 > img.size())
            ok = false;
        else {
            memcpy(&v, img.data() + off, 8);
            off += 8;
        }
        return v;
    }
    float f32() {
        float v = 0.0f;
        if (off + 4 > img.size())
            ok = false;
        else {
            memcpy(&v, img.data() + off, 4);
            off += 4;
        }
        return v;
    }
    std::string str() {
        const uint32_t n = u32();
        if (!ok || off + n > img.size()) {
            ok = false;
            return {};
        }
        std::string s(reinterpret_cast<const char*>(img.data() + off), n);
        off += n;
        return s;
    }
};

} // namespace

// Prints meshes/materials/textures read back from the written pak (never
// from the in-memory ::tour::WorldPage, so the dump reflects the actual bytes).
void DumpManifestFromPak(std::ostream& out,
                         const tour::PakReader& reader,
                         NodeDetail detail,
                         std::span<const uint32_t> onlyNodes) {
    out << "  manifest (pak-sourced):\n";

    // Meshes.
    for (const tour::PakTocEntry* e : reader.BlobsOfKind(tour::PakAssetKind::Mesh)) {
        DumpCursor c{reader.Payload(*e), 0};
        const std::string uri = c.str();
        const uint32_t vc = c.u32();
        const uint32_t ic = c.u32();
        const uint32_t sc = c.u32();
        // Same sanity bounds as the runtime reader (DeserializeCluster):
        // a stale (pre-lightmap-transform) or corrupt blob misaligns
        // every field below into vertex payload bytes. Without this the
        // uv-sweep audit walks garbage indices OOB and AVs instead of
        // reporting the blob.
        if (!c.ok || vc == 0 || vc > 16 * 1024 * 1024 || ic > 64 * 1024 * 1024 || sc > 4096) {
            out << "    [truncated mesh blob: " << e->path << "]\n";
            continue;
        }
        for (uint32_t s = 0; s < sc; ++s) {
            (void)c.u32();
            (void)c.u32();
            (void)c.i32();
        }
        for (int k = 0; k < 6; ++k)
            (void)c.f32(); // aabb min/max
        (void)c.f32();     // sphere
        (void)c.u32();     // topology
        const uint32_t groupId = c.u32();
        const uint32_t lodIndex = c.u32();
        const uint32_t candidates = c.u32();
        const float simplifyError = c.f32();
        (void)c.f32(); // screenThreshold
        const uint32_t tris = c.u32();
        const float acmr = c.f32();
        const bool shadowOnly = c.u32() != 0;
        const uint32_t lmChunk = c.u32();
        const uint32_t lmXforms = c.u32();
        std::vector<float> lmXf;
        if (c.ok && lmXforms <= 1024 * 1024 && c.off + (size_t)lmXforms * 16 <= c.img.size()) {
            lmXf.resize((size_t)lmXforms * 4);
            if (lmXforms)
                memcpy(lmXf.data(), c.img.data() + c.off, (size_t)lmXforms * 16);
            c.off += (size_t)lmXforms * 16;
        } else {
            // Stale (pre-lightmap-transform) or corrupt blob: the count
            // field is vertex payload, not a count. Mark truncated so the
            // audit below is skipped instead of reading OOB (AV).
            c.ok = false;
        }
        if (!c.ok) {
            out << "    [truncated mesh blob: " << e->path << "]\n";
            continue;
        }
        // ---- stream layout (packed-SoA; see cluster_serializer.cpp) ----
        // Mesh blobs (marker 2): [u32 layout marker | u64 posOff |
        // u64 shadeOff | u64 lmOff | u64 idxOff |
        // ::tour::PackedVertexPosition[] | ::tour::PackedVertexShading[16B] |
        // ::tour::PackedVertexLightmap[8B, optional] | u32[]]. Chart data rides
        // the SEPARATE lightmap stream (lmOff = 0 = none); positions
        // are float3 at pos, stride 12.
        size_t posBase = 0, lmBase = 0, idxBase = 0;
        {
            const uint32_t layout = c.u32();
            const uint64_t posOff = c.u64();
            const uint64_t shadeOff = c.u64();
            const uint64_t lmOff = c.u64();
            const uint64_t idxOff = c.u64();
            const auto fits = [&](uint64_t off, size_t size) {
                return off <= c.img.size() && size <= c.img.size() - off;
            };
            if (!c.ok || layout != 2u ||
                !fits(posOff, size_t(vc) * sizeof(tour::PackedVertexPosition)) ||
                !fits(shadeOff, size_t(vc) * sizeof(tour::PackedVertexShading)) ||
                (lmOff && !fits(lmOff, size_t(vc) * sizeof(tour::PackedVertexLightmap))) ||
                !fits(idxOff, size_t(ic) * sizeof(uint32_t))) {
                out << "    [truncated mesh blob: " << e->path << "]\n";
                continue;
            }
            posBase = (size_t)posOff;
            lmBase = (size_t)lmOff;
            idxBase = (size_t)idxOff;
        }
        // The density and UV audits dereference the classic indices directly.
        for (size_t i = 0; i < ic; ++i) {
            uint32_t index;
            memcpy(&index, c.img.data() + idxBase + i * sizeof(index), sizeof(index));
            if (index >= vc) {
                c.ok = false;
                break;
            }
        }
        if (!c.ok) {
            out << "    [invalid mesh index: " << e->path << "]\n";
            continue;
        }
        // chart-local uv + chart id probe (the optional lightmap
        // stream; lmBase 0 = the blob carries no chart data).
        auto chartAt = [&](size_t v) -> std::tuple<float, float, uint32_t> {
            if (lmBase == 0)
                return {0.0f, 0.0f, 0xFFFFFFFFu};
            const uint8_t* p = c.img.data() + lmBase + v * sizeof(tour::PackedVertexLightmap);
            uint32_t cuv = 0, cid = 0;
            memcpy(&cuv, p + 0, 4);
            memcpy(&cid, p + 4, 4);
            return {float(cuv & 0xFFFFu) / 65535.0f, float(cuv >> 16) / 65535.0f, cid};
        };
        // Vertex-attribute probe shared by the classic-index walk and
        // the meshlet walk below: EVERY attribute must come from the
        // SAME final vertex (the meshlet audit's whole point).
        auto atlasAt = [&](size_t v) -> std::pair<float, float> {
            const auto [cu, cv, cid] = chartAt(v);
            if (cid != 0xFFFFFFFFu && (size_t)cid < lmXf.size() / 4) {
                const float* xf = lmXf.data() + (size_t)cid * 4;
                return {cu * xf[0] + xf[2], cv * xf[1] + xf[3]};
            }
            return {cu, cv};
        };
        // ---- atlas-uv sweep audit (lightmap seam detector) ----
        // Atlas uvs resolve on the fly as chartUv * xform.scale +
        // xform.offset (same math as the VS unpack). A triangle spanning
        // distant atlas regions flags a stamping bug; within one chart
        // rect a triangle spans at most 256/atlasW + 256/atlasH (charts
        // are capped at 256x256 texels; tall/short atlases make that
        // aspect-dependent, e.g. 2047x871 -> 0.42), so 0.45 flags only
        // genuine cross-rect sweeps.
        float maxUv2Span = 0.0f;
        uint32_t bigUv2Tris = 0;
        // Vertex ids can exceed 16 bits. Keep all three instead of packing
        // overlapping bit fields into a single integer.
        using Triangle = std::array<uint32_t, 3>;
        struct TriangleHash {
            size_t operator()(const Triangle& tri) const {
                return (size_t(tri[0]) * 73856093u) ^ (size_t(tri[1]) * 19349663u) ^
                       (size_t(tri[2]) * 83492791u);
            }
        };
        auto triKey = [](uint32_t a, uint32_t b, uint32_t d) {
            Triangle key{a, b, d};
            std::sort(key.begin(), key.end());
            return key;
        };
        std::unordered_set<Triangle, TriangleHash> classicTris;
        // ---- chart-id slice audit (stale-id detector) ----
        // The runtime resolves xforms[chartOffset + chartId] with NO
        // bounds check (gfxfilter.hlsli): a vertex whose chartId is
        // neither 0xFFFFFFFF nor inside its own mesh's xform slice
        // samples another mesh's transform (or OOB garbage) — isolated
        // triangles in wrong rects + black regions, positions perfect.
        // The atlasAt probe above bounds-checks and silently falls
        // back, so this fault is invisible to the sweep/density
        // audits: count it explicitly. chartidmax = max non-FFFFFFFF
        // chartId over ALL vertices; oobslice = triangle corners with
        // a stamped-looking id past the mesh's own xform count.
        uint32_t chartIdMax = 0;
        bool haveChartId = false;
        uint32_t oobSlice = 0;
        for (uint32_t v = 0; v < vc; ++v) {
            const auto [cu0, cv0, cid] = chartAt(v);
            (void)cu0;
            (void)cv0;
            if (cid != 0xFFFFFFFFu) {
                haveChartId = true;
                chartIdMax = std::max(chartIdMax, cid);
            }
        }
        if (lmChunk != 0xFFFFFFFFu) {
            for (uint32_t t = 0; t * 3 + 3 <= ic; ++t) {
                uint32_t ix[3] = {};
                memcpy(ix, c.img.data() + idxBase + (size_t)t * 12, 12);
                for (int k = 0; k < 3; ++k) {
                    if (ix[k] >= vc)
                        continue;
                    const auto [cu1, cv1, cid] = chartAt(ix[k]);
                    (void)cu1;
                    (void)cv1;
                    if (cid != 0xFFFFFFFFu && (size_t)cid >= lmXf.size() / 4)
                        ++oobSlice;
                }
            }
        }
        // ---- texel-distance uniformity audit ----
        // Per triangle: atlas-uv area / world area (geometric-mean
        // scale, dimensionless per meter^2). Uniform charting gives one
        // scale for every triangle of the scene; sparse charts whose
        // footprint-shrink compresses distant geometry into a few
        // texels, and clamped seam corners, show up as outliers. Each
        // outlier triangle is attributed to its chart + whether any
        // corner sits on the chart-local [0,1] clamp boundary (the
        // shrink-rebuild clamp) so the mechanism reads directly:
        // clamped outliers = footprint compression, non-clamped = a
        // genuinely different-density chart (sliver inner region).
        struct DensTri {
            uint32_t chart;
            float scale;
            bool clamped;
        };
        std::vector<DensTri> densTris;
        uint32_t densDegenerateUv = 0, densClampVerts = 0;
        std::unordered_map<uint32_t, uint32_t> chartOut, chartDeg;
        if (lmChunk != 0xFFFFFFFFu) {
            auto posAt = [&](size_t v) {
                float p[3];
                memcpy(p, c.img.data() + posBase + v * sizeof(tour::PackedVertexPosition), 12);
                return glm::vec3(p[0], p[1], p[2]);
            };
            for (uint32_t t = 0; t * 3 + 3 <= ic; ++t) {
                uint32_t ix[3] = {};
                memcpy(ix, c.img.data() + idxBase + (size_t)t * 12, 12);
                const glm::vec3 p0 = posAt(ix[0]);
                const glm::vec3 p1 = posAt(ix[1]);
                const glm::vec3 p2 = posAt(ix[2]);
                const float worldA = 0.5f * glm::length(glm::cross(p1 - p0, p2 - p0));
                uint32_t chart = 0xFFFFFFFFu;
                bool clamped = false;
                for (int k = 0; k < 3; ++k) {
                    const auto [cu, cv, cid] = chartAt(ix[k]);
                    if (cid != 0xFFFFFFFFu && chart == 0xFFFFFFFFu)
                        chart = cid;
                    if (cu <= 1e-4f || cu >= 1.0f - 1e-4f || cv <= 1e-4f || cv >= 1.0f - 1e-4f) {
                        clamped = true;
                        ++densClampVerts;
                    }
                }
                const auto a0 = atlasAt(ix[0]);
                const auto a1 = atlasAt(ix[1]);
                const auto a2 = atlasAt(ix[2]);
                const float uvA = 0.5f * std::abs((a1.first - a0.first) * (a2.second - a0.second) -
                                                  (a2.first - a0.first) * (a1.second - a0.second));
                if (worldA < 1e-12f)
                    continue;
                if (uvA <= 0.0f) {
                    ++densDegenerateUv; // fully-clamped triangle:
                    // zero atlas area on real
                    // geometry
                    if (chart != 0xFFFFFFFFu)
                        ++chartDeg[chart];
                    continue;
                }
                densTris.push_back({chart, std::sqrt(uvA / worldA), clamped});
            }
        }
        float densMed = 0.0f, densP90 = 0.0f, densMax = 0.0f;
        uint32_t densOut = 0, densOutClamped = 0;
        uint32_t worstChart = 0xFFFFFFFFu, worstChartOut = 0;
        if (!densTris.empty()) {
            std::vector<float> densScales;
            densScales.reserve(densTris.size());
            for (const DensTri& d : densTris)
                densScales.push_back(d.scale);
            std::sort(densScales.begin(), densScales.end());
            densMed = densScales[densScales.size() / 2];
            densP90 = densScales[(densScales.size() * 9) / 10];
            densMax = densScales.back();
            std::unordered_map<uint32_t, uint32_t> chartOutAll;
            for (const DensTri& d : densTris) {
                if (d.scale > densMed * 8.0f || d.scale < densMed / 8.0f) {
                    ++densOut;
                    if (d.clamped)
                        ++densOutClamped;
                    if (d.chart != 0xFFFFFFFFu && ++chartOutAll[d.chart] > worstChartOut) {
                        worstChartOut = chartOutAll[d.chart];
                        worstChart = d.chart;
                    }
                }
            }
        }
        if (lmChunk != 0xFFFFFFFFu) {
            for (uint32_t t = 0; t * 3 + 3 <= ic; ++t) {
                uint32_t ix[3] = {};
                memcpy(ix, c.img.data() + idxBase + (size_t)t * 12, 12);
                const auto a = atlasAt(ix[0]);
                const auto b = atlasAt(ix[1]);
                const auto d = atlasAt(ix[2]);
                const float duv0 = std::abs(a.first - b.first) + std::abs(a.second - b.second);
                const float duv1 = std::abs(a.first - d.first) + std::abs(a.second - d.second);
                const float duv2 = std::abs(b.first - d.first) + std::abs(b.second - d.second);
                const float span = std::max({duv0, duv1, duv2});
                if (span > maxUv2Span)
                    maxUv2Span = span;
                if (span > 0.45f)
                    ++bigUv2Tris;
                classicTris.insert(triKey(ix[0], ix[1], ix[2]));
            }
        }
        // Payload skip to the meshlet trailer (recorded stream offsets).
        c.off = idxBase + (size_t)ic * 4;
        uint32_t meshlets = 0;
        if (c.off < c.img.size()) {
            if (c.off + 4 <= c.img.size())
                meshlets = c.u32();
            else
                c.ok = false;
        }
        if (!c.ok) {
            out << "    [truncated mesh blob: " << e->path << "]\n";
            continue;
        }
        // ---- meshlet-walk audit: localIndex -> window -> global ----
        // Reproduces the runtime indirection exactly (gpu_scene_static.cpp's
        // AppendMeshlet + meshlet.h's BuildMeshletIndirectCommands):
        //   local   = triangles[triangleOffset + k]
        //   global  = vertices[vertexOffset + local]
        // then EVERY attribute (uv1/chartId here) must come from that
        // same global vertex. Verifies the serialized trailer against
        // the vertex payload it ships with:
        //   mlbadlocal: meshlet-local id >= vertexCount (corrupt tri)
        //   mloob:      window id >= vertex count (STALE windows
        //               referencing a pre-seam-dup vertex layout — the
        //               "meshlets built before lightmap split" bug)
        //   mlbigtris:  atlas-uv2 sweep over the meshlet topology
        //               (>0.45 = a meshlet triangle sampling a distant
        //               atlas region)
        //   mlsetdiff:  symmetric triangle-set difference vs the
        //               classic index buffer (healthy: only degenerate
        //               classic tris dropped by the builder)
        uint32_t mlBadLocal = 0, mlOob = 0, mlBigTris = 0, mlSetDiff = 0;
        bool mlTruncated = false;
        if (meshlets > 0) {
            // Trailer layout mirrors the serializer: meshlet records
            // (4 u32 + bound vec3+f + cone vec3+vec3+f = 60 B), then
            // the u32 window, then the u8 triangle bytes.
            struct MlRec {
                uint32_t vertexOffset, vertexCount, triangleOffset, triangleCount;
            };
            constexpr size_t recordSize = 4 * sizeof(uint32_t) + 11 * sizeof(float);
            if (meshlets > (c.img.size() - c.off) / recordSize) {
                out << "    [truncated meshlet trailer: " << e->path << "]\n";
                continue;
            }
            std::vector<MlRec> recs(meshlets);
            for (uint32_t m = 0; m < meshlets && c.ok; ++m) {
                recs[m].vertexOffset = c.u32();
                recs[m].vertexCount = c.u32();
                recs[m].triangleOffset = c.u32();
                recs[m].triangleCount = c.u32();
                for (int f = 0; f < 3; ++f)
                    (void)c.f32(); // center
                (void)c.f32();     // radius
                for (int f = 0; f < 3; ++f)
                    (void)c.f32(); // apex
                for (int f = 0; f < 3; ++f)
                    (void)c.f32(); // axis
                (void)c.f32();     // cutoff
            }
            std::vector<uint32_t> window;
            std::vector<uint8_t> mlTris;
            if (c.ok) {
                const uint32_t wc = c.u32();
                if (c.ok && wc <= 64 * 1024 * 1024 && c.off + (size_t)wc * 4 <= c.img.size()) {
                    window.resize(wc);
                    if (wc)
                        memcpy(window.data(), c.img.data() + c.off, (size_t)wc * 4);
                    c.off += (size_t)wc * 4;
                } else {
                    c.ok = false;
                }
            }
            if (c.ok) {
                const uint32_t tc = c.u32();
                if (c.ok && tc <= 64 * 1024 * 1024 && c.off + tc <= c.img.size()) {
                    mlTris.resize(tc);
                    if (tc)
                        memcpy(mlTris.data(), c.img.data() + c.off, tc);
                    c.off += tc;
                } else {
                    c.ok = false;
                }
            }
            if (!c.ok) {
                mlTruncated = true;
            } else {
                std::unordered_set<Triangle, TriangleHash> mlTriSet;
                for (const MlRec& m : recs) {
                    if (m.triangleOffset > mlTris.size() ||
                        m.triangleCount > (mlTris.size() - m.triangleOffset) / 3) {
                        mlTruncated = true;
                        break;
                    }
                    for (uint32_t t = 0; t < m.triangleCount; ++t) {
                        const size_t base = (size_t)m.triangleOffset + (size_t)t * 3;
                        if (base + 3 > mlTris.size()) {
                            ++mlBadLocal;
                            continue;
                        }
                        uint32_t g[3];
                        bool bad = false;
                        for (int k = 0; k < 3; ++k) {
                            const uint32_t local = mlTris[base + k];
                            if (local >= m.vertexCount) {
                                bad = true;
                                break;
                            }
                            const size_t w = (size_t)m.vertexOffset + local;
                            if (w >= window.size()) {
                                bad = true;
                                break;
                            }
                            g[k] = window[w];
                            if (g[k] >= vc) {
                                bad = true;
                                ++mlOob; // window id past the vertex
                                // payload: stale windows
                                break;
                            }
                        }
                        if (bad) {
                            ++mlBadLocal;
                            continue;
                        }
                        if (lmChunk != 0xFFFFFFFFu) {
                            mlTriSet.insert(triKey(g[0], g[1], g[2]));
                            const auto a = atlasAt(g[0]);
                            const auto b = atlasAt(g[1]);
                            const auto d = atlasAt(g[2]);
                            const float duv0 =
                                std::abs(a.first - b.first) + std::abs(a.second - b.second);
                            const float duv1 =
                                std::abs(a.first - d.first) + std::abs(a.second - d.second);
                            const float duv2 =
                                std::abs(b.first - d.first) + std::abs(b.second - d.second);
                            if (std::max({duv0, duv1, duv2}) > 0.45f)
                                ++mlBigTris;
                        }
                    }
                }
                // Symmetric set difference: classic-tris missing from
                // the meshlet walk + meshlet tris absent classically.
                if (lmChunk != 0xFFFFFFFFu) {
                    for (const auto& key : classicTris)
                        if (mlTriSet.count(key) == 0)
                            ++mlSetDiff;
                    for (const auto& key : mlTriSet)
                        if (classicTris.count(key) == 0)
                            ++mlSetDiff;
                }
            }
        }
        if (mlTruncated) {
            out << "    [truncated meshlet trailer: " << e->path << "]\n";
            continue;
        }
        out << "    mesh " << uri << " verts=" << vc << " idx=" << ic << " lod{g=" << groupId
            << " i=" << lodIndex << " n=" << candidates << " tris=" << tris
            << " err=" << simplifyError << " acmr=" << acmr << "}"
            << (shadowOnly ? " shadowOnly=1" : "") << " meshlets=" << meshlets
            << " lmChunk=" << (lmChunk == 0xFFFFFFFFu ? -1 : int(lmChunk));
        if (lmChunk != 0xFFFFFFFFu)
            out << " charts=" << lmXforms << " uv2span=" << maxUv2Span << " bigtris=" << bigUv2Tris
                << " densmed=" << densMed << " densp90=" << densP90 << " densmax=" << densMax
                << " densout=" << densOut << " outclamp=" << densOutClamped
                << " degenuv=" << densDegenerateUv
                << " worstchart=" << (worstChart == 0xFFFFFFFFu ? -1 : int(worstChart)) << "/"
                << worstChartOut << " chartidmax=" << (haveChartId ? int(chartIdMax) : -1)
                << " oobslice=" << oobSlice;
        if (meshlets > 0)
            out << " mlbigtris=" << mlBigTris << " mlsetdiff=" << mlSetDiff
                << " mlbadlocal=" << mlBadLocal << " mloob=" << mlOob;
        out << "\n";
    }

    // Materials (blob: str uri | 128B ::tour::MaterialValues | u32 shading |
    // u32 alpha | f32 cutoff | u32 doubleSided | 5x str texUris
    // (baseColor, metallicRoughness, normal, occlusion, emissive) |
    // u32 castsShadows).
    for (const tour::PakTocEntry* e : reader.BlobsOfKind(tour::PakAssetKind::Material)) {
        DumpCursor c{reader.Payload(*e), 0};
        const std::string uri = c.str();
        if (c.off + 128 > c.img.size()) {
            out << "    mat  " << uri << " [truncated values]\n";
            continue;
        }
        // Decode the texture-slot indices baked into ::tour::MaterialValues
        // (textures ivec4 at byte 32, textures2 ivec4 at byte 48;
        // see Engine/Renderer/mesh.h) alongside the URI strings the
        // runtime remaps them through. Metallic/roughness ride params
        // (byte 64: x=cutoff, y=metallic, z=roughness).
        int32_t slots[5] = {-9, -9, -9, -9, -9};
        for (int k = 0; k < 4; ++k) {
            int32_t v = 0;
            memcpy(&v, c.img.data() + c.off + 32 + k * 4, 4);
            slots[k] = v;
        }
        {
            int32_t v = 0;
            memcpy(&v, c.img.data() + c.off + 48, 4);
            slots[4] = v;
        }
        float metal = 0.0f, rough = 0.0f;
        memcpy(&metal, c.img.data() + c.off + 68, 4);
        memcpy(&rough, c.img.data() + c.off + 72, 4);
        c.off += 128;
        const uint32_t shading = c.u32();
        const uint32_t alpha = c.u32();
        const float cutoff = c.f32();
        const uint32_t ds = c.u32();
        std::string texUris[5];
        for (int k = 0; k < 5; ++k)
            texUris[k] = c.str();
        const uint32_t cs = c.u32();
        if (!c.ok) {
            out << "    mat  " << uri << " [truncated blob]\n";
            continue;
        }
        out << "    mat  " << uri << " shading=" << shading << " alpha=" << alpha
            << " cutoff=" << cutoff << " ds=" << ds << " cast=" << cs << " metal=" << metal
            << " rough=" << rough << "\n";
        static const char* kNames[5] = {"bc", "mr", "n", "occ", "e"};
        for (int k = 0; k < 5; ++k) {
            out << "      " << kNames[k] << " slot=" << slots[k]
                << " uri=" << (texUris[k].empty() ? "<none>" : texUris[k]) << "\n";
        }
    }

    // GI registry (named bake files: kind + stem).
    for (const tour::PakTocEntry* e : reader.BlobsOfKind(tour::PakAssetKind::Gi)) {
        std::vector<tour::GiBinding> bindings;
        std::string gerr;
        if (!smvk::ParseGiRegistryBlob(reader.Payload(*e), bindings, gerr)) {
            out << "    [malformed gi registry blob: " << e->path << "]\n";
            continue;
        }
        for (const auto& b : bindings) {
            out << "    gi   " << (b.kind == tour::GiBinding::Kind::Lightmap ? "lightmap" : "probe")
                << " '" << b.name << "'\n";
        }
    }

    // Textures (embedded .ktx2 byte sizes; v4 digested payloads parse
    // through the v4 reader first — the legacy v3 parse alone reads
    // every digested blob as malformed).
    for (const tour::PakTocEntry* e : reader.BlobsOfKind(tour::PakAssetKind::Texture)) {
        tour::PakTexturePayload p;
        if (tour::ParseTexturePayloadV4(reader.Payload(*e), p) ||
            tour::ParseTexturePayload(reader.Payload(*e), p)) {
            out << "    tex  " << p.uri << " (" << p.ktxBytes.size() << " B"
                << (p.digest.empty() ? "" : " digested") << ")\n";
        } else {
            out << "    [malformed texture blob: " << e->path << "]\n";
        }
    }

    // Lights (blob: str uri | u32 type | vec3 color | f32 intensity |
    // f32 range | f32 inner | f32 outer | str name).
    for (const tour::PakTocEntry* e : reader.BlobsOfKind(tour::PakAssetKind::Light)) {
        DumpCursor c{reader.Payload(*e), 0};
        const std::string uri = c.str();
        const uint32_t type = c.u32();
        const float r = c.f32(), g = c.f32(), b = c.f32();
        const float intensity = c.f32(), range = c.f32();
        const float inner = c.f32(), outer = c.f32();
        const std::string name = c.str();
        if (!c.ok) {
            out << "    [truncated light blob: " << e->path << "]\n";
            continue;
        }
        const char* tname = type == 0 ? "dir" : (type == 2 ? "spot" : "point");
        out << "    light " << uri << " '" << name << "' " << tname << " rgb=(" << r << "," << g
            << "," << b << ")"
            << " I=" << intensity << " range=" << range;
        if (type == 2)
            out << " inner=" << inner << " outer=" << outer;
        out << "\n";
    }

    // Cameras (blob: str uri | u32 projection | f32 fovY | f32 orthoHalfH
    // | f32 near | f32 far | str name | lens properties for projection 2).
    for (const tour::PakTocEntry* e : reader.BlobsOfKind(tour::PakAssetKind::Camera)) {
        DumpCursor c{reader.Payload(*e), 0};
        const std::string uri = c.str();
        const uint32_t proj = c.u32();
        const float fovY = c.f32(), halfH = c.f32();
        const float nearClip = c.f32(), farClip = c.f32();
        const std::string name = c.str();
        tour::PhysicalCamera lens;
        if (proj == 2) {
            lens.enabled = true;
            for (const auto& p : tour::kLensProperties)
                lens.*p.member = c.f32();
        }
        if (!c.ok || proj > 2 || !lens.valid()) {
            out << "    [truncated camera blob: " << e->path << "]\n";
            continue;
        }
        out << "    camera " << uri << " '" << name << "' "
            << (proj == 1      ? "ortho"
                : lens.enabled ? "physical"
                               : "persp")
            << " fovY=" << (lens.enabled ? lens.verticalFovDeg() : fovY) << " halfH=" << halfH
            << " near=" << nearClip << " far=" << farClip;
        if (lens.enabled)
            for (const auto& p : tour::kLensProperties)
                out << " " << p.name << "=" << lens.*p.member;
        out << "\n";
    }

    // Scene graph (names + parent links + mesh/material/light/camera pak
    // ids + noLM). Layout mirrors cluster_serializer.cpp: u32 nodes |
    // hierarchy (5xi32) | localTransforms (16xf32) | meshPairs | matPairs
    // | namePairs | nodeNames | matNames | static section | noLM (v3) |
    // light pairs (v4) | name (v5) | dither (v6) | visibility (v7) |
    // camera pairs (v8; definitions are Camera blobs).
    // Scene blobs iterate in TOC order; the index + name come from the
    // discovery table so multi-scene paks read per scene.
    std::unordered_map<std::string, std::pair<size_t, std::string>> sceneInfo;
    {
        std::string lerr;
        auto infos = smvk::ListPakScenes(reader, &lerr);
        for (size_t i = 0; i < infos.size(); ++i)
            sceneInfo[infos[i].tocPath] = {i, infos[i].name};
    }
    size_t sceneIdx = 0;
    for (const tour::PakTocEntry* e : reader.BlobsOfKind(tour::PakAssetKind::Scene)) {
        DumpCursor c{reader.Payload(*e), 0};
        const uint32_t nodeCount = c.u32();
        if (!c.ok || nodeCount == 0 || nodeCount > 1024 * 1024) {
            out << "    [bad scene blob]\n";
            continue;
        }
        const auto infoIt = sceneInfo.find(e->path);
        const size_t dispIdx = infoIt != sceneInfo.end() ? infoIt->second.first : sceneIdx;
        const std::string dispName =
            infoIt != sceneInfo.end() ? infoIt->second.second : std::string{};
        ++sceneIdx;
        out << "    scene[" << dispIdx << "] '" << dispName << "' (" << e->path << "):\n";
        std::vector<int32_t> parent(nodeCount, -1);
        for (uint32_t i = 0; i < nodeCount; ++i) {
            parent[i] = c.i32();
            (void)c.i32();
            (void)c.i32();
            (void)c.i32();
            (void)c.i32();
        }
        // Local transforms (pinpoint checks print them; the full mat4
        // kept so the pinpoint can dump rotation/scale columns too).
        std::vector<float> localT(nodeCount * 3, 0.0f);
        const bool columns = !onlyNodes.empty() && detail == NodeDetail::TransformColumns;
        std::vector<float> localM(columns ? nodeCount * 16 : 0);
        for (uint32_t i = 0; i < nodeCount; ++i) {
            float m[16];
            for (int k = 0; k < 16; ++k)
                m[k] = c.f32();
            localT[i * 3 + 0] = m[12];
            localT[i * 3 + 1] = m[13];
            localT[i * 3 + 2] = m[14];
            if (columns)
                std::copy_n(m, 16, localM.data() + i * 16);
        }
        std::unordered_map<uint32_t, uint32_t> meshMap, matMap, nameMap;
        const uint32_t meshPairs = c.u32();
        for (uint32_t i = 0; i < meshPairs; ++i) {
            const uint32_t n = c.u32(), id = c.u32();
            meshMap[n] = id;
        }
        const uint32_t matPairs = c.u32();
        for (uint32_t i = 0; i < matPairs; ++i) {
            const uint32_t n = c.u32(), id = c.u32();
            matMap[n] = id;
        }
        const uint32_t namePairs = c.u32();
        for (uint32_t i = 0; i < namePairs; ++i) {
            const uint32_t n = c.u32(), id = c.u32();
            nameMap[n] = id;
        }
        const uint32_t nameCount = c.u32();
        std::vector<std::string> names;
        for (uint32_t i = 0; i < nameCount; ++i)
            names.push_back(c.str());
        const uint32_t matNameCount = c.u32();
        for (uint32_t i = 0; i < matNameCount; ++i)
            (void)c.str();
        std::vector<uint8_t> noLm, dither;
        std::unordered_map<uint32_t, uint32_t> lightMap; // node -> light pak id
        std::unordered_map<uint32_t, uint32_t> camMap;   // node -> camera pak id
        if (c.off < c.img.size()) {
            const uint32_t sc = c.u32();
            if (c.ok && sc == nodeCount) {
                // static section bytes (skip) ...
                if (c.off + sc > c.img.size())
                    c.ok = false;
                else
                    c.off += sc;
                // ... then the v3 noLM section.
                if (c.ok && c.off < c.img.size()) {
                    const uint32_t lc = c.u32();
                    if (c.ok && lc == nodeCount && c.off + lc <= c.img.size()) {
                        noLm.assign(c.img.data() + c.off, c.img.data() + c.off + lc);
                        c.off += lc;
                    }
                }
                // ... then the v4 light pairs (node, lightPakId); the
                // definitions are the Light blobs printed above.
                if (c.ok && c.off < c.img.size()) {
                    const uint32_t lightPairs = c.u32();
                    if (!c.ok || lightPairs > 1024 * 1024)
                        c.ok = false;
                    else {
                        for (uint32_t li = 0; li < lightPairs && c.ok; ++li) {
                            const uint32_t n = c.u32(), id = c.u32();
                            lightMap[n] = id;
                        }
                    }
                }
                // ... then the v5 name (skip) and the v6 dither section.
                if (c.ok && c.off < c.img.size()) {
                    (void)c.str();
                    if (c.ok && c.off < c.img.size()) {
                        const uint32_t dc = c.u32();
                        if (c.ok && dc == nodeCount && c.off + dc <= c.img.size()) {
                            dither.assign(c.img.data() + c.off, c.img.data() + c.off + dc);
                            c.off += dc;
                        }
                    }
                    // ... then the v7 visibility section (skip: u32 + bytes).
                    if (c.ok && c.off < c.img.size()) {
                        const uint32_t hc = c.u32();
                        if (c.ok && hc == nodeCount && c.off + hc <= c.img.size())
                            c.off += hc;
                        else if (c.ok)
                            c.ok = false;
                    }
                    // ... then the v8 camera pairs (node, camPakId).
                    if (c.ok && c.off < c.img.size()) {
                        const uint32_t camPairs = c.u32();
                        if (!c.ok || camPairs > 1024 * 1024)
                            c.ok = false;
                        else {
                            for (uint32_t ci = 0; ci < camPairs && c.ok; ++ci) {
                                const uint32_t n = c.u32(), id = c.u32();
                                camMap[n] = id;
                            }
                        }
                    }
                }
            }
        }
        if (!c.ok) {
            out << "    [truncated scene blob]\n";
            continue;
        }
        out << "    scene nodes=" << nodeCount << " lightLinks=" << lightMap.size()
            << " camLinks=" << camMap.size() << ":\n";
        // Print mesh-bearing nodes + renamed/noLM/interesting ones. Full
        // 9k-node dumps drown the signal; the tour verify path greps this.
        // --dump-node <id> (repeatable) restricts to pinpoint ids and adds
        // the local translation.
        const bool pinpoint = !onlyNodes.empty();
        uint32_t shown = 0;
        for (uint32_t i = 0; i < nodeCount; ++i) {
            if (pinpoint && std::find(onlyNodes.begin(), onlyNodes.end(), i) == onlyNodes.end())
                continue;
            std::string nm;
            auto nit = nameMap.find(i);
            if (nit != nameMap.end() && nit->second < names.size())
                nm = names[nit->second];
            const bool hasMesh = meshMap.contains(i);
            const bool noLmFlag = i < noLm.size() && noLm[i] != 0;
            const bool ditherFlag = i < dither.size() && dither[i] != 0;
            auto lit = lightMap.find(i);
            const bool hasLight = lit != lightMap.end();
            auto cit = camMap.find(i);
            const bool hasCam = cit != camMap.end();
            if (!pinpoint && !hasMesh && !noLmFlag && !hasLight && !hasCam && !ditherFlag)
                continue;
            out << "      node " << i << " '" << nm << "' parent=" << parent[i];
            if (pinpoint) {
                out << " t=(" << localT[i * 3 + 0] << "," << localT[i * 3 + 1] << ","
                    << localT[i * 3 + 2] << ")";
            }
            if (columns) {
                // Column magnitudes (scale) + the first column pair
                // (rotation read): enough to spot a lost/identity
                // root local without a full matrix print.
                const float* m = &localM[i * 16];
                out << " cols=(" << m[0] << "," << m[1] << "," << m[2] << "|" << m[4] << "," << m[5]
                    << "," << m[6] << "|" << m[8] << "," << m[9] << "," << m[10] << ")";
            }
            if (hasMesh)
                out << " mesh=" << meshMap[i];
            auto mit = matMap.find(i);
            if (mit != matMap.end())
                out << " mat=" << mit->second;
            if (hasLight)
                out << " light=" << lit->second;
            if (hasCam)
                out << " cam=" << cit->second;
            if (noLmFlag)
                out << " noLM=1";
            if (ditherFlag)
                out << " dither=1";
            out << "\n";
            if (!pinpoint && ++shown > 200) {
                out << "      ... (truncated)\n";
                break;
            }
        }
    }
}
} // namespace tool
