// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/Asset/cluster_serializer.h>
#include <Engine/Renderer/gpu_scene_leaf_bake.h>
#include <Engine/Scene/static_export.h>
#include <Engine/WorldPartition/env_tile_pak.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <span>
#include <unordered_map>
#include <unordered_set>

#include <glm/gtc/type_ptr.hpp>

#include "../Utils/decoded_tail.h"
#include <Engine/App/district_load.h>
#include <Engine/App/world_page.h>
#include <Engine/Asset/asset_registry.h>
#include <Engine/Asset/ktx_decode.h> // IsKtx2Magic (fail-closed KTX2 magic gate)
#include <Engine/Asset/ktx_write.h>
#include <Engine/Asset/mesh_optimizer.h>
#include <Engine/Asset/meshlet.h>
#include <Engine/Placement/canopy_indices.h>
#include <Engine/Placement/placement_audio_runtime.h>
#include <Engine/RHI/resource_manager.h>
#include <Engine/Renderer/geometry_streamer.h>
#include <Engine/Renderer/texture_streamer.h>
#include <Engine/Utils/ktx_error_texture.h>
#include <Engine/Utils/texture_loader.h>
#include <Engine/Utils/thread_pool.h>

#include "ktx.h"

// The process-wide wantNodeNames default (see cluster_serializer.h):
// ON for editors/tools/tests (names are authoring data); RunPakApp flips
// it OFF before any load because the runtime render lanes consume zero
// node names. Written once at startup, read on every scene-blob parse -
// no locking by contract.
namespace tour {
namespace {
bool g_sceneNodeNamesWanted = true;
}
void SetSceneNodeNamesWanted(bool wanted) {
    g_sceneNodeNamesWanted = wanted;
}
bool SceneNodeNamesWanted() {
    return g_sceneNodeNamesWanted;
}
} // namespace tour

namespace smvk {
namespace {

// Little-endian binary helpers (pak format is LE; hosts are LE — see pak.cpp).
void PutU32(std::vector<uint8_t>& out, uint32_t v) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
    out.insert(out.end(), p, p + 4);
}
void PutI32(std::vector<uint8_t>& out, int32_t v) {
    PutU32(out, static_cast<uint32_t>(v));
}
void PutU64(std::vector<uint8_t>& out, uint64_t v) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
    out.insert(out.end(), p, p + 8);
}
void PutF32(std::vector<uint8_t>& out, float v) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
    out.insert(out.end(), p, p + 4);
}
void PutStr(std::vector<uint8_t>& out, StringViewT s) {
    PutU32(out, static_cast<uint32_t>(s.size()));
    out.insert(out.end(), s.begin(), s.end());
}
void PutVec3(std::vector<uint8_t>& out, const glm::vec3& v) {
    PutF32(out, v.x);
    PutF32(out, v.y);
    PutF32(out, v.z);
}
size_t AlignUp16(size_t v) {
    return (v + 15) & ~size_t(15);
}

// One texture's v4 cook job (thread-safe: ktx objects + digest + blob
// build are all local). Returns the payload blob + whether it carries a
// digest (digested payloads store uncompressed for tail direct
// addressing). On digest failure the payload stays legacy (the load path
// fails it per-texture, same as today); `error` is only set for hard
// cook failures (missing/invalid payload metadata).
struct TexCookJob {
    std::string uri;
    std::string filePart;
    TextureSamplerDesc samp;
    const std::vector<uint8_t>* src = nullptr;
    // A material's normal slot is DATA, never color: the cook forces the
    // linear transfer even when the source KTX2 claims sRGB (a toktx run
    // without --normal_mode defaults to sRGB; sRGB-decoded normal XY
    // warps the shading). See CookTexturePayload.
    bool forceLinear = false;
};
struct TexCookResult {
    std::string uri;
    std::string filePart;
    std::vector<uint8_t> blob;
    bool digested = false;
    size_t srcBytes = 0;
    std::string error;
};

// Alpha-use probe for 4-component Basis sources (a second parse: a
// ktxTexture2 can transcode only once). Decodes the top level to RGBA32
// and walks a subsampled grid: all-opaque alpha -> BC1 is safe (the
// transcoder's BC1_RGB is opaque-only); any used alpha -> BC3 keeps it
// (BC1-quality RGB + BC4-quality A: the color+AO-in-alpha packing).
// Best-effort: parse/transcode failure reads conservative (alpha used).
bool SourceAlphaAllOpaque(const std::vector<uint8_t>& src) {
    ktxTexture2* tex = nullptr;
    if (!tour::IsKtx2Magic(src.data(), src.size()) ||
        ktxTexture2_CreateFromMemory(static_cast<const ktx_uint8_t*>(src.data()),
                                     static_cast<ktx_size_t>(src.size()),
                                     0,
                                     &tex) != KTX_SUCCESS ||
        !tex)
        return true; // unparseable here: caller re-parses for real work
    if (!ktxTexture2_NeedsTranscoding(tex)) {
        ktxTexture2_Destroy(tex);
        return true; // not Basis: the cook transcode path is skipped anyway
    }
    const KTX_error_code tc = ktxTexture2_TranscodeBasis(tex, KTX_TTF_RGBA32, 0);
    if (tc != KTX_SUCCESS) {
        ktxTexture2_Destroy(tex);
        return false;
    }
    ktx_size_t off = 0;
    if (ktxTexture2_GetImageOffset(tex, 0, 0, 0, &off) != KTX_SUCCESS) {
        ktxTexture2_Destroy(tex);
        return false;
    }
    const uint8_t* data = ktxTexture_GetData(ktxTexture(tex));
    const uint32_t w = std::max(1u, tex->baseWidth);
    const uint32_t h = std::max(1u, tex->baseHeight);
    // Subsampled grid over the TOP level (dominates the alpha character);
    // <250 (not just !=255) tolerates UASTC round-trip noise on opaque fills.
    constexpr uint32_t kStride = 16;
    bool allOpaque = data != nullptr;
    if (allOpaque)
        for (uint32_t y = 0; y < h && allOpaque; y += kStride)
            for (uint32_t x = 0; x < w; x += kStride)
                if (data[off + (size_t(y) * w + x) * 4 + 3] < 250) {
                    allOpaque = false;
                    break;
                }
    ktxTexture2_Destroy(tex);
    return allOpaque;
}

// Cook-time BCn selection for Basis-family (UASTC/ETC1S) sources — the
// per-semantic target table (not blanket BC7):
//   1 component  -> BC4_R   (single-channel data/AO)
//   2 components  -> BC5_RG  (normal XY pairs)
//   3 components  -> BC1_RGB (opaque RGB)
//   4 components  -> alpha probe: all-opaque -> BC1_RGB, used alpha ->
//                    BC3_RGBA
// sRGB never lands on BC4/BC5 (no sRGB variants of those formats) — a
// 1/2-component sRGB source falls back to BC3_RGBA. The default is BC7
// (unreachable in practice via the component ladder, kept as the safe
// catch-all for 4-component alpha probes that cannot decide).
ktx_transcode_fmt_e CookBcnTarget(const std::vector<uint8_t>& src, uint32_t comps, bool srgb) {
    if (comps <= 1)
        return srgb ? KTX_TTF_BC3_RGBA : KTX_TTF_BC4_R;
    if (comps == 2)
        return srgb ? KTX_TTF_BC3_RGBA : KTX_TTF_BC5_RG;
    if (comps == 3)
        return KTX_TTF_BC1_RGB;
    return SourceAlphaAllOpaque(src) ? KTX_TTF_BC1_RGB : KTX_TTF_BC3_RGBA;
}

TexCookResult CookTexturePayload(const TexCookJob& job) {
    TexCookResult r;
    r.uri = job.uri;
    r.filePart = job.filePart;
    const std::vector<uint8_t>& src = *job.src;
    r.srcBytes = src.size();
    // v4 tail digest + cook-time BCn: parse the ktx (cheap at cook), stamp
    // the resident tail split, and — for Basis-family sources (foreign
    // toktx sidecars trusted at import) — transcode ONCE here to the
    // per-semantic BCn target and embed the transcoded bytes. The pak then
    // always ships GPU-ready payloads (the documented v4 contract, see
    // pak.h's ::tour::ParseTexturePayload note: "the embedded ktx is always
    // GPU-ready (transcoded at cook)") — the runtime's retarget path
    // (LOD/texture promotion) never pays a synchronous transcode on the
    // render thread, and first load skips it too. Transcode/write-back
    // failure embeds the solid-pink ERROR TEXTURE (structure-mirrored,
    // GPU-ready — WritePinkKtx2Blob) instead of the raw Basis bytes: a
    // streaming pak must never ship a Basis payload (the runtime retarget
    // REFUSES those — pink + pinned, never a hitch and never fatal). The
    // pink surface is the visible "this texture failed to cook" flag;
    // recook with a fixed source. Only a pink-mint failure falls all the
    // way back to the raw embed (the runtime's pink refusal catches it).
    TextureStreamMeta meta{};
    std::vector<uint8_t> digestBytes;
    bool haveDigest = false;
    // Cooked GPU-ready bytes (transcoded BCn or the pink error texture):
    // must outlive the r.blob build below, so it lives here — embedBytes
    // points into it.
    std::vector<uint8_t> cooked;
    const uint8_t* embedBytes = src.data();
    size_t embedSize = src.size();
    ktxTexture2* ktxTex = nullptr;
    if (!tour::IsKtx2Magic(src.data(), src.size()) ||
        ktxTexture2_CreateFromMemory(static_cast<const ktx_uint8_t*>(src.data()),
                                     static_cast<ktx_size_t>(src.size()),
                                     KTX_TEXTURE_CREATE_LOAD_IMAGE_DATA_BIT,
                                     &ktxTex) != KTX_SUCCESS ||
        !ktxTex || ktxTex->numDimensions < 1 || ktxTex->numDimensions > 3) {
        if (ktxTex)
            ktxTexture2_Destroy(ktxTex);
    } else {
        // Cook-time BCn (Basis-family sources only; native BCn/uncompressed
        // payloads pass through untouched).
        if (ktxTexture2_NeedsTranscoding(ktxTex)) {
            const uint32_t comps = ktxTexture2_GetNumComponents(ktxTex);
            bool srgb = ktxTexture2_GetTransferFunction_e(ktxTex) == KHR_DF_TRANSFER_SRGB;
            if (job.forceLinear && srgb) {
                // Normal maps are data (X/Y are directions, not color).
                // An sRGB DFD here is an authoring slip (toktx without
                // --normal_mode); re-stamp linear so the BCn target and
                // the runtime view both stop gamma-decoding it.
                std::fprintf(stderr,
                             "[cook] texture '%s': normal map source is sRGB — forcing linear (use "
                             "toktx --normal_mode)\n",
                             job.uri.c_str());
                ktxTexture2_SetOETF(ktxTex, KHR_DF_TRANSFER_LINEAR);
                srgb = false;
            }
            ktx_transcode_fmt_e target = CookBcnTarget(src, comps, srgb);
            // Do NOT force BC5 for 3-component normal KTX2s. These files are
            // plain UASTC RGB (DFD channelType RRRG is only written for the
            // 2-component X+Y --normal_mode layout); KTX-Software's BC5
            // transcode of a plain RGB UASTC writes the R axis but leaves the
            // green block constant 255, which rotates every mapped normal and
            // visibly darkens the surface. BC1 keeps both axes (5:6:5) and is
            // the correct target until the sources are re-encoded as X+Y.
            if (ktxTexture2_TranscodeBasis(ktxTex, target, 0) != KTX_SUCCESS) {
                std::fprintf(stderr,
                             "[cook] texture '%s': BCn transcode failed (%u comps%s, vkFormat %u) "
                             "— embedding the pink error texture (recook with a fixed source)\n",
                             job.uri.c_str(),
                             comps,
                             srgb ? " sRGB" : "",
                             ktxTex->vkFormat);
                if (!WritePinkKtx2Blob(*ktxTex, cooked)) {
                    std::fprintf(stderr,
                                 "[cook] texture '%s': pink error mint ALSO failed — embedding raw "
                                 "(the runtime retarget will refuse it and pink-pin the entry)\n",
                                 job.uri.c_str());
                } else {
                    embedBytes = cooked.data();
                    embedSize = cooked.size();
                    r.srcBytes = cooked.size();
                }
            } else {
                if (tour::WriteKtx2Blob(*ktxTex, cooked)) {
                    std::fprintf(
                        stderr,
                        "[cook] texture '%s': %u comps%s -> BCn (vkFormat %u, %.2f -> %.2f MB)\n",
                        job.uri.c_str(),
                        comps,
                        srgb ? " sRGB" : "",
                        ktxTex->vkFormat,
                        src.size() / (1024.0 * 1024.0),
                        cooked.size() / (1024.0 * 1024.0));
                    embedBytes = cooked.data();
                    embedSize = cooked.size();
                    r.srcBytes = cooked.size();
                } else {
                    std::fprintf(stderr,
                                 "[cook] texture '%s': BCn write-back failed — embedding the pink "
                                 "error texture (recook with a fixed source)\n",
                                 job.uri.c_str());
                    if (!WritePinkKtx2Blob(*ktxTex, cooked)) {
                        std::fprintf(
                            stderr,
                            "[cook] texture '%s': pink error mint ALSO failed — embedding raw (the "
                            "runtime retarget will refuse it and pink-pin the entry)\n",
                            job.uri.c_str());
                    } else {
                        embedBytes = cooked.data();
                        embedSize = cooked.size();
                        r.srcBytes = cooked.size();
                    }
                }
            }
        }
        meta.tailFirstMip = ::tour::TextureStreamer::InitialResidentBase(
            std::max(1u, ktxTex->numLevels),
            std::max(std::max(1u, ktxTex->baseWidth),
                     ktxTex->numDimensions == 1 ? 1u : std::max(1u, ktxTex->baseHeight)),
            /*minResidentMips=*/2,
            /*dimCap=*/1024);
        ktxTexture2_Destroy(ktxTex);
        haveDigest = ::tour::BuildTextureDigest(meta, digestBytes);
    }
    r.blob = haveDigest
                 ? ::tour::BuildTexturePayloadV4(job.uri,
                                                 job.samp.magFilter,
                                                 job.samp.minFilter,
                                                 job.samp.wrapS,
                                                 job.samp.wrapT,
                                                 std::span<const uint8_t>(embedBytes, embedSize),
                                                 std::span<const uint8_t>(digestBytes))
                 : ::tour::BuildTexturePayload(job.uri,
                                               job.samp.magFilter,
                                               job.samp.minFilter,
                                               job.samp.wrapS,
                                               job.samp.wrapT,
                                               std::span<const uint8_t>(embedBytes, embedSize));
    r.digested = haveDigest;
    return r;
}
// Authored-environment record (see ::tour::SceneEnv): 16 floats in fixed order
// + the skybox URI string. Shared by the resolved look, the default block and the per-node blocks.
void PutSceneEnv(std::vector<uint8_t>& out, const ::tour::SceneEnv& e) {
    PutVec3(out, e.skyColor);
    PutF32(out, e.skyIntensity);
    PutVec3(out, e.sunColor);
    PutF32(out, e.sunAzimuth);
    PutF32(out, e.sunElevation);
    PutF32(out, e.sunIntensity);
    PutF32(out, e.exposure);
    PutF32(out, e.fogDensity);
    PutVec3(out, e.fogColor);
    PutF32(out, e.volumetrics);
    PutStr(out, e.skyboxUri);
    // Fog quality tiers + the volumetric fog settings (::tour::SceneEnv — the
    // ::tour::App's pass seeds from the resolved env). Appended AFTER the v10
    // record: older paks fail the reader loudly (the sanctioned break —
    // old format, no conversions).
    PutU32(out, uint32_t(e.fogQuality));
    PutU32(out, e.volumetricSteps);
    PutF32(out, e.volumetricMaxDistance);
    PutF32(out, e.volumetricDensity);
    PutF32(out, e.volumetricAnisotropy);
    PutF32(out, e.volumetricSun);
    PutF32(out, e.volumetricGi);
    PutU32(out, e.volumetricUseGi ? 1u : 0u);
    PutU32(out, e.volumetricUseSun ? 1u : 0u);
    PutF32(out, e.volumetricJitter);
    PutF32(out, e.volumetricHeightFalloff);
    PutF32(out, e.volumetricHeightBase);
    // Postfx look: SPLIT OUT — the env record ends at the volumetric
    // tail + zonePriority; the look rides its own scene-level record
    // (PutSceneRenderSettings below). Older paks fail the reader loudly
    // (the sanctioned break — old format, no conversions).
    // Zone-entity tail (the zonePriority break): older paks fail the
    // reader loudly (sanctioned — no conversions).
    PutF32(out, e.zonePriority);
}

// Render-settings record (see ::tour::SceneRenderSettings): the global postfx
// look — 28 words, written ONCE per scene (never per env block).
void PutSceneRenderSettings(std::vector<uint8_t>& out, const ::tour::SceneRenderSettings& r) {
    PutU32(out, r.bloomEnabled ? 1u : 0u);
    PutF32(out, r.bloomIntensity);
    PutF32(out, r.bloomThreshold);
    PutU32(out, r.tonemapMode);
    PutU32(out, r.autoExposure ? 1u : 0u);
    PutF32(out, r.manualExposure);
    PutF32(out, r.exposureEvBias);
    PutF32(out, r.exposureSpeedToDark);
    PutF32(out, r.exposureSpeedToBright);
    PutF32(out, r.exposureMin);
    PutF32(out, r.exposureMax);
    PutU32(out, uint32_t(r.aoMode));
    PutF32(out, r.aoRadius);
    PutF32(out, r.aoBias);
    PutF32(out, r.aoIntensity);
    PutF32(out, r.aoMaxDistance);
    PutU32(out, uint32_t(r.aoSsaoSamples));
    PutF32(out, r.aoBlurSharpness);
    PutU32(out, uint32_t(r.aoSaoSamples));
    PutU32(out, uint32_t(r.aoSaoSpiralTurns));
    PutU32(out, r.ssrEnabled ? 1u : 0u);
    PutF32(out, r.ssrIntensity);
    PutU32(out, r.motionBlurEnabled ? 1u : 0u);
    PutU32(out, r.dofEnabled ? 1u : 0u);
    PutU32(out, uint32_t(r.aaMode));
    PutU32(out, r.cubemapEnabled ? 1u : 0u);
    PutF32(out, r.cubemapIntensity);
}

struct Cursor {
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
        std::string s;
        if (!ok)
            return s;
        if (n > 16 * 1024 * 1024 || off + n > img.size()) {
            ok = false;
            return s;
        }
        s.assign(reinterpret_cast<const char*>(img.data() + off), n);
        off += n;
        return s;
    }
    // The allocation-free str() (the names-skip lane): same validation,
    // same cursor advance, no std::string constructed.
    bool skipStr() {
        const uint32_t n = u32();
        if (!ok)
            return false;
        if (n > 16 * 1024 * 1024 || off + n > img.size()) {
            ok = false;
            return false;
        }
        off += n;
        return true;
    }
    glm::vec3 vec3() {
        const float x = f32(), y = f32(), z = f32();
        return glm::vec3(x, y, z);
    }
    struct MaterialPrefix {
        std::string uri;
        ::tour::MaterialValues values{};
        uint32_t shading = 0, alpha = 0;
        float cutoff = 0;
        uint32_t ds = 0;
    };
    MaterialPrefix materialPrefix() {
        MaterialPrefix p;
        p.uri = str();
        if (!ok || off + sizeof(p.values) > img.size()) {
            ok = false;
            return p;
        }
        memcpy(&p.values, img.data() + off, sizeof(p.values));
        off += sizeof(p.values);
        p.shading = u32();
        p.alpha = u32();
        p.cutoff = f32();
        p.ds = u32();
        return p;
    }
    // Authored-environment record (mirrors PutSceneEnv): 16 floats in
    // fixed order + the skybox URI. Sets ok=false on truncation (the
    // caller keeps defaults).
    ::tour::SceneEnv sceneEnv() {
        ::tour::SceneEnv e{};
        e.skyColor = vec3();
        e.skyIntensity = f32();
        e.sunColor = vec3();
        e.sunAzimuth = f32();
        e.sunElevation = f32();
        e.sunIntensity = f32();
        e.exposure = f32();
        e.fogDensity = f32();
        e.fogColor = vec3();
        e.volumetrics = f32();
        e.skyboxUri = str();
        // Fog quality tiers + the volumetric fog settings (mirrors
        // PutSceneEnv's appended tail; older blobs truncate here — the
        // scene-env section fails loudly per the sanctioned
        // no-conversions break).
        e.fogQuality = int(u32());
        e.volumetricSteps = u32();
        e.volumetricMaxDistance = f32();
        e.volumetricDensity = f32();
        e.volumetricAnisotropy = f32();
        e.volumetricSun = f32();
        e.volumetricGi = f32();
        e.volumetricUseGi = u32() != 0;
        e.volumetricUseSun = u32() != 0;
        e.volumetricJitter = f32();
        e.volumetricHeightFalloff = f32();
        e.volumetricHeightBase = f32();
        // Postfx look: SPLIT OUT — the env record ends at zonePriority;
        // the look reads from the scene-level render-settings record
        // (sceneRenderSettings below). Older blobs truncate here — the
        // scene-env section fails loudly per the sanctioned
        // no-conversions break.
        e.zonePriority = f32();
        return e;
    }
    // Render-settings record (mirrors PutSceneRenderSettings): the
    // global postfx look. Truncation keeps defaults (ok=false).
    ::tour::SceneRenderSettings sceneRenderSettings() {
        ::tour::SceneRenderSettings r{};
        r.bloomEnabled = u32() != 0;
        r.bloomIntensity = f32();
        r.bloomThreshold = f32();
        r.tonemapMode = u32();
        r.autoExposure = u32() != 0;
        r.manualExposure = f32();
        r.exposureEvBias = f32();
        r.exposureSpeedToDark = f32();
        r.exposureSpeedToBright = f32();
        r.exposureMin = f32();
        r.exposureMax = f32();
        r.aoMode = int(u32());
        r.aoRadius = f32();
        r.aoBias = f32();
        r.aoIntensity = f32();
        r.aoMaxDistance = f32();
        r.aoSsaoSamples = int(u32());
        r.aoBlurSharpness = f32();
        r.aoSaoSamples = int(u32());
        r.aoSaoSpiralTurns = int(u32());
        r.ssrEnabled = u32() != 0;
        r.ssrIntensity = f32();
        r.motionBlurEnabled = u32() != 0;
        r.dofEnabled = u32() != 0;
        r.aaMode = int(u32());
        r.cubemapEnabled = u32() != 0;
        r.cubemapIntensity = f32();
        return r;
    }
};

float SphereRadiusForAabb(const glm::vec3& mn, const glm::vec3& mx) {
    return glm::length(mx - mn) * 0.5f;
}

// Scene blob TOC path: index 0 keeps the historic path so single-scene
// paks are byte-stable; further scenes append their index.
std::string SceneTocPath(size_t index, bool multi) {
    if (!multi || index == 0)
        return "<cluster-local>#scene";
    return "<cluster-local>#scene." + std::to_string(index);
}

// Index encoded in a scene TOC path ("#scene" -> 0, "#scene.N" -> N;
// anything else sorts last and fails loudly on load, never silently).
uint32_t SceneBlobIndex(const std::string& tocPath) {
    const size_t hash = tocPath.find_last_of('#');
    const std::string leaf = (hash == std::string::npos) ? tocPath : tocPath.substr(hash + 1);
    if (leaf == "scene")
        return 0;
    if (leaf.rfind("scene.", 0) == 0) {
        uint32_t n = 0;
        bool digits = false;
        for (size_t i = 6; i < leaf.size(); ++i) {
            if (leaf[i] < '0' || leaf[i] > '9')
                return 0xFFFFFFFFu;
            digits = true;
            n = n * 10 + uint32_t(leaf[i] - '0');
        }
        return digits ? n : 0xFFFFFFFFu;
    }
    return 0xFFFFFFFFu;
}

} // namespace

// ---------------------------------------------------------------------------
// Serialize
// ---------------------------------------------------------------------------

bool SerializeClusters(const std::vector<const ::tour::WorldPage*>& clusters,
                       const std::vector<std::string>& sceneNames,
                       ::tour::PakWriter& writer,
                       WorldPageSerializeStats* stats,
                       std::string* err,
                       const std::string* excludeTextureVfsPaths,
                       size_t excludeTextureVfsCount,
                       const std::string* soundIdPaths,
                       const uint64_t* soundIds,
                       size_t soundIdCount,
                       // The project's node schemas (node_schema.h): emitted as the
                       // pak-level "#schemas" registry blob (the cooked LAYOUTS the
                       // runtime + the generated project::types decode against). Null +
                       // 0 = a schema-less pak (association-free content).
                       const NodeSchema* schemas,
                       size_t schemaCount) {
    auto fail = [&](const std::string& msg) {
        if (err)
            *err = msg;
        std::cerr << "SerializeCluster: " << msg << std::endl;
        return false;
    };
    if (clusters.empty())
        return fail("no clusters to serialize");
    // The cross-pak ownership exclude (see the header): a texture whose
    // VFS path a dependency pak owns is NOT embedded here — the material
    // keeps its ref and the runtime resolves it through the other pak's
    // backend. Checked BEFORE the source lookup: the excluded source
    // lives in the OWNING pak's cluster, not this one.
    auto textureExcluded = [&](const std::string& filePart) {
        if (!excludeTextureVfsPaths || filePart.empty())
            return false;
        for (size_t i = 0; i < excludeTextureVfsCount; ++i)
            if (excludeTextureVfsPaths[i] == filePart)
                return true;
        return false;
    };
    // The sound-id map (the cooker's --sound-id list): authored
    // assetPath -> stable 0x4xxx content id, stamped into the scene
    // blob's v18 audio section. EMPTY map = a bare, non-project cook
    // (sounds stamp 0 = unresolved — the cooker warns per sound); a
    // NON-EMPTY map with an unresolved path FAILS (the project
    // contract: never silently omit a referenced sound).
    auto soundIdOf = [&](const std::string& assetPath) -> uint64_t {
        if (!soundIdPaths || assetPath.empty())
            return 0;
        for (size_t i = 0; i < soundIdCount; ++i)
            if (soundIdPaths[i] == assetPath)
                return soundIds[i];
        return 0;
    };
    // The trailing skin-section writer's static fallback (a null retained
    // upload writes count 0).
    static const std::vector<::tour::PackedSkinInfluences> kEmptySkinStream{};
    for (size_t ci = 0; ci < clusters.size(); ++ci)
        if (!clusters[ci])
            return fail("null cluster #" + std::to_string(ci));
    const bool multi = clusters.size() > 1;

    // Shared blob pool: asset URIs are stable across per-scene clusters
    // of one model, so each unique blob is written once and every scene
    // references the shared pak ids.
    std::unordered_map<std::string, uint32_t> meshIdByUri, matIdByUri, lightIdByUri, camIdByUri,
        decalIdByUri;
    std::unordered_set<std::string> texturesDone;
    uint64_t textureBytes = 0;
    // SMP8 THE COOKED MESH PLAN (the family -> member join): every
    // mesh blob this pak actually writes accumulates here, grouped by
    // family (the URI's base before '#', the [ids] mesh row's .geometry
    // path) with its LOD index — the runtime join reads the plan, never
    // a TOC string-prefix scan (the consolidated content architecture's
    // "resolve the ambiguity while cooking" contract).
    std::vector<::tour::PakMeshPlanFamily> meshPlan;
    std::unordered_map<std::string, size_t> meshPlanFamilyIndex;
    const auto planRecordMesh = [&meshPlan, &meshPlanFamilyIndex](const std::string& uri) {
        const size_t hash = uri.find('#');
        const std::string family = hash == std::string::npos ? uri : uri.substr(0, hash);
        uint32_t lodIndex = 0;
        const size_t lod = uri.rfind("/lod");
        if (lod != std::string::npos && lod > hash && lod + 4 < uri.size()) {
            uint32_t n = 0;
            bool ok = true;
            for (size_t c = lod + 4; c < uri.size(); ++c) {
                if (uri[c] < '0' || uri[c] > '9') {
                    ok = false;
                    break;
                }
                n = n * 10u + uint32_t(uri[c] - '0');
            }
            if (ok)
                lodIndex = n;
        }
        auto it = meshPlanFamilyIndex.find(family);
        if (it == meshPlanFamilyIndex.end()) {
            it = meshPlanFamilyIndex.emplace(family, meshPlan.size()).first;
            meshPlan.emplace_back();
            meshPlan.back().familyPath = family;
        }
        meshPlan[it->second].members.push_back(::tour::PakMeshPlanMember{uri, lodIndex});
    };
    struct LocalMaps {
        std::unordered_map<uint32_t, uint32_t> mesh, mat, light, camera, decal;
    };
    std::vector<LocalMaps> locals(clusters.size());

    // THE WORLD MANIFEST (the scene-list table, one row per scene, in
    // scene-index order): the camera-streaming planner reads it ONCE and
    // indexes by slot, addressing each brick by its content hash — never a
    // TOC search. Accumulated as the scenes serialize, emitted after the
    // per-cluster loop as the reserved "#world" blob.
    std::vector<tour::WorldManifestRow> worldManifest;
    worldManifest.reserve(clusters.size());

    // COOKED STATIC-CULL BVH pre-pass (::tour::WorldPage::cookedStaticBvh): every
    // mesh's LOCAL-space AABB by URI (from the retained uploads the blob
    // writes — the runtime ::tour::StaticMesh.geometry aabb is a bit-exact copy,
    // which the adoption-guard hash depends on), the per-primitive LOD
    // union used by the runtime rebuild, and per-cluster
    // pool-index -> URI lookup for the scene mesh rows.
    struct BvhMeshAabb {
        glm::vec3 mn{0.0f}, mx{0.0f};
        const ::tour::Aabb* family = nullptr;
    };
    // References to unordered_map elements survive rehash. Keep the union
    // separate from the base bounds used by the scene hash and manifest.
    std::unordered_map<std::string, ::tour::Aabb> bvhFamilyBounds;
    std::unordered_map<std::string, BvhMeshAabb> bvhAabbByUri;
    std::vector<std::unordered_map<uint32_t, std::string>> bvhUriByPoolIndex(clusters.size());
    {
        for (size_t bci = 0; bci < clusters.size(); ++bci) {
            const ::tour::WorldPage& bcluster = *clusters[bci];
            std::vector<::tour::WorldPageStaticMeshHandle> bhandles;
            // constcast: Pool::forEachHandle is non-const (historic).
            const_cast<::tour::WorldPage&>(bcluster).staticMeshes.forEachHandle(
                [&](::tour::WorldPageStaticMeshHandle h) { bhandles.push_back(h); });
            for (const auto h : bhandles) {
                std::string uri = bcluster.GetMeshUri(h).Str();
                if (uri.empty())
                    uri = "<cluster-local>#mesh." + std::to_string(h.index());
                bvhUriByPoolIndex[bci].emplace(h.index(), uri);
                const ::tour::MeshData* upload = bcluster.GetRetainedUpload(h);
                const ::tour::StaticMesh* mesh =
                    const_cast<::tour::WorldPage&>(bcluster).staticMeshes.get(h);
                if (!upload && !mesh)
                    continue; // stale pool entry: the mesh pass below fails loudly
                BvhMeshAabb a;
                if (upload) {
                    a.mn = upload->aabbMin;
                    a.mx = upload->aabbMax;
                } else {
                    a.mn = mesh->geometry.aabbMin;
                    a.mx = mesh->geometry.aabbMax;
                }
                auto [it, inserted] = bvhAabbByUri.emplace(uri, a);
                if (!inserted)
                    continue; // Shared URIs use the first asset.
                // The mesh plan groups an entire file for asset loading. A
                // draw can only switch to its own /lodN siblings. Keep the
                // mesh and primitive fragment exactly as RebuildLodChains does.
                auto& bounds =
                    bvhFamilyBounds.try_emplace(BaseMeshUriForLod(uri).Str(), ::tour::Aabb::empty())
                        .first->second;
                bounds.expand(a.mn);
                bounds.expand(a.mx);
                it->second.family = &bounds;
            }
        }
    }

    for (size_t ci = 0; ci < clusters.size(); ++ci) {
        const ::tour::WorldPage& cluster = *clusters[ci];
        LocalMaps& local = locals[ci];

        // --- Meshes (pool index order via forEachHandle) ---------------------
        std::vector<::tour::WorldPageStaticMeshHandle> meshHandles;
        {
            // const_cast: Pool::forEachHandle is non-const (historic). It does
            // not mutate when the functor only reads.
            const_cast<::tour::WorldPage&>(cluster).staticMeshes.forEachHandle(
                [&](::tour::WorldPageStaticMeshHandle h) { meshHandles.push_back(h); });
        }
        std::vector<std::string> meshUris;
        meshUris.reserve(meshHandles.size());
        for (uint32_t k = 0; k < meshHandles.size(); ++k) {
            const auto h = meshHandles[k];
            std::string uri = cluster.GetMeshUri(h).Str();
            if (uri.empty())
                uri = "<cluster-local>#mesh." + std::to_string(h.index());
            meshUris.push_back(uri);
            auto idIt = meshIdByUri.find(uri);
            if (idIt != meshIdByUri.end()) {
                local.mesh[h.index()] = idIt->second; // shared with a sibling scene
                continue;
            }
            const uint32_t pakId = static_cast<uint32_t>(meshIdByUri.size());
            meshIdByUri[uri] = pakId;
            local.mesh[h.index()] = pakId;

            const ::tour::StaticMesh* mesh =
                const_cast<::tour::WorldPage&>(cluster).staticMeshes.get(h);
            if (!mesh)
                return fail("stale mesh handle in pool");
            // Full vertex/index payloads only exist when the cluster was
            // imported with retained uploads (cooker path). ::tour::config::Runtime clusters
            // hold GPU-side allocations only and cannot be serialized.
            const ::tour::MeshData* upload = cluster.GetRetainedUpload(h);
            if (!upload)
                return fail(
                    "no retained upload for mesh: " + uri +
                    " (import with ::tour::WorldPage::SetRetainUploads(true) to cook paks)");

            std::vector<uint8_t> blob;
            PutStr(blob, uri);
            const ::tour::Geometry& g = mesh->geometry;
            // NOTE: the GPU-side allocation (VMA offsets, firstIndex/baseVertex)
            // is session-local and never stored. The source vertex/index arrays,
            // AABB/sphere and topology are persisted; the upload path rebuilds
            // GPU surfaces on load.
            PutU32(blob, static_cast<uint32_t>(upload->vertices.size()));
            PutU32(blob, static_cast<uint32_t>(upload->indices.size()));
            PutU32(blob, static_cast<uint32_t>(upload->surfaces.size()));
            for (const ::tour::Surface& s : upload->surfaces) {
                PutU32(blob, s.firstIndex);
                PutU32(blob, s.indexCount);
                PutI32(blob, s.baseVertex);
            }
            PutVec3(blob, upload->aabbMin);
            PutVec3(blob, upload->aabbMax);
            const float sphere = g.sphereRadius > 0.0f
                                     ? g.sphereRadius
                                     : SphereRadiusForAabb(upload->aabbMin, upload->aabbMax);
            PutF32(blob, sphere);
            PutU32(blob, static_cast<uint32_t>(g.topology));
            // LOD marker (instrumentation only; renderer ignores it).
            LodInfo lod;
            if (auto hit = cluster.GetMeshLod(uri))
                lod = *hit;
            else {
                lod.groupId = h.index();
                lod.triCount = static_cast<uint32_t>(upload->indices.size() / 3);
            }
            PutU32(blob, lod.groupId);
            PutU32(blob, lod.lodIndex);
            PutU32(blob, lod.candidateCount);
            PutF32(blob, lod.simplifyError);
            PutF32(blob, lod.screenThreshold);
            PutU32(blob, lod.triCount);
            PutF32(blob, lod.acmr);
            PutU32(blob, lod.shadowOnly ? 1u : 0u);
            // Lightmap chunk (cooked --lightmap; texCoord2 in the vertex
            // payload below carries the per-vertex CHART-LOCAL uvs + chartId,
            // and the per-chart atlas transforms follow here for the shader
            // unpack: atlasUv = chartUv * xform.xy + xform.zw).
            PutU32(blob, mesh->lmChunk);
            PutU32(blob, static_cast<uint32_t>(mesh->lmChartXforms.size()));
            for (const glm::vec4& xf : mesh->lmChartXforms) {
                PutF32(blob, xf.x);
                PutF32(blob, xf.y);
                PutF32(blob, xf.z);
                PutF32(blob, xf.w);
            }
            // Payload: PACKED SoA STREAMS (v5) — the exact GPU heap layout
            // (::tour::PackedVertexPosition[] + ::tour::PackedVertexShading[16B] +
            // ::tour::PackedVertexLightmap[8B, OPTIONAL] + u32[]), one layout marker +
            // blob-relative offsets. Stored UNCOMPRESSED (AddBlob flag below)
            // so the payload bytes are direct pak-image subspans and the
            // loader stages them with pure offset math (no AoS parse, no
            // per-vertex conversion, BulkCopyBuffer content = the pak image).
            // Marker 2 = the split lightmap stream (the 16-byte shading
            // repack); marker-1 blobs (the interleaved 24-byte shading)
            // fail closed on load — recook from zero per the no-conversion
            // policy.
            static_assert(sizeof(::tour::PackedVertexPosition) == 12,
                          "::tour::PackedVertexPosition layout changed");
            static_assert(sizeof(::tour::PackedVertexShading) == 16,
                          "::tour::PackedVertexShading layout changed");
            static_assert(sizeof(::tour::PackedVertexLightmap) == 8,
                          "::tour::PackedVertexLightmap layout changed");
            static_assert(sizeof(uint32_t) == 4, "index stream layout changed");
            std::vector<::tour::PackedVertexPosition> positions(upload->vertices.size());
            std::vector<::tour::PackedVertexShading> shading(upload->vertices.size());
            std::vector<::tour::PackedVertexLightmap> lightmap(upload->vertices.size());
            bool charted = false;
            for (size_t v = 0; v < upload->vertices.size(); ++v) {
                ::tour::PackMeshVertex(upload->vertices[v], positions[v], shading[v], lightmap[v]);
                if (upload->vertices[v].chartId != 0xFFFFFFFFu)
                    charted = true;
            }
            PutU32(blob, 2u); // layout: 2 = split lightmap stream (v5)
            // Align the stream start PAST the FOUR u64 offsets still to be
            // written below (+32) — blob.size() here is header + marker only.
            const uint64_t posOff = AlignUp16(blob.size() + 32);
            PutU64(blob, posOff);
            const uint64_t shadeOff =
                posOff + positions.size() * sizeof(::tour::PackedVertexPosition);
            PutU64(blob, shadeOff);
            // The OPTIONAL lightmap stream: its section exists only for
            // charted meshes (lmOff != 0); uncharted meshes store 0 and the
            // loader skips the lightmap carve entirely.
            const uint64_t lmOff =
                charted ? shadeOff + shading.size() * sizeof(::tour::PackedVertexShading) : 0;
            PutU64(blob, lmOff);
            const uint64_t idxOff =
                (charted ? lmOff : shadeOff + shading.size() * sizeof(::tour::PackedVertexShading));
            PutU64(blob, idxOff);
            {
                const size_t padA = size_t(posOff) - blob.size();
                blob.insert(blob.end(), padA, 0);
                blob.insert(blob.end(),
                            reinterpret_cast<const uint8_t*>(positions.data()),
                            reinterpret_cast<const uint8_t*>(positions.data()) +
                                positions.size() * sizeof(::tour::PackedVertexPosition));
                blob.insert(blob.end(),
                            reinterpret_cast<const uint8_t*>(shading.data()),
                            reinterpret_cast<const uint8_t*>(shading.data()) +
                                shading.size() * sizeof(::tour::PackedVertexShading));
                if (charted)
                    blob.insert(blob.end(),
                                reinterpret_cast<const uint8_t*>(lightmap.data()),
                                reinterpret_cast<const uint8_t*>(lightmap.data()) +
                                    lightmap.size() * sizeof(::tour::PackedVertexLightmap));
                blob.insert(blob.end(),
                            reinterpret_cast<const uint8_t*>(upload->indices.data()),
                            reinterpret_cast<const uint8_t*>(upload->indices.data()) +
                                upload->indices.size() * sizeof(uint32_t));
            }
            // Trailing meshlet section (v2; v1 blobs end here). Always written
            // (possibly count 0) so the layout is uniform for new paks.
            {
                CookedMeshlets cooked;
                if (auto hit = cluster.GetMeshMeshlets(uri))
                    cooked = *hit;
                PutU32(blob, static_cast<uint32_t>(cooked.meshlets.size()));
                for (const Meshlet& m : cooked.meshlets) {
                    PutU32(blob, m.vertexOffset);
                    PutU32(blob, m.vertexCount);
                    PutU32(blob, m.triangleOffset);
                    PutU32(blob, m.triangleCount);
                    PutVec3(blob, m.boundCenter);
                    PutF32(blob, m.boundRadius);
                    PutVec3(blob, m.coneApex);
                    PutVec3(blob, m.coneAxis);
                    PutF32(blob, m.coneCutoff);
                }
                PutU32(blob, static_cast<uint32_t>(cooked.vertices.size()));
                for (uint32_t v : cooked.vertices)
                    PutU32(blob, v);
                PutU32(blob, static_cast<uint32_t>(cooked.triangles.size()));
                blob.insert(blob.end(), cooked.triangles.begin(), cooked.triangles.end());
                PutU32(blob, cooked.maxLocalVertex);
                if (stats && !cooked.meshlets.empty()) {
                    stats->meshesWithMeshlets++;
                    stats->meshletCount += static_cast<uint32_t>(cooked.meshlets.size());
                    stats->meshletVerts.reserve(stats->meshletVerts.size() +
                                                cooked.meshlets.size());
                    stats->meshletTris.reserve(stats->meshletTris.size() + cooked.meshlets.size());
                    for (const Meshlet& m : cooked.meshlets) {
                        stats->meshletVerts.push_back(m.vertexCount);
                        stats->meshletTris.push_back(m.triangleCount);
                    }
                }
            }
            // Trailing skin-stream section (the Northlight data path): u32
            // count + count * 8 raw ::tour::PackedSkinInfluences bytes (mesh.h binding 2: RGBA8
            // joint ids + RGBA8 weights, top-4 normalized). ALWAYS written
            // (possibly count 0) so the layout is uniform; the LOAD side
            // accepts an absent section (pre-skin paks) as a static mesh.
            // The stream rides the retained upload (the import post pass
            // fills it - GltfToSceneImporter::BuildSkinData).
            {
                const ::tour::MeshData* up = cluster.GetRetainedUpload(h);
                const std::vector<::tour::PackedSkinInfluences>& skin =
                    up ? up->skin : kEmptySkinStream;
                PutU32(blob, static_cast<uint32_t>(skin.size()));
                if (!skin.empty())
                    blob.insert(blob.end(),
                                reinterpret_cast<const uint8_t*>(skin.data()),
                                reinterpret_cast<const uint8_t*>(skin.data()) +
                                    skin.size() * sizeof(::tour::PackedSkinInfluences));
            }
            // Trailing impostor-proxy section (sparse: only a small subset of
            // static meshes carry a baked six-view depth proxy). Written ONLY
            // when a proxy exists so pre-impostor paks load unchanged. Layout:
            // u32 posCount + posCount * 12 bytes (glm::vec3) + u32 idxCount +
            // idxCount * 4 bytes (u32). The proxy is positions-only (the BLAS
            // reads positions; it never raster-draws).
            if (!upload->impostorIndices.empty()) {
                static_assert(sizeof(glm::vec3) == 12, "impostor position layout drift");
                PutU32(blob, static_cast<uint32_t>(upload->impostorPositions.size()));
                if (!upload->impostorPositions.empty())
                    blob.insert(blob.end(),
                                reinterpret_cast<const uint8_t*>(upload->impostorPositions.data()),
                                reinterpret_cast<const uint8_t*>(upload->impostorPositions.data()) +
                                    upload->impostorPositions.size() * sizeof(glm::vec3));
                PutU32(blob, static_cast<uint32_t>(upload->impostorIndices.size()));
                blob.insert(blob.end(),
                            reinterpret_cast<const uint8_t*>(upload->impostorIndices.data()),
                            reinterpret_cast<const uint8_t*>(upload->impostorIndices.data()) +
                                upload->impostorIndices.size() * sizeof(uint32_t));
            }

            // v4 fast-load layout: packed-SoA mesh streams stored uncompressed
            // (direct pak-image subspans; see the payload section above).
            // Raises the pak version so older readers reject at Open.
            if (!writer.AddBlob(::tour::PakAssetKind::Mesh, uri, std::move(blob), true))
                return fail("invalid mesh uri: " + uri);
            // SMP8: the just-written blob joins the pak's mesh plan.
            planRecordMesh(uri);
        }

        // --- Materials ---------------------------------------------------------
        std::vector<::tour::WorldPageMaterialHandle> matHandles;
        const_cast<::tour::WorldPage&>(cluster).materials.forEachHandle(
            [&](::tour::WorldPageMaterialHandle h) { matHandles.push_back(h); });

        // Normal-slot texture URIs (see TexCookJob::forceLinear): collected
        // while the material blobs are written below, consumed by the texture
        // cook so a foreign sRGB normal KTX2 still lands on a linear BCn target.
        std::unordered_set<std::string> normalTexUris;

        // RHI texture index -> asset uri (materials store session-local RHI
        // indices; paks store VFS paths).
        std::unordered_map<uint32_t, std::string> rhiIndexToUri;
        for (const auto& [uri, rhi] : cluster.ListTextureUris())
            rhiIndexToUri[rhi.index()] = uri.Str();

        auto texUriForRhi = [&](int rhiIndex) -> std::string {
            if (rhiIndex < 0)
                return {};
            const auto it = rhiIndexToUri.find(static_cast<uint32_t>(rhiIndex));
            return it != rhiIndexToUri.end() ? it->second : std::string{};
        };

        for (uint32_t k = 0; k < matHandles.size(); ++k) {
            const auto h = matHandles[k];
            std::string uri = cluster.GetMaterialUri(h).Str();
            if (uri.empty())
                uri = "<cluster-local>#mat." + std::to_string(h.index());
            // Tour overrides mutate the material without changing the source URI.
            // Keep the mesh family shared, but isolate each world's material variants.
            const std::string key = cluster.independentWorldStem.empty()
                                        ? uri
                                        : cluster.independentWorldStem + "/" + uri;
            auto idIt = matIdByUri.find(key);
            if (idIt != matIdByUri.end()) {
                local.mat[h.index()] = idIt->second;
                continue;
            }
            const uint32_t pakId = static_cast<uint32_t>(matIdByUri.size());
            matIdByUri[key] = pakId;
            local.mat[h.index()] = pakId;

            const ::tour::Material* mat = const_cast<::tour::WorldPage&>(cluster).materials.get(h);
            if (!mat)
                return fail("stale material handle in pool");

            std::vector<uint8_t> blob;
            PutStr(blob, uri);
            static_assert(sizeof(::tour::MaterialValues) == 128,
                          "::tour::MaterialValues layout changed");
            const uint8_t* mv = reinterpret_cast<const uint8_t*>(&mat->values);
            blob.insert(blob.end(), mv, mv + sizeof(::tour::MaterialValues));
            PutU32(blob, static_cast<uint32_t>(mat->shadingModel));
            PutU32(blob, static_cast<uint32_t>(mat->alphaMode));
            PutF32(blob, mat->alphaCutoff);
            PutU32(blob, mat->doubleSided ? 1u : 0u);
            PutStr(blob, texUriForRhi(mat->values.textures[0]));  // baseColor
            PutStr(blob, texUriForRhi(mat->values.textures[1]));  // metallicRoughness
            PutStr(blob, texUriForRhi(mat->values.textures[2]));  // normal
            PutStr(blob, texUriForRhi(mat->values.textures[3]));  // occlusion
            PutStr(blob, texUriForRhi(mat->values.textures2[0])); // emissive
            {
                const std::string normalUri = texUriForRhi(mat->values.textures[2]);
                if (!normalUri.empty())
                    normalTexUris.insert(normalUri);
            }
            // Trailing field (appended after the texture URIs so older
            // readers stop cleanly before it; pre-flag paks read as casting).
            PutU32(blob, mat->castsShadows ? 1u : 0u);
            // Trailing shader-LOD policy (see ::tour::ShaderLodPolicy): per-material
            // far-level shading program. Same convention — appended last.
            PutU32(blob, mat->shaderLod.allowFarVertexLit ? 1u : 0u);
            // Trailing far-quality spec (see ::tour::ShaderLodQuality): the quality
            // switches for farthest levels that stay on the lit program.
            PutU32(blob, mat->shaderLod.farQuality.specular ? 1u : 0u);
            PutU32(blob, mat->shaderLod.farQuality.normalMap ? 1u : 0u);
            // Optional trailing cavity texture URI. Older cooked material
            // blobs have no such trailer; the reader treats it as unbound.
            // Never serialize a session-local RHI index as a portable slot.
            PutStr(blob, texUriForRhi(mat->values.textures2[1]));

            if (!writer.AddBlob(::tour::PakAssetKind::Material, key, std::move(blob)))
                return fail("invalid material uri: " + uri);
        }

        // --- Textures (embedded .ktx2) ------------------------------------------
        // Two phases: collect the (uri, sampler, source) list serially (dedup
        // + validation order stays stable), then cook every payload — ktx
        // parse, Basis -> per-semantic BCn pre-transcode (see CookTexturePayload),
        // tail digest, blob build — on a worker pool (transcode is the dominant
        // cook cost), then append blobs in uri order so paks stay deterministic.
        std::vector<TexCookJob> texCooks;
        for (const auto& [uri, rhi] : cluster.ListTextureUris()) {
            (void)rhi;
            // TextureBlob TOC path = the file part (VFS path) so ::tour::PakBackend can
            // serve the .ktx2 bytes through the VFS overlay.
            const std::string filePart = AssetFilePart(uri);
            if (textureExcluded(filePart)) {
                // Owned by a dependency pak: no blob here, the material's
                // ref resolves cross-pak at runtime.
                continue;
            }
            if (!texturesDone.insert(uri.Str()).second)
                continue; // shared with a sibling scene
            const std::vector<uint8_t>* src = cluster.GetTextureSource(uri);
            if (!src || src->empty())
                return fail("missing embedded .ktx2 source for texture: " + uri.Str() +
                            " (importer must stash source bytes via SetTextureSource)");
            TextureSamplerDesc samp;
            if (auto hit = cluster.GetTextureSampler(uri))
                samp = *hit;
            if (filePart.empty())
                return fail("texture uri has no VFS file part: " + uri.Str());
            texCooks.push_back(
                TexCookJob{uri.Str(), filePart, samp, src, normalTexUris.count(uri.Str()) != 0});
        }
        {
            ThreadPool texPool;
            std::vector<std::future<TexCookResult>> texFuts;
            texFuts.reserve(texCooks.size());
            for (const TexCookJob& job : texCooks) {
                texFuts.push_back(texPool.enqueue([&job] { return CookTexturePayload(job); }));
            }
            for (size_t i = 0; i < texFuts.size(); ++i) {
                TexCookResult res = texFuts[i].get();
                if (!res.error.empty())
                    return fail(res.error);
                textureBytes += res.srcBytes;
                if (res.digested && stats)
                    stats->digestedTextures++;
                // Digested payloads stay uncompressed (tail-range direct
                // addressing into the pak image); legacy payloads follow the
                // writer's compression setting as before.
                if (!writer.AddBlob(::tour::PakAssetKind::Texture,
                                    res.filePart,
                                    std::move(res.blob),
                                    res.digested))
                    return fail("invalid texture path: " + res.filePart);
            }
        }

        // --- Lights (one blob per cooked light, URI-keyed like meshes) --------
        std::vector<::tour::WorldPageLightHandle> lightHandles;
        const_cast<::tour::WorldPage&>(cluster).lights.forEachHandle(
            [&](::tour::WorldPageLightHandle h) { lightHandles.push_back(h); });
        for (uint32_t k = 0; k < lightHandles.size(); ++k) {
            const auto h = lightHandles[k];
            std::string uri = cluster.GetLightUri(h).Str();
            if (uri.empty())
                uri = "<cluster-local>#light." + std::to_string(h.index());
            if (!cluster.independentWorldStem.empty())
                uri = cluster.independentWorldStem + "/" + uri;
            auto idIt = lightIdByUri.find(uri);
            if (idIt != lightIdByUri.end()) {
                local.light[h.index()] = idIt->second;
                continue;
            }
            const uint32_t pakId = static_cast<uint32_t>(lightIdByUri.size());
            lightIdByUri[uri] = pakId;
            local.light[h.index()] = pakId;

            const ::tour::SceneLight* l = const_cast<::tour::WorldPage&>(cluster).lights.get(h);
            if (!l)
                return fail("stale light handle in pool");

            std::vector<uint8_t> blob;
            PutStr(blob, uri);
            PutU32(blob, static_cast<uint32_t>(l->type));
            PutVec3(blob, l->color);
            PutF32(blob, l->intensity);
            PutF32(blob, l->range);
            PutF32(blob, l->innerConeAngle);
            PutF32(blob, l->outerConeAngle);
            PutStr(blob, l->name);
            // Trailing flags section (v5 light blobs; v4 blobs end after the
            // name and readers default to 0 — see the read side).
            PutU32(blob, l->flags);
            // Trailing gobo/function section (v6): the spot cookie URI +
            // the procedural light function (type/speed/scale). Old readers
            // fail v6 blobs on the trailing-bytes check (see the read side)
            // — the sanctioned break.
            PutStr(blob, l->cookieUri);
            PutU32(blob, l->functionType);
            PutF32(blob, l->functionSpeed);
            PutF32(blob, l->functionScale);
            PutU32(blob, l->layerMask);

            if (!writer.AddBlob(::tour::PakAssetKind::Light, uri, std::move(blob)))
                return fail("invalid light uri: " + uri);
        }

        // --- Cameras (one blob per authored camera, URI-keyed like lights) --
        std::vector<::tour::WorldPageCameraHandle> cameraHandles;
        {
            // const_cast: Pool::forEachHandle is non-const (historic). It does
            // not mutate when the functor only reads.
            const_cast<::tour::WorldPage&>(cluster).cameras.forEachHandle(
                [&](::tour::WorldPageCameraHandle h) { cameraHandles.push_back(h); });
        }
        for (uint32_t k = 0; k < cameraHandles.size(); ++k) {
            const auto h = cameraHandles[k];
            std::string uri = cluster.GetCameraUri(h).Str();
            if (uri.empty())
                uri = "<cluster-local>#camera." + std::to_string(h.index());
            if (!cluster.independentWorldStem.empty())
                uri = cluster.independentWorldStem + "/" + uri;
            auto idIt = camIdByUri.find(uri);
            if (idIt != camIdByUri.end()) {
                local.camera[h.index()] = idIt->second;
                continue;
            }
            const uint32_t pakId = static_cast<uint32_t>(camIdByUri.size());
            camIdByUri[uri] = pakId;
            local.camera[h.index()] = pakId;

            const ::tour::SceneCamera* c = const_cast<::tour::WorldPage&>(cluster).cameras.get(h);
            if (!c)
                return fail("stale camera handle in pool");

            std::vector<uint8_t> blob;
            PutStr(blob, uri);
            // Projection tag 2 carries a physical perspective lens.
            if (c->physical() && !c->lens.valid())
                return fail("invalid physical lens: " + uri);
            PutU32(blob, c->physical() ? 2u : static_cast<uint32_t>(c->projection));
            PutF32(blob, c->fovYDeg);
            PutF32(blob, c->orthoHalfH);
            PutF32(blob, c->nearClip);
            PutF32(blob, c->farClip);
            PutStr(blob, c->name);
            if (c->physical())
                for (const auto& p : tour::kLensProperties)
                    PutF32(blob, c->lens.*p.member);

            if (!writer.AddBlob(::tour::PakAssetKind::Camera, uri, std::move(blob)))
                return fail("invalid camera uri: " + uri);
        }

        // --- Decals (one blob per authored/runtime decal, URI-keyed like
        // lights). The look only — the shape rides the node transform and
        // travels in the Scene blob's decal links section (see below).
        {
            std::vector<::tour::WorldPageDecalHandle> decalHandles;
            // constcast: Pool::forEachHandle is non-const (historic).
            const_cast<::tour::WorldPage&>(cluster).decals.forEachHandle(
                [&](::tour::WorldPageDecalHandle h) { decalHandles.push_back(h); });
            for (uint32_t k = 0; k < decalHandles.size(); ++k) {
                const auto h = decalHandles[k];
                std::string uri = cluster.GetDecalUri(h).Str();
                if (uri.empty())
                    uri = "<cluster-local>#decal." + std::to_string(h.index());
                if (!cluster.independentWorldStem.empty())
                    uri = cluster.independentWorldStem + "/" + uri;
                auto idIt = decalIdByUri.find(uri);
                if (idIt != decalIdByUri.end()) {
                    local.decal[h.index()] = idIt->second;
                    continue;
                }
                const uint32_t pakId = static_cast<uint32_t>(decalIdByUri.size());
                decalIdByUri[uri] = pakId;
                local.decal[h.index()] = pakId;

                const ::tour::SceneDecal* d = const_cast<::tour::WorldPage&>(cluster).decals.get(h);
                if (!d)
                    return fail("stale decal handle in pool");

                std::vector<uint8_t> blob;
                PutStr(blob, uri);
                PutStr(blob, d->albedoUri);
                PutStr(blob, d->normalUri);
                PutVec3(blob, d->tint);
                PutF32(blob, d->opacity);
                PutF32(blob, d->normalStrength);
                PutF32(blob, d->roughnessTarget);
                PutF32(blob, d->metalTarget);
                PutF32(blob, d->depthFadeStart);
                PutU32(blob, d->seed);
                PutStr(blob, d->name);

                if (!writer.AddBlob(::tour::PakAssetKind::Decal, uri, std::move(blob)))
                    return fail("invalid decal uri: " + uri);
            }
        }

        // --- Scene ---------------------------------------------------------------
        {
            const ::tour::TransformHierarchy& scene = cluster.m_hierarchy;
            const auto exportView = tour::BuildStaticExportHierarchy(scene);
            std::vector<uint8_t> blob;
            // NodeLinks (20 B) + local matrix (64 B) are mandatory for every
            // live node. Reserve the known lower bound before any PutU32
            // writes, avoiding repeated large-vector reallocations.
            const size_t expectedNodes = size_t(::tour::LiveNodeCount(scene));
            if (expectedNodes <= (std::numeric_limits<size_t>::max() - 4) / 84)
                blob.reserve(4 + expectedNodes * 84);
            // Epoch 6b: the cooked scene stays DENSE (the locked decision —
            // a cooked scene needs no free list). Live slots compact in
            // ASCENDING slot order, which is byte-identical to the pre-6b
            // writer for a never-deleted scene (and for the cook paths that
            // DO delete — static-merge source retirement — ascending-slot
            // compacts exactly like the old stable_partition erase did).
            const std::vector<uint32_t> slotToDense = ::tour::BuildSlotToDenseMap(scene);
            const uint32_t nodeCount = ::tour::LiveNodeCount(scene);
            const auto denseLink = [&slotToDense](int link) -> int32_t {
                if (link < 0 || size_t(link) >= slotToDense.size())
                    return -1;
                const uint32_t d = slotToDense[size_t(link)];
                return (d != UINT32_MAX) ? int32_t(d) : -1;
            };
            PutU32(blob, nodeCount);
            for (uint32_t s = 0; s < scene.hierarchy.size(); ++s) {
                if (slotToDense[s] == UINT32_MAX)
                    continue;
                const NodeLinks& h = exportView.hierarchy[s];
                PutI32(blob, denseLink(h.parent));
                PutI32(blob, denseLink(h.firstChild));
                PutI32(blob, denseLink(h.nextSibling));
                PutI32(blob, denseLink(h.lastSibling));
                PutI32(blob, h.level);
            }
            for (uint32_t s = 0; s < scene.hierarchy.size(); ++s) {
                if (slotToDense[s] == UINT32_MAX)
                    continue;
                const float* p = glm::value_ptr(exportView.transforms[s]);
                for (int i = 0; i < 16; ++i)
                    PutF32(blob, p[i]);
            }
            // Typed tables (meshes/materials): rows reference pool handle
            // indices; translate to pak-local ids. Sorted by (dense) node
            // for byte-stable paks (the table itself is unordered). A row
            // on a retired slot cannot exist through the mutators — fail
            // loudly if one does (this is a validated format).
            {
                std::vector<const ::tour::MeshRow*> meshRows;
                meshRows.reserve(scene.tables.meshes.size());
                for (const ::tour::MeshRow& row : scene.tables.meshes) {
                    if (row.node >= slotToDense.size() || slotToDense[row.node] == UINT32_MAX)
                        return fail("scene mesh row references retired node slot " +
                                    std::to_string(row.node));
                    meshRows.push_back(&row);
                }
                std::sort(meshRows.begin(),
                          meshRows.end(),
                          [&](const ::tour::MeshRow* a, const ::tour::MeshRow* b) {
                              return slotToDense[a->node] < slotToDense[b->node];
                          });
                PutU32(blob, static_cast<uint32_t>(meshRows.size()));
                for (const ::tour::MeshRow* row : meshRows) {
                    const auto it = local.mesh.find(row->mesh);
                    if (it == local.mesh.end())
                        return fail("scene references unknown mesh pool index " +
                                    std::to_string(row->mesh));
                    PutU32(blob, slotToDense[row->node]);
                    PutU32(blob, it->second);
                }
            }
            // The scene's aggregate WORLD AABB (the WORLD MANIFEST's
            // camera-distance input): union over EVERY mesh row's world
            // AABB (base-mesh local AABB x the node's global transform),
            // not just the static-cull subset.
            ::tour::Aabb sceneBounds = ::tour::Aabb::empty();
            for (const ::tour::MeshRow& row : scene.tables.meshes) {
                if (row.node >= scene.globalTransform.size())
                    continue;
                const auto uriIt = bvhUriByPoolIndex[ci].find(row.mesh);
                if (uriIt == bvhUriByPoolIndex[ci].end())
                    continue;
                const auto aIt = bvhAabbByUri.find(uriIt->second);
                if (aIt == bvhAabbByUri.end())
                    continue;
                const glm::vec3& mn = aIt->second.mn;
                const glm::vec3& mx = aIt->second.mx;
                const glm::mat4& model = scene.globalTransform[row.node];
                const glm::vec3 corners[8] = {
                    {mn.x, mn.y, mn.z},
                    {mn.x, mn.y, mx.z},
                    {mn.x, mx.y, mn.z},
                    {mn.x, mx.y, mx.z},
                    {mx.x, mn.y, mn.z},
                    {mx.x, mn.y, mx.z},
                    {mx.x, mx.y, mn.z},
                    {mx.x, mx.y, mx.z},
                };
                for (const glm::vec3& c : corners)
                    sceneBounds.expand(glm::vec3(model * glm::vec4(c, 1.0f)));
            }
            {
                std::vector<const ::tour::MaterialRow*> matRows;
                matRows.reserve(scene.tables.materials.size());
                for (const ::tour::MaterialRow& row : scene.tables.materials) {
                    if (row.node >= slotToDense.size() || slotToDense[row.node] == UINT32_MAX)
                        return fail("scene material row references retired node slot " +
                                    std::to_string(row.node));
                    matRows.push_back(&row);
                }
                std::sort(matRows.begin(),
                          matRows.end(),
                          [&](const ::tour::MaterialRow* a, const ::tour::MaterialRow* b) {
                              return slotToDense[a->node] < slotToDense[b->node];
                          });
                PutU32(blob, static_cast<uint32_t>(matRows.size()));
                for (const ::tour::MaterialRow* row : matRows) {
                    const auto it = local.mat.find(row->material);
                    if (it == local.mat.end())
                        return fail("scene references unknown material pool index " +
                                    std::to_string(row->material));
                    PutU32(blob, slotToDense[row->node]);
                    PutU32(blob, it->second);
                }
            }
            // Node names: STRIPPED from the cooked blob (zero-count sections).
            // The names' home is the .tour - node names are AUTHORING-ONLY
            // data (no renderer/audio/app runtime consumer exists; the cooked
            // skeleton binds joints by node id + inverse binds, no names), and
            // a flat stress grid's ~1M names were a THIRD of the pak's bytes
            // plus a million dead heap strings at load. The sections stay in
            // the format as zero counts (old readers parse clean; the runtime
            // load-skip flag covers old paks that still carry names). The
            // scene NAME and MATERIAL names stay - the identity lane and
            // diagnostics consume those.
            PutU32(blob, 0); // namePairCount
            PutU32(blob, 0); // nodeNames table
            PutU32(blob, static_cast<uint32_t>(scene.materialNames.size()));
            for (const auto& n : scene.materialNames)
                PutStr(blob, n);
            // Per-node byte section writer (the flag tables): live slots
            // only, compacted through the map; a short/missing source table
            // writes zeros (the "missing == default" read contract). The
            // section COUNT is always the dense node count.
            const auto putFlagBytes =
                [&blob, &scene, &slotToDense, nodeCount](const std::vector<uint8_t>& flags) {
                    PutU32(blob, nodeCount);
                    if (flags.size() == scene.hierarchy.size()) {
                        for (uint32_t s = 0; s < scene.hierarchy.size(); ++s)
                            if (slotToDense[s] != UINT32_MAX)
                                blob.push_back(flags[s]);
                    } else {
                        blob.insert(blob.end(), nodeCount, 0);
                    }
                };
            // Trailing static-subtree section (v2; v1 blobs end here).
            {
                putFlagBytes(exportView.staticRoots);
                if (stats) {
                    for (uint32_t s = 0; s < scene.hierarchy.size(); ++s)
                        if (slotToDense[s] != UINT32_MAX && s < exportView.staticRoots.size() &&
                            exportView.staticRoots[s])
                            stats->staticRoots++;
                }
            }
            // Trailing lightmap-exclusion section (v3; v2 blobs end above).
            // All-zero when nothing is excluded; v2 readers reject v3 blobs
            // (trailing-bytes check) — App/Editor ship together, so paks and
            // readers always move in lockstep.
            {
                putFlagBytes(scene.noLightmap);
            }
            // Trailing cooked-lights section (v4; v3 blobs end above).
            // Definitions are ::tour::PakAssetKind::Light blobs; this section carries
            // only the node links as (node, lightPakId) pairs in node order —
            // the same pak-id indirection meshPairs/matPairs use. Always
            // written (possibly empty) so the layout is uniform; v3 paks end
            // after the lightmap section (no lights).
            {
                std::vector<const ::tour::LightRow*> lightRows;
                lightRows.reserve(scene.tables.lights.size());
                for (const ::tour::LightRow& row : scene.tables.lights) {
                    if (row.node >= slotToDense.size() || slotToDense[row.node] == UINT32_MAX)
                        return fail("scene light row references retired node slot " +
                                    std::to_string(row.node));
                    lightRows.push_back(&row);
                }
                std::sort(lightRows.begin(),
                          lightRows.end(),
                          [&](const ::tour::LightRow* a, const ::tour::LightRow* b) {
                              return slotToDense[a->node] < slotToDense[b->node];
                          });
                PutU32(blob, static_cast<uint32_t>(lightRows.size()));
                for (const ::tour::LightRow* row : lightRows) {
                    const auto it = local.light.find(row->light);
                    if (it == local.light.end())
                        return fail("scene references unknown light pool index " +
                                    std::to_string(row->light));
                    PutU32(blob, slotToDense[row->node]);
                    PutU32(blob, it->second);
                }
            }
            // Trailing scene-name section (v5; v4 blobs end after the lights
            // section with an exact-end check — see the read side). Always
            // written (possibly empty) so the layout is uniform; discovery
            // (ListPakScenes) reads it without building a cluster.
            PutStr(blob, ci < sceneNames.size() ? sceneNames[ci] : std::string{});
            // Per-node dither-on-closeup section (v6; v5 blobs end after the
            // name). All-zero when unused; missing == off on read.
            {
                putFlagBytes(exportView.ditherCloseup);
            }
            // Per-node visibility section (v7; v6 blobs end after dither).
            // hidden flags (1 = hidden subtree root); all-zero == visible.
            // Missing == visible on read.
            {
                putFlagBytes(scene.hidden);
            }
            // Per-node camera links (v8; v7 blobs end after visibility).
            // Definitions are ::tour::PakAssetKind::Camera blobs; this section
            // carries only the node links as (node, camPakId) pairs in node
            // order — the same pak-id indirection the lights section uses.
            // Always written (possibly empty) so the layout is uniform.
            {
                std::vector<const ::tour::CameraRow*> camRows;
                camRows.reserve(scene.tables.cameras.size());
                for (const ::tour::CameraRow& row : scene.tables.cameras) {
                    if (row.node >= slotToDense.size() || slotToDense[row.node] == UINT32_MAX)
                        return fail("scene camera row references retired node slot " +
                                    std::to_string(row.node));
                    camRows.push_back(&row);
                }
                std::sort(camRows.begin(),
                          camRows.end(),
                          [&](const ::tour::CameraRow* a, const ::tour::CameraRow* b) {
                              return slotToDense[a->node] < slotToDense[b->node];
                          });
                PutU32(blob, static_cast<uint32_t>(camRows.size()));
                for (const ::tour::CameraRow* row : camRows) {
                    const auto it = local.camera.find(row->camera);
                    if (it == local.camera.end())
                        return fail("scene references unknown camera pool index " +
                                    std::to_string(row->camera));
                    PutU32(blob, slotToDense[row->node]);
                    PutU32(blob, it->second);
                }
            }
            // Authored environment (v9; v8 blobs end after the camera links).
            // u32 authored flag + resolved-look record + default-block record
            // + per-node blocks (u32 count + node-ordered (node, record)
            // pairs). Always written so the layout is uniform; old readers
            // fail the trailing-bytes check on v9 blobs (same contract as
            // the v6/v7/v8 additions).
            {
                PutU32(blob, scene.envAuthored ? 1u : 0u);
                PutSceneEnv(blob, scene.environment);
                PutSceneEnv(blob, scene.defaultEnvironment);
                std::vector<std::pair<uint32_t, const ::tour::EnvRow*>> envRows;
                envRows.reserve(scene.tables.envs.size());
                for (const ::tour::EnvRow& row : scene.tables.envs) {
                    if (row.node >= slotToDense.size() || slotToDense[row.node] == UINT32_MAX)
                        return fail("scene env row references retired node slot " +
                                    std::to_string(row.node));
                    envRows.emplace_back(slotToDense[row.node], &row);
                }
                std::sort(envRows.begin(), envRows.end(), [](const auto& a, const auto& b) {
                    return a.first < b.first;
                });
                PutU32(blob, static_cast<uint32_t>(envRows.size()));
                for (const auto& [node, row] : envRows) {
                    PutU32(blob, node);
                    PutSceneEnv(blob, row->environment);
                }
            }
            // Render settings (the postfx look — see ::tour::SceneRenderSettings):
            // u32 authored flag + ONE record (the look is scene-global,
            // never per-node). Always written so the layout is uniform; old
            // readers fail the trailing-bytes check (the sanctioned break).
            {
                PutU32(blob, scene.hasRenderSettings ? 1u : 0u);
                PutSceneRenderSettings(blob, scene.renderSettings);
            }
            // Default camera (v10; v9 blobs end after the env section): the
            // authored camera node the runtime ::tour::App spawns at (world settings'
            // typed camera.default field — see ::tour::TransformHierarchy::defaultCameraNode).
            // One u32 node id, cluster-DENSE through the map (UINT32_MAX =
            // none). Always written so the layout is uniform; old readers
            // fail the trailing-bytes check on v10 blobs (the sanctioned
            // break — no conversions).
            {
                PutU32(blob,
                       (scene.defaultCameraNode < slotToDense.size())
                           ? slotToDense[scene.defaultCameraNode]
                           : UINT32_MAX);
            }
            // Per-node decal links (v11; v10 blobs end after the default
            // camera). Definitions are ::tour::PakAssetKind::Decal blobs; this
            // section carries only the node links as (node, decalPakId)
            // pairs in node order — the same pak-id indirection the lights/
            // cameras sections use. Always written (possibly empty) so the
            // layout is uniform.
            {
                std::vector<const ::tour::DecalRow*> decalRows;
                decalRows.reserve(scene.tables.decals.size());
                for (const ::tour::DecalRow& row : scene.tables.decals) {
                    if (row.node >= slotToDense.size() || slotToDense[row.node] == UINT32_MAX)
                        return fail("scene decal row references retired node slot " +
                                    std::to_string(row.node));
                    decalRows.push_back(&row);
                }
                std::sort(decalRows.begin(),
                          decalRows.end(),
                          [&](const ::tour::DecalRow* a, const ::tour::DecalRow* b) {
                              return slotToDense[a->node] < slotToDense[b->node];
                          });
                PutU32(blob, static_cast<uint32_t>(decalRows.size()));
                for (const ::tour::DecalRow* row : decalRows) {
                    const auto it = local.decal.find(row->decal);
                    if (it == local.decal.end())
                        return fail("scene references unknown decal pool index " +
                                    std::to_string(row->decal));
                    PutU32(blob, slotToDense[row->node]);
                    PutU32(blob, it->second);
                }
            }
            // Active environment (v12; v11 blobs end after the decal links):
            // the selected env block node (see ::tour::TransformHierarchy::activeEnvironment). One
            // u32 node id, cluster-DENSE through the map (UINT32_MAX = none,
            // the default block renders). Always written so the layout is
            // uniform; old readers fail the trailing-bytes check on v12 blobs
            // (the sanctioned break — no conversions).
            {
                PutU32(blob,
                       (scene.activeEnvironment < slotToDense.size())
                           ? slotToDense[scene.activeEnvironment]
                           : UINT32_MAX);
            }
            // Env-volume settings (v13; v12 blobs end after the active
            // environment): node-ordered (node, mask, priority, weight,
            // radius, enabled-as-u32) rows. Always written (possibly empty)
            // so the layout is uniform; old readers fail the trailing-bytes
            // check on v13 blobs (the sanctioned break - no conversions).
            {
                std::vector<std::pair<uint32_t, const ::tour::EnvVolumeRow*>> volRows;
                volRows.reserve(scene.tables.envVolumes.size());
                for (const ::tour::EnvVolumeRow& row : scene.tables.envVolumes) {
                    if (row.node >= slotToDense.size() || slotToDense[row.node] == UINT32_MAX)
                        return fail("scene env-volume row references retired node slot " +
                                    std::to_string(row.node));
                    volRows.emplace_back(slotToDense[row.node], &row);
                }
                std::sort(volRows.begin(), volRows.end(), [](const auto& a, const auto& b) {
                    return a.first < b.first;
                });
                PutU32(blob, static_cast<uint32_t>(volRows.size()));
                for (const auto& [node, row] : volRows) {
                    PutU32(blob, node);
                    PutU32(blob, row->volume.infMask);
                    PutF32(blob, row->volume.priority);
                    PutF32(blob, row->volume.blendWeight);
                    PutF32(blob, row->volume.blendRadius);
                    PutU32(blob, row->volume.enabled ? 1u : 0u);
                }
            }
            // ::tour::WorldPage skeleton (v14; v13 blobs end after the env-volume
            // settings): u32 hasSkeleton + (u32 jointCount + cluster node id
            // per joint + 16 floats per inverseBind + u32 root). Always
            // written (possibly hasSkeleton 0) so the layout is uniform; the
            // LOAD side accepts an absent section (pre-skin paks) as no
            // skeleton. The Skeleton's joint table is what the per-mesh
            // ::tour::PackedSkinInfluences streams (the mesh blob's trailing skin section)
            // index. Joint ids + root are cluster node SLOTS — they go
            // through the compaction map like every other node reference
            // (a joint on a retired slot fails the cook loudly: a skinned
            // cluster must keep its joint nodes).
            {
                PutU32(blob, cluster.hasSkeleton ? 1u : 0u);
                if (cluster.hasSkeleton) {
                    const tour::Skeleton& sk = cluster.skeleton;
                    for (uint32_t j : sk.joints)
                        if (j >= slotToDense.size() || slotToDense[j] == UINT32_MAX)
                            return fail("cluster skeleton joint references retired node slot " +
                                        std::to_string(j));
                    PutU32(blob, static_cast<uint32_t>(sk.joints.size()));
                    for (uint32_t j : sk.joints)
                        PutU32(blob, slotToDense[j]);
                    for (const glm::mat4& m : sk.inverseBind) {
                        for (int c = 0; c < 4; ++c)
                            for (int r = 0; r < 4; ++r)
                                PutF32(blob, m[c][r]);
                    }
                    if (sk.root >= slotToDense.size() || slotToDense[sk.root] == UINT32_MAX)
                        return fail("cluster skeleton root references retired node slot " +
                                    std::to_string(sk.root));
                    PutU32(blob, slotToDense[sk.root]);
                }
            }
            // Analytic env-zone master switch (v15; v14 blobs end after the
            // skeleton): one u32 (1 = zones evaluate). Always written so the
            // layout is uniform; old readers fail the trailing-bytes check on
            // v15 blobs (the sanctioned break - no conversions). The LOAD
            // side treats an absent section as the default ON.
            {
                PutU32(blob, scene.envZonesEnabled ? 1u : 0u);
            }
            // Explicit animation references (v16; v15 blobs end after the
            // env-zone flag): the scene's recorded .tourAnim clip VFS paths
            // (::tour::TransformHierarchy::animClipRefs — the self-contained anim pipeline; the
            // pak cooker stamps them + embeds the clip blobs at the same
            // paths). u32 count + PutStr each, always written (possibly
            // empty) so the layout is uniform; the LOAD side treats an
            // absent section as no refs (pre-v16 paks).
            {
                PutU32(blob, static_cast<uint32_t>(scene.animClipRefs.size()));
                for (const std::string& ref : scene.animClipRefs)
                    PutStr(blob, ref);
            }
            // Per-node volumetric-shadow caster section (v17; v16 blobs end
            // after the anim refs): u32 count + count bytes (the
            // castsVolumetricShadow self flags - the coarse fog tile's caster
            // marks, see ::tour::TransformHierarchy::castsVolumetricShadow). All-zero when unused;
            // missing == off on read (pre-v17 paks).
            {
                putFlagBytes(scene.castsVolumetricShadow);
            }
            // Per-node audio sources (v18; v17 blobs end after the
            // volumetric casters): u32 rowCount + (denseNode, volume,
            // flags, minDist, maxDist, soundCount, per-sound (u64 soundId,
            // f32 gain, u32 loop)) rows — the cooked emitter association.
            // Sounds serialize as STABLE CONTENT IDS (0x4xxx — the
            // appmanifest's [ids] join), never paths: soundIdOf resolves
            // the authored assetPath (the empty-map / unresolved contract
            // is on the lambda above). The slot NAME stays authoring-side
            // (tour metadata — the runtime addresses sounds by id).
            // Always written (possibly zero rows) so the layout is uniform;
            // old readers fail the trailing-bytes check on v18 blobs (the
            // sanctioned break - no conversions).
            {
                std::vector<const ::tour::AudioSourceRow*> audioRows;
                audioRows.reserve(scene.tables.audioSources.size());
                for (const ::tour::AudioSourceRow& row : scene.tables.audioSources) {
                    if (row.node >= slotToDense.size() || slotToDense[row.node] == UINT32_MAX)
                        return fail("scene audio-source row references"
                                    " retired node slot " +
                                    std::to_string(row.node));
                    audioRows.push_back(&row);
                }
                std::sort(audioRows.begin(),
                          audioRows.end(),
                          [&](const ::tour::AudioSourceRow* a, const ::tour::AudioSourceRow* b) {
                              return slotToDense[a->node] < slotToDense[b->node];
                          });
                PutU32(blob, static_cast<uint32_t>(audioRows.size()));
                for (const ::tour::AudioSourceRow* row : audioRows) {
                    PutU32(blob, slotToDense[row->node]);
                    PutF32(blob, row->source.volume);
                    PutU32(blob,
                           (row->source.spatial ? 1u : 0u) | (row->source.playOnLoad ? 2u : 0u) |
                               (row->source.proximity ? 4u : 0u) |
                               (row->source.placement
                                    ? (row->source.placement->program.empty() ? 16u : 8u)
                                    : 0u));
                    PutF32(blob, row->source.minDistance);
                    PutF32(blob, row->source.maxDistance);
                    PutU32(blob, static_cast<uint32_t>(row->source.sounds.size()));
                    for (const ::tour::AudioSoundRef& s : row->source.sounds) {
                        uint64_t id = s.soundId;
                        if (id == 0 && !s.assetPath.empty()) {
                            id = soundIdOf(s.assetPath);
                            if (id == 0 && (soundIdCount != 0 || row->source.proximity))
                                return fail("the audio source's sound '" + s.name + "' (" +
                                            s.assetPath +
                                            ") has no content id — the asset is"
                                            " not in the project registry (add the"
                                            " .wav to the recipe / rebuild the"
                                            " project ids)");
                        }
                        PutU64(blob, id);
                        PutF32(blob, s.gain);
                        PutU32(blob, s.loop ? 1u : 0u);
                    }
                    if (const auto& layer = row->source.placement) {
                        if (!row->source.proximity || row->source.sounds.size() != 1)
                            return fail("invalid placement audio binding");
                        if (!layer->program.empty()) {
                            PutStr(blob, layer->program);
                        } else {
                            if (layer->positions.size() > 512)
                                return fail("oversized static audio layer");
                            PutU32(blob, static_cast<uint32_t>(layer->positions.size()));
                            for (auto v : layer->positions)
                                PutVec3(blob, v);
                        }
                    }
                }
                if (stats)
                    stats->audioSources += static_cast<uint32_t>(audioRows.size());
            }

            // v19 PROJECT-DEFINED SCHEMA ASSOCIATIONS (node_schema.h):
            // u32 rowCount + per row (denseNode, u32 schemaId, u32
            // valueByteCount, the cooked value bytes), node-sorted. ALWAYS
            // written (possibly zero rows) so the layout is uniform for
            // new paks; old readers fail new blobs at the trailing-bytes
            // check (the sanctioned break). The schema LAYOUTS ride the
            // pak-level "#schemas" registry blob below.
            {
                std::vector<const ::tour::SchemaAssocRow*> assocRows;
                for (const ::tour::SchemaAssocRow& r : cluster.m_hierarchy.tables.schemaAssocs) {
                    if (r.node >= slotToDense.size() || slotToDense[r.node] == UINT32_MAX)
                        return fail("scene schema-assoc row references"
                                    " retired node slot " +
                                    std::to_string(r.node));
                    assocRows.push_back(&r);
                }
                std::sort(assocRows.begin(),
                          assocRows.end(),
                          [&slotToDense](const ::tour::SchemaAssocRow* a,
                                         const ::tour::SchemaAssocRow* b) {
                              return slotToDense[a->node] < slotToDense[b->node];
                          });
                PutU32(blob, static_cast<uint32_t>(assocRows.size()));
                for (const ::tour::SchemaAssocRow* r : assocRows) {
                    PutU32(blob, slotToDense[r->node]);
                    PutU32(blob, r->schemaId);
                    PutU32(blob, static_cast<uint32_t>(r->values.size()));
                    blob.insert(blob.end(), r->values.begin(), r->values.end());
                }
            }

            // v20 AUDIO ROOMS (the environmental-reverb volume rows,
            // docs/audio_graph.md): u32 rowCount + per row (u32 denseNode,
            // u32 flags(enabled), u32 priority, f32 insideFade, f32
            // outsideFade, f32 wet, f32 rt60, f32 damping, f32
            // transitionSeconds), node-sorted. The room SHAPE is the node's
            // transform (cooked as the node itself — the runtime decodes
            // the OBB through spatial_volume.h at the listener, exactly
            // like the GI volume placement); NO .givolume dependency, no
            // bake artifact, no GI budget. Always written (possibly zero
            // rows) so the layout is uniform; old readers fail new blobs
            // at the trailing-bytes check (the sanctioned break).
            {
                std::vector<const tour::AudioRoomRow*> roomRows;
                roomRows.reserve(cluster.m_hierarchy.tables.audioRooms.size());
                for (const tour::AudioRoomRow& row : cluster.m_hierarchy.tables.audioRooms) {
                    if (row.node >= slotToDense.size() || slotToDense[row.node] == UINT32_MAX)
                        return fail("scene audio-room row references"
                                    " retired node slot " +
                                    std::to_string(row.node));
                    roomRows.push_back(&row);
                }
                std::sort(roomRows.begin(),
                          roomRows.end(),
                          [&](const tour::AudioRoomRow* a, const tour::AudioRoomRow* b) {
                              return slotToDense[a->node] < slotToDense[b->node];
                          });
                PutU32(blob, static_cast<uint32_t>(roomRows.size()));
                for (const tour::AudioRoomRow* row : roomRows) {
                    PutU32(blob, slotToDense[row->node]);
                    PutU32(blob, row->room.enabled ? 1u : 0u);
                    PutU32(blob, row->room.priority);
                    PutF32(blob, row->room.insideFade);
                    PutF32(blob, row->room.outsideFade);
                    PutF32(blob, row->room.wet);
                    PutF32(blob, row->room.rt60);
                    PutF32(blob, row->room.damping);
                    PutF32(blob, row->room.transitionSeconds);
                }
                if (stats)
                    stats->audioRooms += static_cast<uint32_t>(roomRows.size());
            }

            // v21 TRIGGERS: dense node, enabled/once flags, string tag.
            {
                std::vector<const tour::TriggerVolumeRow*> rows;
                for (const auto& row : cluster.m_hierarchy.tables.triggerVolumes) {
                    if (row.node >= slotToDense.size() || slotToDense[row.node] == UINT32_MAX)
                        return fail("scene trigger row references retired node");
                    rows.push_back(&row);
                }
                std::sort(rows.begin(), rows.end(), [&](const auto* a, const auto* b) {
                    return slotToDense[a->node] < slotToDense[b->node];
                });
                PutU32(blob, uint32_t(rows.size()));
                for (const auto* row : rows) {
                    PutU32(blob, slotToDense[row->node]);
                    PutU32(blob, (row->trigger.enabled ? 1u : 0u) | (row->trigger.once ? 2u : 0u));
                    PutStr(blob, row->trigger.tag);
                }
            }
            // Physics body authoring rows, sorted by cooked dense node ID.
            {
                std::vector<const tour::PhysicsBodyRow*> rows;
                for (const auto& row : cluster.m_hierarchy.tables.physicsBodies) {
                    if (row.node >= slotToDense.size() || slotToDense[row.node] == UINT32_MAX)
                        return fail("scene physics body references retired node");
                    rows.push_back(&row);
                }
                std::sort(rows.begin(), rows.end(), [&](const auto* a, const auto* b) {
                    return slotToDense[a->node] < slotToDense[b->node];
                });
                PutU32(blob, uint32_t(rows.size()));
                for (const auto* row : rows) {
                    const auto& b = row->body;
                    PutU32(blob, slotToDense[row->node]);
                    PutU32(blob, b.motion);
                    PutU32(blob, b.shape);
                    PutF32(blob, b.mass);
                    PutF32(blob, b.friction);
                    PutF32(blob, b.restitution);
                    PutF32(blob, b.halfExtents.x);
                    PutF32(blob, b.halfExtents.y);
                    PutF32(blob, b.halfExtents.z);
                    PutF32(blob, b.radius);
                    PutF32(blob, b.height);
                    PutU32(blob, b.sensor ? 1u : 0u);
                }
            }
            // STATIC-CULL BVH section (::tour::WorldPage::cookedStaticBvh): the
            // frustum-cull tree over this scene's STATIC mesh rows, baked
            // over LOD-family-union world AABBs. The ::tour::World ADOPTS it at
            // resolve time instead of rebuilding when the adoption-guard
            // hash matches (::tour::World::AdoptCookedStaticBvh): the hash folds
            // the dense parents + local-transform bytes this writer just
            // emitted plus the static rows' (dense node, base-mesh local
            // AABB) bytes — exactly what the loaded scene recovers
            // bit-exactly. ALWAYS written (a zero-prim tree for scenes
            // without static meshes) so the layout is uniform; pre-section
            // paks parse through the ordinary rebuild (absent-tolerant
            // like the v20+ siblings). Framing: u32 payloadLen + payload
            // (the bvh.h wire format) + u64 stateHash.
            {
                std::vector<::tour::Partition> bvhPrims;
                std::vector<::tour::StaticCullRow> bvhHashRows;
                std::vector<int32_t> denseParents;
                std::vector<glm::mat4> denseLocals;
                denseParents.reserve(nodeCount);
                denseLocals.reserve(nodeCount);
                for (uint32_t s = 0; s < scene.hierarchy.size(); ++s) {
                    if (slotToDense[s] == UINT32_MAX)
                        continue;
                    denseParents.push_back(denseLink(exportView.hierarchy[s].parent));
                    denseLocals.push_back(exportView.transforms[s]);
                }
                for (const ::tour::MeshRow& row : scene.tables.meshes) {
                    if (row.node >= slotToDense.size() || slotToDense[row.node] == UINT32_MAX)
                        continue; // the pair table above already failed loudly on these
                    if (!tour::IsStaticNode(scene, int(row.node)))
                        continue;
                    if (row.node >= scene.globalTransform.size())
                        return fail("scene mesh row node has no global transform (static bvh)");
                    const auto uriIt = bvhUriByPoolIndex[ci].find(row.mesh);
                    if (uriIt == bvhUriByPoolIndex[ci].end())
                        return fail("scene mesh row references unknown pool mesh (static bvh)");
                    const std::string& uri = uriIt->second;
                    // BASE mesh local AABB — the hash's row input (the
                    // runtime folds the same row's ::tour::StaticMesh.geometry).
                    const auto baseIt = bvhAabbByUri.find(uri);
                    if (baseIt == bvhAabbByUri.end())
                        return fail("static bvh aabb missing for " + uri);
                    bvhHashRows.push_back(::tour::StaticCullRow{
                        slotToDense[row.node], baseIt->second.mn, baseIt->second.mx});
                    const glm::vec3& lmn = baseIt->second.family->mn;
                    const glm::vec3& lmx = baseIt->second.family->mx;
                    // ::tour::World AABB: 8 corners under the node's global
                    // transform (conservative under rotation/scale).
                    const glm::mat4& model = scene.globalTransform[row.node];
                    ::tour::Aabb world = ::tour::Aabb::empty();
                    const glm::vec3 corners[8] = {
                        {lmn.x, lmn.y, lmn.z},
                        {lmn.x, lmn.y, lmx.z},
                        {lmn.x, lmx.y, lmn.z},
                        {lmn.x, lmx.y, lmx.z},
                        {lmx.x, lmn.y, lmn.z},
                        {lmx.x, lmn.y, lmx.z},
                        {lmx.x, lmx.y, lmn.z},
                        {lmx.x, lmx.y, lmx.z},
                    };
                    for (const auto& corner : corners)
                        world.expand(glm::vec3(model * glm::vec4(corner, 1.0f)));
                    bvhPrims.push_back(
                        ::tour::Partition{world, world.centroid(), slotToDense[row.node]});
                }
                ::tour::BvhTree bvh;
                const uint32_t bvhN = static_cast<uint32_t>(bvhPrims.size());
                bvh.primIndices.resize(bvhN);
                for (uint32_t i = 0; i < bvhN; ++i)
                    bvh.primIndices[i] = i;
                bvh.nodes.reserve(size_t(bvhN) * 2);
                if (bvhN > 0)
                    ::tour::buildRecursive(bvh, bvhPrims, 0, bvhN, /*maxLeafSize=*/4);
                bvh.primToNode.resize(bvhN);
                for (uint32_t slot = 0; slot < bvhN; ++slot)
                    bvh.primToNode[slot] = bvhPrims[bvh.primIndices[slot]].node;
                std::vector<uint8_t> bvhBytes;
                if (!::tour::SerializeBvh(bvh, bvhBytes))
                    return fail("static bvh serialize failed");
                const uint64_t stateHash =
                    ::tour::StaticCullStateHash(denseParents.data(),
                                                denseLocals.data(),
                                                nodeCount,
                                                bvhHashRows.data(),
                                                static_cast<uint32_t>(bvhHashRows.size()));
                // Same dense node identity and LOD-family-union bounds as the static BVH.
                // No mesh AABB is treated as an opaque occluder. Until certified
                // wall extraction exists, the normal cooker emits all-visible PVS.
                namespace lb = ::tour::gpu_scene::leaf_bake;
                std::vector<lb::Member> leafInputs;
                leafInputs.reserve(bvhPrims.size());
                for (const auto& p : bvhPrims)
                    leafInputs.push_back({p.node,
                                          {{p.bounds.mn.x, p.bounds.mn.y, p.bounds.mn.z},
                                           {p.bounds.mx.x, p.bounds.mx.y, p.bounds.mx.z}}});
                lb::Data bakedLeaves;
                if (lb::Build(leafInputs, nodeCount, stateHash, bakedLeaves)) {
                    auto leafBytes = lb::Pack(bakedLeaves);
                    if (leafBytes.empty() || !writer.AddBlob(::tour::PakAssetKind::Plan,
                                                             lb::Path(SceneTocPath(ci, multi)),
                                                             std::move(leafBytes)))
                        return fail("static leaf bake serialize failed");
                } else {
                    std::fprintf(stderr, "[LeafBake] invalid/oversized scene; runtime fallback\n");
                }
                PutU32(blob, static_cast<uint32_t>(bvhBytes.size()));
                blob.insert(blob.end(), bvhBytes.begin(), bvhBytes.end());
                PutU32(blob, nodeCount); // bakedNodeCount (the fold's prefix bound)
                PutU64(blob, stateHash);
                // Per-instance direct-light receiver masks: dense node order.
                PutU32(blob, nodeCount);
                for (uint32_t s = 0; s < scene.hierarchy.size(); ++s)
                    if (slotToDense[s] != UINT32_MAX)
                        PutU32(blob,
                               s < scene.metadata.size() ? scene.metadata[s].lightLayerMask
                                                         : 0xffffffffu);
                if (stats)
                    stats->staticBvhPrims += bvhN;
            }
            // Hierarchical-instance section (v23; APPENDED after the static-
            // bvh + receiver-mask tail, and ONLY emitted when the scene has
            // instances, so a non-instanced scene is byte-identical to a
            // pre-v23 blob — absent == no instances, keeping old paks and the
            // tail-pinning tests valid). One placement per `reference
            // -instance` cell: u32 count + per record (hierarchyStart,
            // hierarchyCount, translate xyz, rotate xyz, scale xyz).
            if (!cluster.hierarchyInstances.empty()) {
                PutU32(blob, static_cast<uint32_t>(cluster.hierarchyInstances.size()));
                for (const auto& rec : cluster.hierarchyInstances) {
                    PutU32(blob, rec.hierarchyStart);
                    PutU32(blob, rec.hierarchyCount);
                    PutF32(blob, rec.translate.x);
                    PutF32(blob, rec.translate.y);
                    PutF32(blob, rec.translate.z);
                    PutF32(blob, rec.rotate.x);
                    PutF32(blob, rec.rotate.y);
                    PutF32(blob, rec.rotate.z);
                    PutF32(blob, rec.scale.x);
                    PutF32(blob, rec.scale.y);
                    PutF32(blob, rec.scale.z);
                }
            }
            if (!writer.AddBlob(
                    ::tour::PakAssetKind::Scene, SceneTocPath(ci, multi), std::move(blob)))
                return fail("scene blob rejected");
            if (stats)
                stats->nodes += nodeCount;
            // The WORLD MANIFEST row for this scene: the content hash (the
            // scene-name hash for now — the #ids content-id join is a
            // follow-up), the aggregate world AABB (the camera distance
            // check), and the node/mesh counts. Row index == scene index.
            // sceneNames may be SHORT (the single-scene SerializeCluster
            // passes {}), so index it defensively.
            const std::string sceneName = ci < sceneNames.size() ? sceneNames[ci] : std::string();
            tour::WorldManifestRow ms;
            ms.contentHash = ::tour::PakHashPath(sceneName);
            ms.aabbMin = sceneBounds.mn;
            ms.aabbMax = sceneBounds.mx;
            ms.nodes = nodeCount;
            ms.meshes = static_cast<uint32_t>(scene.tables.meshes.size());
            // Streaming-budget geometry (v2): the scene's aggregate vertex/
            // index footprint, so the page streamer's admission gate bounds the
            // static monoblocks exactly (the old per-mesh-average estimate
            // under-counted the terrain pages and oversubscribed the heaps).
            uint64_t vertexCount = 0, indexBytes = 0;
            for (const ::tour::MeshRow& row : scene.tables.meshes) {
                const auto h = cluster.staticMeshes.getHandle(row.mesh);
                if (!h.valid())
                    continue;
                if (const ::tour::StaticMesh* m = cluster.staticMeshes.get(h)) {
                    vertexCount += m->geometry.vertexCount;
                    indexBytes += uint64_t(m->geometry.indexCount) * 4u;
                }
            }
            ms.vertexCount = vertexCount;
            ms.indexBytes = indexBytes;
            worldManifest.push_back(ms);
        }
    } // per-cluster loop

    // THE WORLD MANIFEST (the scene-list table, one blob at the reserved
    // "#world" path): the camera-streaming planner's flat, directly-indexable
    // index of scene AABBs + hashes. Always written (a pak with scenes ships
    // the table) so the runtime never falls back to a TOC scan.
    if (!worldManifest.empty()) {
        if (!writer.AddBlob(
                ::tour::PakAssetKind::WorldManifest,
                tour::kPakWorldManifestPath,
                tour::WriteWorldManifestBlob(worldManifest.data(), worldManifest.size())))
            return fail("world manifest blob rejected");
    }

    // The pak-level SCHEMA REGISTRY (node_schema.h): the cooked schema
    // layouts the runtime + the generated project::types decode
    // against. One blob at the reserved "#schemas" path whenever the
    // cook carries schemas; a pak with schema-association rows but no
    // registry entry for their ids fails the load loudly (a version
    // skew - recook).
    if (schemaCount > 0) {
        if (!writer.AddBlob(
                ::tour::PakAssetKind::Schema,
                kPakSchemaRegistryPath,
                WriteSchemaRegistryBlob(std::vector<NodeSchema>(schemas, schemas + schemaCount))))
            return fail("schema registry blob rejected");
    }

    // SMP8 THE COOKED MESH PLAN (pak-level, one blob at the reserved
    // path): the family -> member join accumulated as the mesh blobs
    // were written. REQUIRED for the runtime mesh join — a pak without
    // a plan fails the AssetStore's family acquire loudly (a version
    // skew between the catalog and the cooked content - recook).
    if (!meshPlan.empty()) {
        if (!writer.AddBlob(::tour::PakAssetKind::Plan,
                            ::tour::kPakMeshPlanPath,
                            ::tour::WriteMeshPlanBlob(meshPlan)))
            return fail("mesh plan blob rejected");
    }

    // Partitions of one scene share their bindings. Independent worlds must
    // select their registry before the renderer applies first-wins precedence.
    std::map<std::string, std::vector<::tour::GiBinding>> registries;
    for (const auto* page : clusters) {
        auto& bindings = registries[page->independentWorldStem];
        for (const auto& b : page->giBindings) {
            if (!b.name.empty() &&
                std::none_of(bindings.begin(), bindings.end(), [&](const auto& u) {
                    return u.kind == b.kind && u.name == b.name;
                }))
                bindings.push_back(b);
        }
    }
    if (stats)
        stats->giBindings = 0;
    for (const auto& [stem, bindings] : registries) {
        if (bindings.empty())
            continue;
        std::vector<uint8_t> blob;
        PutU32(blob, static_cast<uint32_t>(bindings.size()));
        for (const auto& b : bindings) {
            PutU32(blob, static_cast<uint32_t>(b.kind));
            PutStr(blob, b.name);
        }
        if (!writer.AddBlob(
                ::tour::PakAssetKind::Gi, ::tour::GiRegistryPath(stem), std::move(blob)))
            return fail("gi registry blob rejected");
        if (stats)
            stats->giBindings += static_cast<uint32_t>(bindings.size());
    }

    if (stats) {
        stats->meshes = static_cast<uint32_t>(meshIdByUri.size());
        stats->materials = static_cast<uint32_t>(matIdByUri.size());
        stats->textures = static_cast<uint32_t>(texturesDone.size());
        stats->textureBytes = static_cast<uint32_t>(textureBytes);
        stats->lights = static_cast<uint32_t>(lightIdByUri.size());
        stats->cameras = static_cast<uint32_t>(camIdByUri.size());
    }
    return true;
}

bool SerializeCluster(const ::tour::WorldPage& cluster,
                      ::tour::PakWriter& writer,
                      WorldPageSerializeStats* stats,
                      std::string* err,
                      const NodeSchema* schemas,
                      size_t schemaCount) {
    return SerializeClusters(
        {&cluster}, {}, writer, stats, err, nullptr, 0, nullptr, nullptr, 0, schemas, schemaCount);
}

// ---------------------------------------------------------------------------
// Deserialize
// ---------------------------------------------------------------------------

// SceneLinkMaps + ParseSceneBlob are declared in the header (the
// GPU-less structure-only lane: ListPakScenes, tools, tests). The
// definition below matches - external linkage, no defaults repeated.
bool ParseSceneBlob(
    std::span<const uint8_t> payload,
    ::tour::TransformHierarchy& scene,
    std::string& nameOut,
    const SceneLinkMaps* maps,
    std::string& err,
    tour::Skeleton* skeletonOut,
    bool* hasSkeletonOut,
    bool wantNodeNames,
    CookedStaticBvhOut* cookedStaticBvhOut,
    std::vector<::tour::WorldPage::HierarchyInstanceRecord>* hierarchyInstancesOut) {
    auto fail = [&](const std::string& msg) {
        err = msg;
        return false;
    };
    Cursor c{payload, 0};
    const uint32_t nodeCount = c.u32();
    // The node-count sanity ceiling: a CORRUPT count must not drive a
    // multi-gigabyte reserve, but a legitimately authored giant flat
    // scene may not be refused either. 1 Mi nodes predated the stress
    // grids - a 100x100 Sponza grid (one reference family per cell) is
    // 10,001 x 105 = 1,050,107 nodes, 0.15% over the old bound - so the
    // ceiling moved to 4 Mi. The Bistro grid32 (32x32 references to the
    // dense ~8.9k-node bistro_static family) is 1024 x 8925 = 9,138,900
    // nodes, so the ceiling moves again to 16 Mi (~1.6 GB worst-case
    // parse structures, still a loud bounded fail on garbage). The small
    // authored-few tables (lights/cameras/envs/decals/rooms/triggers)
    // keep their 1 Mi caps: they do not scale with scene size.
    if (!c.ok || nodeCount == 0 || nodeCount > 16 * 1024 * 1024)
        return fail("bad scene node count");
    if (scene.nodeSlotBudget && nodeCount > scene.nodeSlotBudget)
        tour::CrashNodeBudget("pak scene parse", nodeCount, scene.nodeSlotBudget);
    // Stash the recorded linkage first (single parse), then grow the
    // scene in index order with addNode (sibling order preserved), then
    // restore the recorded linkage verbatim as authoritative.
    std::vector<NodeLinks> recorded;
    recorded.reserve(nodeCount);
    for (uint32_t i = 0; i < nodeCount; ++i) {
        NodeLinks hh;
        hh.parent = c.i32();
        hh.firstChild = c.i32();
        hh.nextSibling = c.i32();
        hh.lastSibling = c.i32();
        hh.level = c.i32();
        if (!c.ok)
            return fail("truncated scene hierarchy");
        recorded.push_back(hh);
    }
    for (uint32_t i = 0; i < nodeCount; ++i)
        // autoName=false: cooked names come ONLY from the blob's name
        // sections below (node names are authoring data - stripped at
        // pack time; the load-skip flag covers old paks). Synthesizing
        // "node<id>" per node was a million to_string allocations on a
        // flat stress grid, and they leaked into nodeNames as garbage
        // even on the names-on path.
        addNode(scene,
                recorded[i].parent,
                recorded[i].level,
                /*autoName=*/false);
    for (uint32_t i = 0; i < nodeCount; ++i)
        scene.hierarchy[i] = recorded[i];
    // Transforms.
    for (uint32_t i = 0; i < nodeCount; ++i) {
        glm::mat4 m(1.0f);
        float* p = glm::value_ptr(m);
        for (int k = 0; k < 16; ++k)
            p[k] = c.f32();
        if (!c.ok)
            return fail("truncated scene transforms");
        scene.localTransform[i] = m;
        scene.globalTransform[i] = glm::mat4(1.0f);
    }
    const uint32_t meshPairCount = c.u32();
    for (uint32_t i = 0; i < meshPairCount; ++i) {
        const uint32_t node = c.u32();
        const uint32_t pakId = c.u32();
        if (!c.ok || node >= nodeCount)
            return fail("bad scene mesh mapping");
        if (maps && maps->meshes) {
            if (pakId >= maps->meshes->size())
                return fail("bad scene mesh mapping");
            const auto h = (*maps->meshes)[pakId];
            if (!h.valid())
                return fail("scene references invalid mesh pak id");
            scene.tables.meshes.push_back(::tour::MeshRow{node, h.index()});
        }
    }
    const uint32_t matPairCount = c.u32();
    for (uint32_t i = 0; i < matPairCount; ++i) {
        const uint32_t node = c.u32();
        const uint32_t pakId = c.u32();
        if (!c.ok || node >= nodeCount)
            return fail("bad scene material mapping");
        if (maps && maps->materials) {
            if (pakId >= maps->materials->size() || (*maps->materials)[pakId].empty())
                return fail("bad scene material mapping (foreign or unscoped variant, recook)");
            scene.tables.materials.push_back(
                ::tour::MaterialRow{node, (*maps->materials)[pakId].index()});
        }
    }
    const uint32_t namePairCount = c.u32();
    if (!c.ok)
        return fail("bad scene name mapping");
    if (wantNodeNames) {
        for (uint32_t i = 0; i < namePairCount; ++i) {
            const uint32_t node = c.u32();
            const uint32_t nameIdx = c.u32();
            if (!c.ok)
                return fail("bad scene name mapping");
            SetNodeNameIndex(scene, node, nameIdx);
        }
    } else {
        // AUTHORING-ONLY data skipped (the header contract): the runtime
        // world-load lanes never read node names, so the pair table is
        // bounds-checked cursor advance - no SetNodeNameIndex writes, no
        // per-node bookkeeping. A flat stress grid carries ~1M pairs.
        for (uint32_t i = 0; i < namePairCount; ++i) {
            c.u32();
            c.u32();
        }
        if (!c.ok)
            return fail("bad scene name mapping");
    }
    const uint32_t nodeNameCount = c.u32();
    if (!c.ok)
        return fail("truncated scene blob");
    if (wantNodeNames) {
        for (uint32_t i = 0; i < nodeNameCount; ++i)
            scene.nodeNames.push_back(c.str());
    } else {
        // The 1M-heap-strings killer: cursor-skip the string table. The
        // walk itself is a few ms over tens of MB; the win is zero
        // std::string constructions + zero allocator churn.
        for (uint32_t i = 0; i < nodeNameCount; ++i)
            if (!c.skipStr())
                break;
    }
    if (!c.ok)
        return fail("truncated scene blob");
    const uint32_t matNameCount = c.u32();
    for (uint32_t i = 0; i < matNameCount; ++i)
        scene.materialNames.push_back(c.str());
    if (!c.ok)
        return fail("truncated scene blob");
    // Trailing static-subtree section (v2): u32 count + count bytes.
    // v1 blobs end exactly here (no static nodes). The section's PRESENCE
    // is recorded on the scene (staticRootsSerialized): an all-zero array
    // from a v2+ blob is AUTHORED all-dynamic data, not a missing record —
    // consumers distinguishing cooked from legacy test the flag, never
    // the array's contents (see ::tour::TransformHierarchy::staticRootsSerialized).
    if (c.off < c.img.size()) {
        const uint32_t staticCount = c.u32();
        if (!c.ok || staticCount != nodeCount)
            return fail("bad scene static section");
        if (c.off + staticCount > c.img.size())
            return fail("scene blob trailing bytes mismatch");
        scene.staticRoot.assign(c.img.data() + c.off, c.img.data() + c.off + staticCount);
        c.off += staticCount;
        scene.staticRootsSerialized = true;
    } else {
        scene.staticRoot.assign(nodeCount, 0);
    }
    // Trailing lightmap-exclusion section (v3): u32 count + count
    // bytes. v2 blobs end after the static section — default to no
    // exclusions in that case. v4 blobs carry a lights section after
    // this one, so only require that the bytes FIT (not exact end).
    if (c.off < c.img.size()) {
        const uint32_t lmCount = c.u32();
        if (!c.ok || lmCount != nodeCount)
            return fail("bad scene lightmap section");
        if (c.off + lmCount > c.img.size())
            return fail("scene blob trailing bytes mismatch");
        scene.noLightmap.assign(c.img.data() + c.off, c.img.data() + c.off + lmCount);
        c.off += lmCount;
    } else {
        scene.noLightmap.assign(nodeCount, 0);
    }
    // Trailing cooked-lights section (v4): u32 pairCount + (node,
    // lightPakId) pairs, remapped to fresh pool indices exactly like
    // the mesh/material mappings above. v3 blobs end after the
    // lightmap section (no lights).
    if (c.off < c.img.size()) {
        const uint32_t lightPairCount = c.u32();
        if (!c.ok || lightPairCount > 1024 * 1024)
            return fail("bad scene light mapping");
        for (uint32_t i = 0; i < lightPairCount; ++i) {
            const uint32_t node = c.u32();
            const uint32_t pakId = c.u32();
            if (!c.ok || node >= nodeCount)
                return fail("bad scene light mapping");
            if (maps && maps->lights) {
                if (pakId >= maps->lights->size())
                    return fail("bad scene light mapping");
                const ::tour::WorldPageLightHandle h = (*maps->lights)[pakId];
                if (!h.valid())
                    return fail("scene references invalid light pak id");
                scene.tables.lights.push_back(::tour::LightRow{node, h.index()});
            }
        }
        if (!c.ok)
            return fail("truncated scene lights section");
        // Trailing scene-name section (v5; v4 blobs end after the
        // lights section — see the writer). Discovery reads it without
        // building a cluster.
        if (c.off < c.img.size()) {
            nameOut = c.str();
            if (!c.ok)
                return fail("truncated scene name");
        }
        // Per-node dither-on-closeup section (v6): u32 count + count
        // bytes. v5 blobs end after the name — default to off in that
        // case (and for the discovery listing path, which shares this
        // parse with null link maps).
        if (c.off < c.img.size()) {
            const uint32_t ditherCount = c.u32();
            if (!c.ok || ditherCount != nodeCount)
                return fail("bad scene dither section");
            if (c.off + ditherCount > c.img.size())
                return fail("scene blob trailing bytes mismatch");
            scene.ditherCloseup.assign(c.img.data() + c.off, c.img.data() + c.off + ditherCount);
            c.off += ditherCount;
        } else {
            scene.ditherCloseup.assign(nodeCount, 0);
        }
        // Per-node visibility section (v7): u32 count + hidden bytes.
        // v6 blobs end after dither — default to visible in that case.
        if (c.off < c.img.size()) {
            const uint32_t hidCount = c.u32();
            if (!c.ok || hidCount != nodeCount)
                return fail("bad scene visibility section");
            if (c.off + hidCount > c.img.size())
                return fail("scene blob trailing bytes mismatch");
            scene.hidden.assign(c.img.data() + c.off, c.img.data() + c.off + hidCount);
            c.off += hidCount;
        } else {
            scene.hidden.assign(nodeCount, 0);
        }
        // Per-node camera links (v8): u32 pairCount + (node, camPakId)
        // pairs, remapped exactly like lights. v7 blobs end after the
        // visibility section (no cameras).
        if (c.off < c.img.size()) {
            const uint32_t camPairCount = c.u32();
            if (!c.ok || camPairCount > 1024 * 1024)
                return fail("bad scene camera mapping");
            for (uint32_t i = 0; i < camPairCount; ++i) {
                const uint32_t node = c.u32();
                const uint32_t pakId = c.u32();
                if (!c.ok || node >= nodeCount)
                    return fail("bad scene camera mapping");
                if (maps && maps->cameras) {
                    if (pakId >= maps->cameras->size())
                        return fail("bad scene camera mapping");
                    const ::tour::WorldPageCameraHandle h = (*maps->cameras)[pakId];
                    if (!h.valid())
                        return fail("scene references invalid camera pak id");
                    scene.tables.cameras.push_back(::tour::CameraRow{node, h.index()});
                }
            }
            if (!c.ok)
                return fail("truncated scene cameras section");
        }
        // Authored environment (v9): u32 authored flag + resolved-look
        // record + default-block record + per-node blocks (u32 count +
        // (node, record) pairs). v8 blobs end after the cameras — the
        // struct defaults stand and envAuthored stays false.
        if (c.off < c.img.size()) {
            const uint32_t envFlag = c.u32();
            ::tour::SceneEnv resolved = c.sceneEnv();
            ::tour::SceneEnv def = c.sceneEnv();
            const uint32_t envPairCount = c.u32();
            if (!c.ok || envPairCount > 1024 * 1024)
                return fail("bad scene environment section");
            std::vector<::tour::EnvRow> rows;
            rows.reserve(envPairCount);
            for (uint32_t i = 0; i < envPairCount; ++i) {
                const uint32_t node = c.u32();
                ::tour::SceneEnv block = c.sceneEnv();
                if (!c.ok || node >= nodeCount)
                    return fail("bad scene environment section");
                rows.push_back(::tour::EnvRow{node, std::move(block)});
            }
            if (!c.ok)
                return fail("truncated scene environment section");
            scene.environment = resolved;
            scene.envAuthored = envFlag != 0;
            scene.defaultEnvironment = def;
            for (::tour::EnvRow& row : rows)
                scene.tables.envs.push_back(std::move(row));
        }
        // Render settings (the postfx look): u32 authored flag + ONE
        // record. Blobs from before the split end after the env section —
        // the struct defaults stand (the sanctioned break).
        if (c.off < c.img.size()) {
            const uint32_t renderFlag = c.u32();
            ::tour::SceneRenderSettings rs = c.sceneRenderSettings();
            if (!c.ok)
                return fail("truncated scene render settings section");
            scene.renderSettings = rs;
            scene.defaultRenderSettings = rs;
            scene.hasRenderSettings = renderFlag != 0;
        }
        // Default camera (v10): the authored camera node the runtime ::tour::App
        // spawns at (see the writer above). v9 blobs end after the env
        // section — defaultCameraNode stays UINT32_MAX (no default).
        if (c.off < c.img.size()) {
            scene.defaultCameraNode = c.u32();
            if (!c.ok)
                return fail("truncated scene default camera section");
            if (scene.defaultCameraNode >= nodeCount) {
                // Dangling target (foreign/hand-edited blob): none.
                scene.defaultCameraNode = UINT32_MAX;
            }
        }
        // Per-node decal links (v11): u32 pairCount + (node, decalPakId)
        // pairs, remapped exactly like lights/cameras. v10 blobs end
        // after the default camera (no decals).
        if (c.off < c.img.size()) {
            const uint32_t decPairCount = c.u32();
            if (!c.ok || decPairCount > 1024 * 1024)
                return fail("bad scene decal mapping");
            for (uint32_t i = 0; i < decPairCount; ++i) {
                const uint32_t node = c.u32();
                const uint32_t pakId = c.u32();
                if (!c.ok || node >= nodeCount)
                    return fail("bad scene decal mapping");
                if (maps && maps->decals) {
                    if (pakId >= maps->decals->size())
                        return fail("bad scene decal mapping");
                    const ::tour::WorldPageDecalHandle h = (*maps->decals)[pakId];
                    if (!h.valid())
                        return fail("scene references invalid decal pak id");
                    scene.tables.decals.push_back(::tour::DecalRow{node, h.index()});
                }
            }
            if (!c.ok)
                return fail("truncated scene decals section");
        }
        // Active environment (v12): the selected env block node (see the
        // writer above). v11 blobs end after the decal links (none). A
        // dangling target clears to none like defaultCameraNode.
        if (c.off < c.img.size()) {
            scene.activeEnvironment = c.u32();
            if (!c.ok)
                return fail("truncated scene active environment section");
            if (scene.activeEnvironment >= nodeCount)
                scene.activeEnvironment = UINT32_MAX;
        }
        // Env-volume settings (v13): u32 rowCount + (node, mask,
        // priority, weight, radius, enabled-u32) rows. v12 blobs end
        // after the active environment (no volumes).
        if (c.off < c.img.size()) {
            const uint32_t volCount = c.u32();
            if (!c.ok || volCount > 1024 * 1024)
                return fail("bad scene env-volume mapping");
            for (uint32_t i = 0; i < volCount; ++i) {
                const uint32_t node = c.u32();
                const uint32_t mask = c.u32();
                const float priority = c.f32();
                const float weight = c.f32();
                const float radius = c.f32();
                const uint32_t enabled = c.u32();
                if (!c.ok || node >= nodeCount)
                    return fail("bad scene env-volume mapping");
                ::tour::EnvVolume vol{};
                vol.infMask = mask & 63u;
                vol.priority = priority;
                vol.blendWeight = std::clamp(weight, 0.0f, 1.0f);
                vol.blendRadius = (radius >= 0.0f && std::isfinite(radius)) ? radius : 0.0f;
                vol.enabled = enabled != 0u;
                scene.tables.envVolumes.push_back(::tour::EnvVolumeRow{node, vol});
            }
            if (!c.ok)
                return fail("truncated scene env-volume section");
        }
        // ::tour::WorldPage skeleton (v14; v13 blobs end after the env-volume
        // settings): u32 hasSkeleton + (u32 jointCount + cluster node id
        // per joint + 16 floats per inverseBind + u32 root). ABSENT =
        // a pre-skin pak (no skeleton); present must end the blob
        // exactly (the shared trailing-bytes check below).
        if (c.off < c.img.size()) {
            const uint32_t has = c.u32();
            if (!c.ok)
                return fail("truncated scene skeleton section");
            if (has != 0u) {
                if (!skeletonOut || !hasSkeletonOut) {
                    // Structure-only caller (ListPakScenes): validate the
                    // section + skip (the real load - DeserializeCluster -
                    // parses it with the out-params). Hard-failing here
                    // made every pak listing reject skinned paks.
                    tour::Skeleton skip{};
                    const uint32_t jointCount = c.u32();
                    if (!c.ok || jointCount > 4096)
                        return fail("bad scene skeleton joint count");
                    for (uint32_t i = 0; i < jointCount; ++i)
                        if (c.u32() >= nodeCount)
                            return fail("bad scene skeleton joint id");
                    for (uint32_t i = 0; i < jointCount; ++i)
                        for (int k = 0; k < 16; ++k)
                            (void)c.f32();
                    if (!c.ok)
                        return fail("truncated scene skeleton skip");
                    (void)c.u32(); // root
                    if (!c.ok)
                        return fail("truncated scene skeleton skip");
                } else {
                    tour::Skeleton& sk = *skeletonOut;
                    const uint32_t jointCount = c.u32();
                    if (!c.ok || jointCount > 4096)
                        return fail("bad scene skeleton joint count");
                    sk.joints.clear();
                    sk.inverseBind.clear();
                    sk.joints.reserve(jointCount);
                    sk.inverseBind.resize(jointCount, glm::mat4(1.0f));
                    for (uint32_t i = 0; i < jointCount; ++i) {
                        const uint32_t j = c.u32();
                        if (!c.ok || j >= nodeCount)
                            return fail("bad scene skeleton joint id");
                        sk.joints.push_back(j);
                    }
                    for (uint32_t i = 0; i < jointCount; ++i) {
                        glm::mat4 m(1.0f);
                        for (int col = 0; col < 4; ++col)
                            for (int row = 0; row < 4; ++row)
                                m[col][row] = c.f32();
                        if (!c.ok)
                            return fail("truncated scene skeleton IBM");
                        sk.inverseBind[i] = m;
                    }
                    sk.root = c.u32();
                    if (!c.ok)
                        return fail("truncated scene skeleton root");
                    if (sk.root >= nodeCount)
                        sk.root = 0u;
                    *hasSkeletonOut = true;
                }
            }
        }
        // Analytic env-zone master switch (v15): one u32 on the wire.
        // ALWAYS ON since the zones rework (the default env packs as the
        // infinite base zone; the toggle is retired) — the read stays for
        // format compatibility, the parsed value is forced true.
        scene.envZonesEnabled = true;
        if (c.off < c.img.size()) {
            const uint32_t zonesOn = c.u32();
            if (!c.ok)
                return fail("truncated scene env-zone flag");
            (void)zonesOn; // forced on above
        }
        // Explicit animation references (v16; v15 blobs end after the
        // env-zone flag): u32 count + strings — the scene's recorded
        // .tourAnim clips (see the writer). ABSENT (a pre-v16 blob) =
        // no refs, the struct default.
        if (c.off < c.img.size()) {
            const uint32_t refCount = c.u32();
            if (!c.ok || refCount > 1024)
                return fail("bad scene anim refs section");
            scene.animClipRefs.clear();
            scene.animClipRefs.reserve(refCount);
            for (uint32_t i = 0; i < refCount; ++i) {
                std::string ref = c.str();
                if (!c.ok)
                    return fail("truncated scene anim refs section");
                if (!ref.empty())
                    scene.animClipRefs.push_back(std::move(ref));
            }
        }
        // Per-node volumetric-shadow caster section (v17; v16 blobs end
        // after the anim refs): u32 count + count bytes. Missing == off
        // (pre-v17 paks); present must end the blob exactly (the shared
        // trailing-bytes check below).
        if (c.off < c.img.size()) {
            const uint32_t volCasterCount = c.u32();
            if (!c.ok || volCasterCount != nodeCount)
                return fail("bad scene volumetric-caster section");
            if (c.off + volCasterCount > c.img.size())
                return fail("truncated scene volumetric-caster section");
            scene.castsVolumetricShadow.assign(c.img.data() + c.off,
                                               c.img.data() + c.off + volCasterCount);
            c.off += volCasterCount;
        }
        // Per-node audio sources (v18; v17 blobs end after the
        // volumetric casters): u32 rowCount + (denseNode, volume,
        // flags, minDist, maxDist, soundCount, per-sound (u64 soundId,
        // f32 gain, u32 loop)) rows — the cooked emitter association.
        // Sound ids are the STABLE 0x4xxx content ids (the
        // appmanifest's [ids] join resolves them to pak+path bytes at
        // runtime); 0 = unresolved at cook (a bare, non-project cook —
        // the emitter exists, plays nothing). Missing == none
        // (pre-v18 paks); present must end the blob exactly (the
        // shared trailing-bytes check below).
        if (c.off < c.img.size()) {
            const uint32_t rowCount = c.u32();
            if (!c.ok || rowCount > 1024 * 1024)
                return fail("bad scene audio-source section");
            for (uint32_t i = 0; i < rowCount; ++i) {
                const uint32_t node = c.u32();
                const float volume = c.f32();
                const uint32_t flags = c.u32();
                const float minD = c.f32();
                const float maxD = c.f32();
                const uint32_t soundCount = c.u32();
                if (!c.ok || node >= nodeCount || soundCount > 1024)
                    return fail("bad scene audio-source section");
                ::tour::SceneAudioSource src{};
                src.volume = std::max(volume, 0.0f);
                src.spatial = (flags & 1u) != 0;
                src.playOnLoad = (flags & 2u) != 0;
                src.proximity = (flags & 4u) != 0;
                src.minDistance = std::max(minD, 0.0f);
                src.maxDistance = std::max(maxD, 1e-3f);
                src.sounds.resize(soundCount);
                for (::tour::AudioSoundRef& s : src.sounds) {
                    s.soundId = c.u64();
                    const float gain = c.f32();
                    const uint32_t loop = c.u32();
                    if (!c.ok)
                        return fail("truncated scene audio-source"
                                    " sounds");
                    s.gain = std::clamp(gain, 0.0f, 16.0f);
                    s.loop = loop != 0u;
                }
                // Resolve on page arrival, before publication. A shared immutable
                // result survives hierarchy merges without copying or re-running the graph.
                if (flags & ~31u)
                    return fail("unknown audio source flags");
                if (flags & 24u) {
                    if (!src.proximity || soundCount != 1 || (flags & 24u) == 24u)
                        return fail("invalid placement audio binding");
                    auto layer = std::make_shared<tour::AudioPlacement>();
                    if (flags & 8u) {
                        const auto program = c.str();
                        if (!c.ok || !tour::ResolvePlacementAudio(program, layer->positions))
                            return fail("invalid placement audio program");
                    } else {
                        const auto n = c.u32();
                        if (!c.ok || n > 512)
                            return fail("invalid placement audio count");
                        for (uint32_t j = 0; j < n; ++j) {
                            const auto v = c.vec3();
                            if (!c.ok || !std::isfinite(v.x) || !std::isfinite(v.y) ||
                                !std::isfinite(v.z))
                                return fail("invalid static audio position");
                            layer->positions.push_back(v);
                        }
                    }
                    src.placement = std::move(layer);
                }
                scene.tables.audioSources.push_back(::tour::AudioSourceRow{node, std::move(src)});
            }
            if (!c.ok)
                return fail("truncated scene audio-source section");
        }
        // Project-defined SCHEMA ASSOCIATIONS (v19; v18 blobs end
        // after the audio sources): u32 rowCount + per row (denseNode,
        // u32 schemaId, u32 valueByteCount, the cooked value bytes) —
        // the typed data blocks (Engine/Scene/node_schema.h). The
        // engine stores the bytes VERBATIM (no reflection): the schema
        // LAYOUT rides the pak-level "#schemas" registry blob and the
        // generated project::types PODs own the decode. Missing ==
        // none (pre-v19 paks); present must end the blob exactly (the
        // shared trailing-bytes check below).
        if (c.off < c.img.size()) {
            const uint32_t rowCount = c.u32();
            if (!c.ok || rowCount > 1024 * 1024)
                return fail("bad scene schema-assoc section");
            for (uint32_t i = 0; i < rowCount; ++i) {
                const uint32_t node = c.u32();
                const uint32_t schemaId = c.u32();
                const uint32_t valueBytes = c.u32();
                if (!c.ok || node >= nodeCount || valueBytes > 16ull * 1024ull * 1024ull ||
                    valueBytes > c.img.size() - c.off)
                    return fail("bad scene schema-assoc section");
                ::tour::SchemaAssocRow row{};
                row.node = node;
                row.schemaId = schemaId;
                row.values.assign(c.img.data() + c.off, c.img.data() + c.off + valueBytes);
                c.off += valueBytes;
                scene.tables.schemaAssocs.push_back(std::move(row));
            }
            if (!c.ok)
                return fail("truncated scene schema-assoc section");
        }
        // AUDIO ROOMS (v20; v19 blobs end after the schema
        // associations): u32 rowCount + per row (denseNode, flags,
        // priority, insideFade, outsideFade, wet, rt60, damping,
        // transitionSeconds) — the environmental-reverb volumes. The
        // room shape is the NODE (the transform cooks as the node
        // itself; the runtime decodes the OBB through spatial_volume.h
        // at the listener). Missing == none (pre-v20 paks); present
        // must end the blob exactly. Values SANITIZE on read (the
        // parser/cook gates are the first line; this is the last).
        if (c.off < c.img.size()) {
            const uint32_t rowCount = c.u32();
            if (!c.ok || rowCount > 1024 * 1024)
                return fail("bad scene audio-room section");
            for (uint32_t i = 0; i < rowCount; ++i) {
                const uint32_t node = c.u32();
                const uint32_t flags = c.u32();
                const uint32_t priority = c.u32();
                const float insideFade = c.f32();
                const float outsideFade = c.f32();
                const float wet = c.f32();
                const float rt60 = c.f32();
                const float damping = c.f32();
                const float transitionSeconds = c.f32();
                if (!c.ok || node >= nodeCount)
                    return fail("bad scene audio-room section");
                tour::AudioRoomRow row{};
                row.node = node;
                row.room.enabled = (flags & 1u) != 0u;
                row.room.priority = priority;
                row.room.insideFade =
                    std::isfinite(insideFade) && insideFade > 0.0f ? insideFade : 0.30f;
                row.room.outsideFade =
                    std::isfinite(outsideFade) && outsideFade > 0.0f ? outsideFade : 0.70f;
                row.room.wet = std::isfinite(wet) ? std::clamp(wet, 0.0f, 1.0f) : 0.25f;
                row.room.rt60 = std::isfinite(rt60) ? std::clamp(rt60, 0.15f, 8.0f) : 1.20f;
                row.room.damping = std::isfinite(damping) ? std::clamp(damping, 0.0f, 1.0f) : 0.50f;
                row.room.transitionSeconds =
                    std::isfinite(transitionSeconds) && transitionSeconds > 0.0f ? transitionSeconds
                                                                                 : 0.25f;
                scene.tables.audioRooms.push_back(std::move(row));
            }
            if (!c.ok)
                return fail("truncated scene audio-room section");
        }
        // v21 triggers — always written, even when empty.
        if (c.off < c.img.size()) {
            const uint32_t count = c.u32();
            if (!c.ok || count > 1024 * 1024)
                return fail("bad scene trigger section");
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t node = c.u32();
                const uint32_t flags = c.u32();
                const std::string tag = c.str();
                if (!c.ok || node >= nodeCount || tag.size() > 4096)
                    return fail("bad scene trigger record");
                tour::SceneTriggerVolume trigger{};
                trigger.enabled = (flags & 1u) != 0;
                trigger.once = (flags & 2u) != 0;
                trigger.tag = tag;
                scene.tables.triggerVolumes.push_back({node, std::move(trigger)});
            }
        }
        // Physics body rows (v22). The WRITER always emits the section;
        // the READER tolerates its absence exactly like the v20/v21
        // siblings (pre-physics blobs parse with zero bodies) - the
        // unconditional read broke every older blob AND the repo's own
        // hand-built test blobs (pscenes cascade + TestProjectScenes
        // segfault on master).
        if (c.off < c.img.size()) {
            const uint32_t count = c.u32();
            if (!c.ok || count > nodeCount)
                return fail("bad scene physics body section");
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t node = c.u32();
                tour::ScenePhysicsBody b{};
                b.motion = c.u32();
                b.shape = c.u32();
                b.mass = c.f32();
                b.friction = c.f32();
                b.restitution = c.f32();
                b.halfExtents.x = c.f32();
                b.halfExtents.y = c.f32();
                b.halfExtents.z = c.f32();
                b.radius = c.f32();
                b.height = c.f32();
                const uint32_t sensor = c.u32();
                if (!c.ok || node >= nodeCount || b.motion > 2 || b.shape > 2 ||
                    !(std::isfinite(b.mass) && b.mass > 0) ||
                    !(std::isfinite(b.friction) && b.friction >= 0 && b.friction <= 1) ||
                    !(std::isfinite(b.restitution) && b.restitution >= 0 && b.restitution <= 1) ||
                    !(std::isfinite(b.halfExtents.x) && b.halfExtents.x > 0) ||
                    !(std::isfinite(b.halfExtents.y) && b.halfExtents.y > 0) ||
                    !(std::isfinite(b.halfExtents.z) && b.halfExtents.z > 0) ||
                    !(std::isfinite(b.radius) && b.radius > 0) ||
                    !(std::isfinite(b.height) && b.height > 0) || sensor > 1)
                    return fail("bad scene physics body record");
                b.sensor = sensor != 0;
                scene.tables.physicsBodies.push_back({node, b});
            }
        }
        // STATIC-CULL BVH section (::tour::WorldPage::cookedStaticBvh; the writer's
        // mirror — see the serialize side for the framing): u32 payloadLen
        // + payload (the Engine/Utils/bvh.h wire format, prim node ids =
        // THIS scene's dense slots) + u32 bakedNodeCount + u64 stateHash
        // (the adoption guard). Missing == pre-section pak (the ::tour::World
        // rebuilds; absent-tolerant like the v20+ siblings); present must
        // end the blob exactly. cookedStaticBvhOut == null validates and
        // skips (listers/tools).
        if (c.off < c.img.size()) {
            const uint32_t payloadLen = c.u32();
            if (!c.ok || payloadLen > c.img.size() - c.off ||
                c.img.size() - c.off - payloadLen < 12 + 4 + size_t(nodeCount) * 4)
                return fail("bad scene static-bvh section framing");
            const uint8_t* bvhPayload = c.img.data() + c.off;
            c.off += payloadLen;
            const uint32_t bakedNodeCount = c.u32();
            const uint32_t hashLo = c.u32();
            const uint32_t hashHi = c.u32();
            if (!c.ok)
                return fail("truncated scene static-bvh section");
            const uint64_t stateHash =
                (static_cast<uint64_t>(hashHi) << 32) | static_cast<uint64_t>(hashLo);
            if (cookedStaticBvhOut) {
                std::string bvhErr;
                if (!tour::DeserializeBvh(std::span<const uint8_t>(bvhPayload, payloadLen),
                                          nodeCount,
                                          cookedStaticBvhOut->tree,
                                          bvhErr))
                    return fail("bad scene static-bvh: " + bvhErr);
                if (bakedNodeCount != nodeCount)
                    return fail("bad scene static-bvh: baked node count mismatch");
                cookedStaticBvhOut->stateHash = stateHash;
                cookedStaticBvhOut->bakedNodeCount = bakedNodeCount;
                cookedStaticBvhOut->present = true;
            }
            const uint32_t maskCount = c.u32();
            if (!c.ok || maskCount != nodeCount)
                return fail("bad scene receiver-mask count");
            EnsureNodeMetadata(scene);
            for (uint32_t n = 0; n < nodeCount; ++n)
                scene.metadata[n].lightLayerMask = c.u32();
            if (!c.ok)
                return fail("truncated scene receiver masks");
        }
        // Hierarchical-instance section (v23; APPENDED after the static-bvh
        // + receiver-mask tail so pre-v23 blobs — which end at the masks —
        // stay absent-tolerant). Missing == no instances; present must be
        // well-formed.
        if (c.off < c.img.size()) {
            const uint32_t count = c.u32();
            if (!c.ok || count > nodeCount)
                return fail("bad scene hierarchy-instance section");
            for (uint32_t i = 0; i < count; ++i) {
                ::tour::WorldPage::HierarchyInstanceRecord rec{};
                rec.hierarchyStart = c.u32();
                rec.hierarchyCount = c.u32();
                rec.translate.x = c.f32();
                rec.translate.y = c.f32();
                rec.translate.z = c.f32();
                rec.rotate.x = c.f32();
                rec.rotate.y = c.f32();
                rec.rotate.z = c.f32();
                rec.scale.x = c.f32();
                rec.scale.y = c.f32();
                rec.scale.z = c.f32();
                if (!c.ok || !rec.Fits(nodeCount) ||
                    !(std::isfinite(rec.translate.x) && std::isfinite(rec.translate.y) &&
                      std::isfinite(rec.translate.z) && std::isfinite(rec.rotate.x) &&
                      std::isfinite(rec.rotate.y) && std::isfinite(rec.rotate.z) &&
                      std::isfinite(rec.scale.x) && std::isfinite(rec.scale.y) &&
                      std::isfinite(rec.scale.z)))
                    return fail("bad scene hierarchy-instance record");
                if (hierarchyInstancesOut)
                    hierarchyInstancesOut->push_back(std::move(rec));
            }
        }
        if (c.off != c.img.size())
            return fail("scene blob trailing bytes mismatch");
    }
    // Pre-v4 blobs skip the tail wholesale: normalize the v6/v7 defaults.
    if (scene.ditherCloseup.empty())
        scene.ditherCloseup.assign(nodeCount, 0);
    if (scene.hidden.empty())
        scene.hidden.assign(nodeCount, 0);
    if (scene.castsVolumetricShadow.empty())
        scene.castsVolumetricShadow.assign(nodeCount, 0);
    ::tour::RebuildStaticCache(scene);
    // The blob parse pushed table rows directly (bulk load) — build
    // the derived per-node index once here.
    RebuildNodeRows(scene);
    ::tour::MarkAllRootsChanged(scene);
    ::tour::recalculateGlobalTransforms(scene);
    return true;
}

namespace {
// Scene blobs in index order ("#scene" first, then "#scene.N").
std::vector<const ::tour::PakTocEntry*> OrderedSceneEntries(const ::tour::PakReader& reader) {
    auto sceneEntries = reader.BlobsOfKind(::tour::PakAssetKind::Scene);
    std::sort(sceneEntries.begin(),
              sceneEntries.end(),
              [](const ::tour::PakTocEntry* a, const ::tour::PakTocEntry* b) {
                  const uint32_t ia = SceneBlobIndex(a->path);
                  const uint32_t ib = SceneBlobIndex(b->path);
                  if (ia != ib)
                      return ia < ib;
                  return a->path < b->path;
              });
    return sceneEntries;
}

} // namespace

// Cooked GI registry blob (u32 count | u32 kind | str name). smvk scope
// to match the header: shared by DeserializeCluster (registers into the
// loaded cluster) and inspection tools (no cluster needed).
bool ParseGiRegistryBlob(std::span<const uint8_t> payload,
                         std::vector<::tour::GiBinding>& out,
                         std::string& err) {
    Cursor c{payload, 0};
    const uint32_t count = c.u32();
    if (!c.ok || count > 1024) {
        err = "bad gi registry count";
        return false;
    }
    out.clear();
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t kind = c.u32();
        const std::string name = c.str();
        if (!c.ok || kind == 0 || kind > static_cast<uint32_t>(::tour::GiBinding::Kind::GiVolume) ||
            name.empty() || name.size() > 512) {
            err = "bad gi registry entry";
            return false;
        }
        out.push_back(::tour::GiBinding{static_cast<::tour::GiBinding::Kind>(kind), name});
    }
    if (!c.ok || c.off != payload.size()) {
        err = "gi registry trailing bytes mismatch";
        return false;
    }
    return true;
}

std::vector<PakSceneInfo> ListPakScenes(const ::tour::PakReader& reader, std::string* err) {
    std::vector<PakSceneInfo> out;
    for (const ::tour::PakTocEntry* e : OrderedSceneEntries(reader)) {
        ::tour::TransformHierarchy tmp;
        std::string name, perr;
        // Structure-only listing: the skeleton out-params stay null, so a
        // v14 scene blob with a skeleton must not hard-fail here - the
        // listing only wants names + node counts (the real load happens
        // in DeserializeCluster WITH the skeleton params). ParseSceneBlob
        // tolerates skeletonOut == nullptr by VALIDATING-AND-SKIPPING the
        // section (the same absent-section semantics).
        if (!ParseSceneBlob(reader.Payload(*e), tmp, name, nullptr, perr, nullptr, nullptr)) {
            if (err)
                *err = e->path + ": " + perr;
            return {};
        }
        out.push_back(PakSceneInfo{name, e->path, static_cast<uint32_t>(tmp.hierarchy.size())});
    }
    return out;
}

// Peek a scene blob's mesh-pair section (dense node, pak id) and return the
// set of referenced MESH pak ids (a bitmap over the pak's mesh entries). The
// shared blob pool writes each mesh ONCE; a scene references a SUBSET by pak
// id, so the deserializer uploads only those — never the whole pak's mesh set
// (which, across a partitioned multi-scene pak, would overflow the heap).
static std::vector<uint8_t> PeekSceneMeshPakIds(std::span<const uint8_t> payload,
                                                size_t meshCount,
                                                std::vector<uint8_t>* materials) {
    std::vector<uint8_t> refs(meshCount, 0);
    Cursor c{payload, 0};
    const uint32_t nodeCount = c.u32();
    if (!c.ok || nodeCount == 0 || nodeCount > 16 * 1024 * 1024)
        return refs;
    // Skip the hierarchy (5 i32) + transforms (16 f32) sections: 84 bytes/node.
    c.off = 4 + uint64_t(nodeCount) * 84ull;
    if (c.off + 4 > payload.size())
        return refs;
    const uint32_t meshPairCount = c.u32();
    for (uint32_t i = 0; i < meshPairCount; ++i) {
        c.u32(); // dense node id
        const uint32_t pakId = c.u32();
        if (!c.ok)
            return refs;
        if (pakId < refs.size())
            refs[pakId] = 1;
    }
    if (materials) {
        const auto count = c.u32();
        for (uint32_t i = 0; i < count && c.ok; ++i) {
            c.u32();
            const auto id = c.u32();
            if (c.ok && id < materials->size())
                (*materials)[id] = 1;
        }
    }
    return refs;
}

bool LoadPageBakes(::tour::WorldPage& page,
                   const ::tour::PakReader& reader,
                   uint32_t sceneIndex,
                   std::string& err,
                   const std::shared_ptr<const ::tour::PakImage>& imagePin) {
    auto fail = [&](const std::string& reason) {
        err = reason;
        return false;
    };
    // --- Bake payloads (GI/cubemap content riding as Texture blobs) ------
    // sggi/sgrv/givolume/manifests/sglm + cubemap manifests/KTX2s ALL under
    // gi/ (the canonical bake-asset home — cubemaps at gi/cubemaps/<id>.*,
    // the id-keyed capture-set paths): CLUSTER-OWNED payload bytes (the
    // entity home — see ::tour::WorldPage::bakePayloads / ::tour::World::ReadBakeBytes),
    // never RHI textures. Excluded from the texture passes below (the
    // KTX decoder would fail the non-KTX ones anyway; the
    // CubemapLibrary decodes the cubemap KTX2s itself, so the old
    // double-decode dies too).
    const auto isBakePath = [](const std::string& p) { return p.rfind("gi/", 0) == 0; };
    if (::tour::HasIndependentWorlds(reader)) {
        const auto scenes = ListPakScenes(reader, &err);
        if (sceneIndex >= scenes.size() || scenes[sceneIndex].name.empty())
            return fail("invalid independent world index or name");
        page.independentWorldStem = ::tour::SceneBakeStem(scenes[sceneIndex].name);
    }
    const auto& stem = page.independentWorldStem;
    if (!stem.empty() && reader.Find(::tour::PakAssetKind::Gi, ::tour::GiRegistryPath({})))
        return fail("independent worlds with shared GI bindings require a recook");
    if (const auto* registry =
            reader.Find(::tour::PakAssetKind::Gi, ::tour::GiRegistryPath(stem))) {
        std::string reason;
        if (!ParseGiRegistryBlob(reader.Payload(*registry), page.giBindings, reason))
            return fail("gi registry rejected: " + reason);
    }
    std::unordered_set<std::string> ownedBakes;
    if (!stem.empty()) {
        if (const auto* plan =
                reader.Find(::tour::PakAssetKind::Plan, ::tour::GiRegistryPath(stem))) {
            auto paths = reader.Payload(*plan);
            while (!paths.empty()) {
                const auto end = std::find(paths.begin(), paths.end(), uint8_t(0));
                if (end == paths.end() || end == paths.begin())
                    return fail("invalid world bake path list");
                const size_t length = size_t(end - paths.begin());
                ownedBakes.emplace(reinterpret_cast<const char*>(paths.data()), length);
                paths = paths.subspan(length + 1);
            }
        }
    }
    const std::string worldPrefix = "gi/" + stem + ".";
    bool bakeBorrowedAny = false;
    for (const auto& entry : reader.Entries()) {
        const auto* e = &entry;
        if (e->kind != ::tour::PakAssetKind::Texture || !isBakePath(e->path))
            continue;
        // Filter before decompressing. DDGI uses scoped filenames, while
        // captures and volumes keep the canonical paths inside their manifests.
        if (!stem.empty()) {
            const bool worldBake = e->path.ends_with(".ddgipage") ||
                                   e->path.ends_with(".ddgimanifest") ||
                                   e->path.ends_with(".rayhulls");
            if (worldBake ? !e->path.starts_with(worldPrefix) : !ownedBakes.contains(e->path))
                continue;
        }
        ::tour::PakTexturePayload p;
        const bool v4 = ::tour::ParseTexturePayloadV4(reader.Payload(*e), p);
        if (!v4 && !::tour::ParseTexturePayload(reader.Payload(*e), p)) {
            // Not a texture-envelope payload (foreign blob): skip.
            continue;
        }
        if ((e->flags & ::tour::PakEntryFlag_Lz4) != 0 || !imagePin) {
            // LZ4 entries decompress into the READER's cache (reader
            // lifetime, not the pinned image) — and without an image pin
            // there is nothing to borrow from: own a copy either way.
            ::tour::WorldPage::BakePayload bp;
            bp.owned.assign(p.ktxBytes.begin(), p.ktxBytes.end());
            page.AddBakePayload(e->path, std::move(bp.owned));
        } else {
            // Uncompressed + pinned image: the payload span borrows the
            // pak IMAGE — pin it on the cluster (same contract as the
            // digest tails) and keep the span zero-copy.
            page.AddBakePayloadBorrowed(e->path, p.ktxBytes);
            bakeBorrowedAny = true;
        }
    }
    if (bakeBorrowedAny)
        page.PinPakImage(imagePin);
    return true;
}

} // namespace smvk

namespace tour {
struct DistrictUpload {
    std::unique_ptr<WorldPage> page;
    std::shared_ptr<const PakImage> source;
    struct MeshBatch {
        std::vector<smvk::StaticGeometrySource> sources;
        std::vector<WorldPageStaticMeshHandle> rows;
    } meshes, proxies;
    std::vector<uint8_t> proxyBlob;
    std::vector<WorldPageStaticMeshHandle> proxyBases;
    struct Binding {
        WorldPageMaterialHandle handle;
        std::array<std::string, 6> uris;
    };
    std::vector<Binding> bindings;
    GeometryCopyQueue copies;
    TextureStreamer::InitialCaps caps{};

    void PackProxy(WorldPageStaticMeshHandle base,
                   const smvk::StaticGeometrySource& original,
                   std::span<const glm::vec3> positions,
                   std::span<const uint32_t> indices) {
        // Do the AoS conversion here, before the worker hands over the slab.
        smvk::StaticGeometrySource src{};
        src.posSrc = proxyBlob.size();
        src.shadeSrc = src.posSrc + positions.size_bytes();
        src.idxSrc = src.shadeSrc + positions.size() * sizeof(PackedVertexShading);
        src.vertexCount = uint32_t(positions.size());
        src.indexCount = uint32_t(indices.size());
        src.aabbMin = original.aabbMin;
        src.aabbMax = original.aabbMax;
        static_assert(sizeof(PackedVertexPosition) == sizeof(glm::vec3));
        proxyBlob.resize(src.idxSrc + indices.size_bytes());
        MeshVertex vertex{};
        PackedVertexPosition p;
        PackedVertexShading shading;
        PackedVertexLightmap lm;
        for (size_t i = 0; i < positions.size(); ++i) {
            vertex.pos = positions[i];
            PackMeshVertex(vertex, p, shading, lm);
            std::memcpy(proxyBlob.data() + src.posSrc + i * sizeof(p), &p, sizeof(p));
            std::memcpy(
                proxyBlob.data() + src.shadeSrc + i * sizeof(shading), &shading, sizeof(shading));
        }
        std::memcpy(proxyBlob.data() + src.idxSrc, indices.data(), indices.size_bytes());
        proxies.sources.push_back(src);
        proxyBases.push_back(base);
    }
};

struct DistrictBatch {
    bool fullCutouts = false;
    DistrictUploadPtr initial;
    struct Texture {
        std::string uri;
        PakTexturePayload payload;
        smvk::TextureStreamMeta meta;
        bool hasMeta = false;
        bool opacity = false;
    };
    std::vector<Texture> textures;
    struct Image {
        std::unique_ptr<ktxTexture2, decltype(&ktxTexture2_Destroy)> data;
        size_t bytes;
    };
    std::vector<Image> decoded;
    size_t next = 0;
    size_t cursor = 0;
};
void DistrictDelete::operator()(DistrictBatch* b) const {
    delete b;
}
void DistrictDelete::operator()(DistrictUpload* p) const {
    delete p;
}
} // namespace tour

namespace smvk {

static std::unique_ptr<::tour::WorldPage> ReadCluster(
    ResourceManager* ctx,
    const ::tour::PakReader& reader,
    std::string* err,
    uint32_t sceneIndex,
    ::tour::TextureStreamer* streamer,
    std::shared_ptr<const tour::PakImage> imagePin,
    const ExternalTextureResolver* externalTexture,
    size_t sceneNodeBudget,
    size_t textureMaxThreads,
    bool localUploadDrain,
    ::tour::DistrictBatch*
        district) { // Failure after textures/meshes were queued in the upload streamer
    // leaves transfer command buffers + graphics acquire barriers
    // referencing the partial cluster's VkImages/VkBuffers. The cluster
    // is destroyed on return, so drain the streamer first: flush submits
    // the batches while the images are still alive, wait retires them,
    // and only then may the holders be torn down. Without this the
    // deferred destroy runs immediately (no graphics submit yet at load
    // time) while the upload is still in flight -> VUID-vkDestroyImage-
    // 01000 + a driver AV in the next submitState's vkCmdPipelineBarrier2
    // on the dead VkImage (see Bistro pak fallback crash).
    auto fail = [&](const std::string& msg) -> std::unique_ptr<::tour::WorldPage> {
        if (err)
            *err = msg;
        std::cerr << "DeserializeCluster: " << msg << std::endl;
        // Worker decode has no context, GPU allocations or outstanding transfers.
        if (ctx) {
            if (localUploadDrain)
                ctx->WaitForUploadsLocal();
            else
                ctx->WaitForUploads();
        }
        return nullptr;
    };

    auto cluster = std::make_unique<::tour::WorldPage>(ctx);
    if (sceneNodeBudget)
        cluster->m_hierarchy.ReserveNodeSlots(sceneNodeBudget);

    // --- Textures first (materials resolve URIs against them) ---------------
    // Two lists: digest entries (Texture blobs carrying a tail digest —
    // objects + coarse-mip tail upload, streamer-registered when a
    // streamer is present) and legacy entries (digest-less blobs, e.g.
    // bakery-appended cubemaps — today's ktx-parse full-resident path).
    // Payload spans borrow the reader image, which outlives this call by
    // contract; the streamer's demand upgrades borrow PAST this call —
    // those payloads stay pinned on the cluster below.
    const auto texEntries = reader.BlobsOfKind(::tour::PakAssetKind::Texture);
    std::string bakeError;
    if (!LoadPageBakes(*cluster, reader, sceneIndex, bakeError, imagePin))
        return fail(bakeError);
    const auto& stem = cluster->independentWorldStem;

    using TexLoad = ::tour::DistrictBatch::Texture;
    std::vector<TexLoad> digestLoads;
    std::vector<TexLoad> legacyLoads;
    digestLoads.reserve(texEntries.size());
    legacyLoads.reserve(texEntries.size());
    for (const ::tour::PakTocEntry* e : texEntries) {
        // Compatibility with paks cooked before Anim had its own TOC kind:
        // those clips were encoded as Texture envelopes for VFS access.
        // New paks store raw clips under ::tour::PakAssetKind::Anim instead.
        if (e->path.size() >= 5 && e->path.compare(e->path.size() - 5, 5, ".anim") == 0)
            continue;
        if (e->path.starts_with("gi/"))
            continue; // bake payload, harvested above
        ::tour::PakTexturePayload p;
        bool v4 = ::tour::ParseTexturePayloadV4(reader.Payload(*e), p);
        if (!v4 && !::tour::ParseTexturePayload(reader.Payload(*e), p))
            return fail("malformed texture payload: " + e->path);
        TexLoad t{p.uri.empty() ? e->path : p.uri, p, {}, false};
        if (v4 && !p.digest.empty()) {
            if (!::tour::ParseTextureDigest(p.digest, t.meta))
                return fail("malformed texture digest: " + e->path);
            t.hasMeta = true;
        }
        if (district)
            district->textures.push_back(std::move(t));
        else
            ((streamer && t.hasMeta) ? digestLoads : legacyLoads).push_back(std::move(t));
    }
    // Borrowed payloads need the cluster pin (demand upgrades run
    // post-load against the reader image).
    if (district || !digestLoads.empty()) {
        if (!imagePin)
            return fail("digest textures need the pak image pin");
        cluster->PinPakImage(std::move(imagePin));
    }
    if (!district)
        std::cerr << "DeserializeCluster: textures: " << digestLoads.size()
                  << " digest (tail-only) + " << legacyLoads.size() << " legacy (full)"
                  << (streamer ? " [streamer]" : " [no streamer]") << std::endl;
    // Digest list: parallel tail-split creation — the worker parses +
    // transcodes (as the legacy path) but uploads ONLY the tail
    // [tailFirstMip, end) and registers with the streamer for demand
    // upgrades. Payload bytes stay borrowed (pinned above).
    ParallelTextureStats digestStats;
    const auto matEntries = reader.BlobsOfKind(::tour::PakAssetKind::Material);
    const std::string materialPrefix = stem.empty() ? "" : stem + "/";
    std::unordered_map<int, Holder<TextureHandle>> digestHolders;
    if (!digestLoads.empty()) {
        std::unordered_set<std::string> opacityInputs;
        if (streamer->GetConfig().preferFullCutouts) {
            for (const auto* e : matEntries) {
                if (!e->path.starts_with(materialPrefix))
                    continue;
                Cursor c{reader.Payload(*e), 0};
                const auto p = c.materialPrefix();
                if (p.alpha != uint32_t(::tour::AlphaMode::Mask))
                    continue;
                const auto base = c.str();
                for (int k = 1; k < 5; ++k)
                    c.skipStr();
                const auto casts = c.u32();
                if (c.ok && casts && !base.empty() && p.values.layerMaterials.w <= 1)
                    opacityInputs.insert(base);
            }
        }
        std::vector<KtxTailJob> jobs;
        jobs.reserve(digestLoads.size());
        for (size_t i = 0; i < digestLoads.size(); ++i) {
            const auto& t = digestLoads[i];
            jobs.push_back(KtxTailJob{
                static_cast<int>(i),
                t.meta.tailFirstMip,
                t.payload.ktxBytes.data(),
                t.payload.ktxBytes.size(),
                t.uri,
                opacityInputs.contains(t.uri),
            });
        }
        streamer->TrackPage(*cluster);
        digestHolders = LoadStreamingTailTexturesParallel(
            *ctx, jobs, streamer, {}, &digestStats, textureMaxThreads);
        if (digestStats.failed > 0)
            std::cerr << "DeserializeCluster: " << digestStats.failed
                      << " digest texture(s) failed to load" << std::endl;
    }
    // Legacy list: parallel ktx decode + full upload (today's path).
    ParallelTextureStats texStats;
    std::unordered_map<int, Holder<TextureHandle>> holders;
    if (!legacyLoads.empty()) {
        std::vector<KtxMemoryJob> jobs;
        jobs.reserve(legacyLoads.size());
        for (size_t i = 0; i < legacyLoads.size(); ++i) {
            const auto& t = legacyLoads[i];
            jobs.push_back(KtxMemoryJob{
                static_cast<int>(i),
                t.payload.ktxBytes.data(),
                t.payload.ktxBytes.size(),
                t.uri,
            });
        }
        holders = LoadKtxTexturesParallelMemory(*ctx, jobs, {}, &texStats, textureMaxThreads);
        if (texStats.failed > 0)
            std::cerr << "DeserializeCluster: " << texStats.failed << " texture(s) failed to load"
                      << std::endl;
    }
    // Digest + legacy holds land in the cluster pools identically (uri +
    // sampler registration). SetTextureSource copies survive only when no
    // streamer is present: the streamer path borrows the pinned pak image
    // instead of duplicating every payload.
    for (size_t i = 0; i < digestLoads.size(); ++i) {
        const auto it = digestHolders.find(static_cast<int>(i));
        if (it == digestHolders.end())
            continue; // failed; materials referencing it fall back to empty
        const auto& t = digestLoads[i];
        TextureHandle rhi = it->second;
        cluster->textures.create(std::move(it->second));
        cluster->RegisterTextureUri(t.uri, rhi);
        cluster->RegisterTextureSampler(t.uri,
                                        TextureSamplerDesc{
                                            t.payload.magFilter,
                                            t.payload.minFilter,
                                            t.payload.wrapS,
                                            t.payload.wrapT,
                                        });
    }
    for (size_t i = 0; i < legacyLoads.size(); ++i) {
        const auto it = holders.find(static_cast<int>(i));
        if (it == holders.end())
            continue; // failed; materials referencing it fall back to empty
        const auto& t = legacyLoads[i];
        TextureHandle rhi = it->second;
        cluster->textures.create(std::move(it->second));
        cluster->RegisterTextureUri(t.uri, rhi);
        cluster->RegisterTextureSampler(t.uri,
                                        TextureSamplerDesc{
                                            t.payload.magFilter,
                                            t.payload.minFilter,
                                            t.payload.wrapS,
                                            t.payload.wrapT,
                                        });
        if (!streamer) {
            cluster->SetTextureSource(
                t.uri, std::vector<uint8_t>(t.payload.ktxBytes.begin(), t.payload.ktxBytes.end()));
        }
    }

    const auto meshEntries = reader.BlobsOfKind(::tour::PakAssetKind::Mesh);
    // The scene's blob + the referenced-mesh set (the shared blob pool): a
    // partitioned multi-scene pak writes each mesh once and each scene
    // references a SUBSET by pak id. Peek the scene's mesh references up
    // front so only ITS meshes upload — never the whole pak's mesh set.
    const auto sceneEntries = OrderedSceneEntries(reader);
    if (sceneEntries.empty())
        return fail("pak contains no Scene blob");
    if (sceneIndex >= sceneEntries.size())
        return fail("scene index " + std::to_string(sceneIndex) + " out of range (" +
                    std::to_string(sceneEntries.size()) + " scene(s) in pak)");
    // Shared material tables are pak-wide too. A district must not
    // expand all images (including other districts' dependency paks).
    std::vector<uint8_t> materialRefs(district ? matEntries.size() : 0);
    std::vector<uint8_t> meshReferenced =
        PeekSceneMeshPakIds(reader.Payload(*sceneEntries[sceneIndex]),
                            meshEntries.size(),
                            district ? &materialRefs : nullptr);
    // --- Materials ------------------------------------------------------------
    std::vector<::tour::WorldPageMaterialHandle> matByPakId;
    std::unordered_set<std::string> requiredTextures, cutouts;
    matByPakId.reserve(matEntries.size());
    for (const ::tour::PakTocEntry* e : matEntries) {
        // Scene material indices are pak-wide. Retain the slot, but only
        // register the selected world's variant under the source URI.
        if (!e->path.starts_with(materialPrefix) ||
            (district && !materialRefs[matByPakId.size()])) {
            matByPakId.emplace_back();
            continue;
        }
        Cursor c{reader.Payload(*e), 0};
        // ::tour::Material blob, strict: the CURRENT ::tour::MaterialValues layout and
        // ALL trailing fields (texture URIs, castsShadows). Paks are
        // cooked artifacts of this build — older layouts fail loudly and
        // get recooked; no runtime tolerance of stale shapes.
        auto [uri, values, shading, alpha, cutoff, ds] = c.materialPrefix();
        if (!c.ok)
            return fail("truncated material values (pak cooked with an "
                        "older layout - recook the pak): " +
                        e->path);
        std::string texUris[5];
        for (int k = 0; k < 5; ++k)
            texUris[k] = c.str();
        if (!c.ok)
            return fail("truncated material blob: " + e->path);
        // castsShadows trailer (after the texture URIs).
        const uint32_t cs = c.u32();
        if (!c.ok)
            return fail("truncated material blob (missing castsShadows; "
                        "stale pak - recook the pak): " +
                        e->path);
        const bool castsShadows = cs != 0;
        // Shader-LOD policy trailer (after castsShadows; see
        // ::tour::ShaderLodPolicy). Strict like every other trailing field:
        // stale paks fail loudly and get recooked, no silent defaults.
        const uint32_t svl = c.u32();
        if (!c.ok)
            return fail("truncated material blob (missing shaderLod; "
                        "stale pak - recook the pak): " +
                        e->path);
        const bool allowFarVertexLit = svl != 0;
        // Far-quality trailer (after the policy; see ::tour::ShaderLodQuality).
        // Same strictness: stale paks fail loudly, no silent defaults.
        ::tour::ShaderLodQuality farQuality{};
        const uint32_t fqSpec = c.u32();
        const uint32_t fqNorm = c.u32();
        if (!c.ok)
            return fail("truncated material blob (missing farQuality; "
                        "stale pak - recook the pak): " +
                        e->path);
        farQuality.specular = fqSpec != 0;
        farQuality.normalMap = fqNorm != 0;
        std::string cavityUri;
        if (c.off < c.img.size()) {
            cavityUri = c.str();
            if (!c.ok)
                return fail("truncated cavity texture URI in material blob: " + e->path);
        }

        // Exact ::tour::MaterialValues round-trip: everything (factors, params,
        // ambient) is preserved verbatim except the texture slots, which
        // are session-local RHI indices at cook time and must be remapped
        // to the freshly-uploaded handles. A URI with no blob in THIS pak
        // goes to the EXTERNAL resolver first (a dependency pak owns it —
        // the multi-pak ownership exclude); only an unresolved ref keeps
        // the empty slot.
        auto texSlot = [&](const std::string& u) -> int32_t {
            if (u.empty())
                return -1;
            auto hit = cluster->FindTextureByUri(u);
            if (hit && !hit->empty())
                return static_cast<int32_t>(hit->index());
            if (externalTexture && *externalTexture) {
                (*externalTexture)(*cluster, u);
                auto resolved = cluster->FindTextureByUri(u);
                if (resolved && !resolved->empty())
                    return static_cast<int32_t>(resolved->index());
            }
            return -1;
        };
        values.textures[0] = texSlot(texUris[0]);
        values.textures[1] = texSlot(texUris[1]);
        values.textures[2] = texSlot(texUris[2]);
        values.textures[3] = texSlot(texUris[3]);
        values.textures2[0] = texSlot(texUris[4]);
        values.textures2[1] = texSlot(cavityUri);

        const ::tour::WorldPageMaterialHandle h = cluster->CreateMaterialFromValues(
            values,
            shading <= 2 ? static_cast<::tour::ShadingModel>(shading)
                         : ::tour::ShadingModel::DefaultLit,
            alpha <= 2 ? static_cast<::tour::AlphaMode>(alpha) : ::tour::AlphaMode::Opaque,
            cutoff,
            ds != 0,
            castsShadows,
            allowFarVertexLit,
            farQuality);
        if (!h.valid())
            return fail("CreateMaterial failed for: " + uri);
        if (district) {
            if (district->fullCutouts && alpha == uint32_t(::tour::AlphaMode::Mask) &&
                castsShadows && values.layerMaterials.w <= 1)
                cutouts.insert(texUris[0]);
            auto& binding = district->initial->bindings.emplace_back();
            binding.handle = h;
            for (size_t j = 0; j < binding.uris.size(); ++j) {
                binding.uris[j] = std::move(j < 5 ? texUris[j] : cavityUri);
                if (!binding.uris[j].empty())
                    requiredTextures.insert(binding.uris[j]);
            }
        }
        cluster->RegisterMaterialUri(uri, h);
        matByPakId.push_back(h);
    }

    if (district) {
        // The texture table is pak-wide. Decode only this page's bindings.
        std::erase_if(district->textures,
                      [&](const auto& t) { return !requiredTextures.contains(t.uri); });
        for (auto& t : district->textures)
            t.opacity = cutouts.contains(t.uri);
    }

    // Validate the mesh blobs before queuing any of their GPU copies.
    // UploadStaticMeshesDirect addresses cooked streams in the pak image,
    // with one copy table per populated heap. The RHI selects staging
    // capacity per table and submits each chunk with its own barriers.
    // A directly referenced LOD must be resident. Avoid a synchronous
    // self-heal promotion (and therefore an upload) on a CPU worker.
    const auto directRefs = district ? meshReferenced : std::vector<uint8_t>{};
    // A flat `source -p` mesh-asset reference lists only the LOD-0 base in the
    // node->mesh table, so the LOD siblings are never marked referenced and
    // their LodInfo + payload are dropped at load — RebuildLodChains then builds
    // single-level chains and every instance draws full detail. Walk each mesh
    // header once to recover (groupId, lodIndex) and mark a referenced base's
    // siblings referenced too. (Meshes owned by OTHER scenes in the shared blob
    // pool stay unreferenced: their base lodIndex is 0 but unreferenced, so this
    // loop never promotes them.)
    {
        struct LodHeader {
            uint32_t groupId = 0;
            uint32_t lodIndex = 0;
            bool valid = false;
        };
        std::vector<LodHeader> headers(meshEntries.size());
        for (size_t mi = 0; mi < meshEntries.size(); ++mi) {
            Cursor c{reader.Payload(*meshEntries[mi]), 0};
            c.str(); // uri
            const uint32_t vc = c.u32();
            const uint32_t ic = c.u32();
            const uint32_t sc = c.u32();
            if (!c.ok || vc > 16 * 1024 * 1024 || ic > 64 * 1024 * 1024 || sc > 4096)
                continue;
            for (uint32_t s = 0; s < sc; ++s) {
                c.u32(); // firstIndex
                c.u32(); // indexCount
                c.i32(); // baseVertex
            }
            c.vec3(); // aabbMin
            c.vec3(); // aabbMax
            c.f32();  // sphere
            c.u32();  // topology
            headers[mi].groupId = c.u32();
            headers[mi].lodIndex = c.u32();
            headers[mi].valid = c.ok;
        }
        std::unordered_map<uint32_t, std::vector<uint32_t>> siblingsOf;
        for (size_t mi = 0; mi < meshEntries.size(); ++mi) {
            if (!headers[mi].valid || headers[mi].lodIndex == 0u)
                continue;
            siblingsOf[headers[mi].groupId].push_back(uint32_t(mi));
        }
        for (size_t mi = 0; mi < meshEntries.size(); ++mi) {
            if (!meshReferenced[mi] || !headers[mi].valid || headers[mi].lodIndex != 0u)
                continue;
            const auto it = siblingsOf.find(headers[mi].groupId);
            if (it != siblingsOf.end())
                for (uint32_t sj : it->second)
                    meshReferenced[sj] = 1u;
        }
    }
    struct MeshMeta {
        std::string uri;
        // The owning TOC entry's file-absolute offset (Stage 6: the
        // page-based promote rebases the stream offsets by this).
        uint64_t entryOffset = 0;
        float sphere = 0.0f;
        uint32_t lmChunk = 0;
        std::vector<glm::vec4> lmXforms;
        LodInfo lod;
        CookedMeshlets meshlets;
        std::vector<::tour::PackedSkinInfluences> skin;
        // Optional impostor RT proxy (sparse): positions-only soup + u32
        // indices. Empty = no proxy (the common case).
        std::vector<glm::vec3> impostorPositions;
        std::vector<uint32_t> impostorIndices;
        std::span<const uint8_t> canopyPayload;
    };
    std::vector<StaticGeometrySource> directs;
    std::vector<MeshMeta> meshMetas;
    std::vector<::tour::WorldPageStaticMeshHandle> meshByPakId;
    // ::tour::Geometry-LOD streaming (geometry_streamer.h): the pak id -> uri
    // table for DEFERRED siblings (empty string where the pak id
    // uploaded). Kept pak-id-aligned with meshByPakId so the scene-link
    // self-heal below can patch handles after a promote.
    std::vector<std::string> deferredByPakId;
    directs.reserve(meshEntries.size());
    meshMetas.reserve(meshEntries.size());
    meshByPakId.reserve(meshEntries.size());
    deferredByPakId.reserve(meshEntries.size());
    for (size_t mi = 0; mi < meshEntries.size(); ++mi) {
        const ::tour::PakTocEntry* e = meshEntries[mi];
        // Not referenced by this scene (the shared blob pool's other
        // scenes own it): leave an empty handle + no payload, keeping the
        // pak-id alignment of meshByPakId.
        if (!meshReferenced[mi]) {
            directs.push_back(StaticGeometrySource{});
            meshMetas.push_back(MeshMeta{});
            continue;
        }
        Cursor c{reader.Payload(*e), 0};
        const std::string uri = c.str();
        const uint32_t vertexCount = c.u32();
        const uint32_t indexCount = c.u32();
        const uint32_t surfaceCount = c.u32();
        // A zero-vertex mesh is a DEGENERATE (empty) primitive, not a
        // corrupt header: the importer removed every face. It is passed
        // through to UploadStaticGeometry, which produces an empty mesh
        // (a valid handle that draws nothing) instead of failing the
        // whole cluster load. Only the truly insane extents stay fatal.
        if (!c.ok || vertexCount > 16 * 1024 * 1024 || indexCount > 64 * 1024 * 1024 ||
            surfaceCount > 4096)
            return fail("truncated/insane mesh header: " + e->path);
        ::tour::MeshData upload;
        upload.surfaces.reserve(surfaceCount);
        for (uint32_t s = 0; s < surfaceCount; ++s) {
            ::tour::Surface surf;
            surf.firstIndex = c.u32();
            surf.indexCount = c.u32();
            surf.baseVertex = c.i32();
            upload.surfaces.push_back(surf);
        }
        upload.aabbMin = c.vec3();
        upload.aabbMax = c.vec3();
        const float sphere = c.f32();
        const uint32_t topology = c.u32();
        if (topology != static_cast<uint32_t>(PrimitiveTopology::TriangleList))
            return fail("unsupported mesh topology in: " + e->path);
        LodInfo lod;
        lod.groupId = c.u32();
        lod.lodIndex = c.u32();
        lod.candidateCount = c.u32();
        lod.simplifyError = c.f32();
        lod.screenThreshold = c.f32();
        lod.triCount = c.u32();
        lod.acmr = c.f32();
        lod.shadowOnly = c.u32() != 0u;
        const uint32_t lmChunk = c.u32();
        const uint32_t lmXformCount = c.u32();
        std::vector<glm::vec4> lmXforms;
        if (!c.ok || lmXformCount > 1024 * 1024)
            return fail("truncated/corrupt mesh lightmap transforms: " + e->path);
        lmXforms.reserve(lmXformCount);
        for (uint32_t i = 0; i < lmXformCount; ++i) {
            glm::vec4 xf;
            xf.x = c.f32();
            xf.y = c.f32();
            xf.z = c.f32();
            xf.w = c.f32();
            if (!c.ok)
                return fail("truncated mesh lightmap transforms: " + e->path);
            lmXforms.push_back(xf);
        }
        if (!c.ok)
            return fail("truncated mesh metadata: " + e->path);
        // Packed-SoA payload: the exact GPU heap streams (::tour::PackedVertexPosition[] +
        // ::tour::PackedVertexShading[] + optional ::tour::PackedVertexLightmap[] + u32[])
        // addressed by blob-relative offsets. NO vertices are materialized
        // here — the upload phase passes the offsets straight to
        // UploadStaticMeshesDirect (pure offset math into the pak image).
        // Strict: a blob without a KNOWN layout marker is a stale pak —
        // hard fail (magic-gated, recook from zero; marker 1 = the old
        // interleaved 24-byte shading, marker 2 = the split lightmap
        // stream).
        const uint32_t layout = c.u32();
        if (!c.ok || layout != 2u)
            return fail("unsupported mesh blob layout (stale pak - "
                        "recook from zero): " +
                        e->path);
        const uint64_t posOff = c.u64();
        const uint64_t shadeOff = c.u64();
        const uint64_t lmOff = c.u64();
        const uint64_t idxOff = c.u64();
        if (!c.ok)
            return fail("truncated mesh payload header: " + e->path);
        // Direct addressing: the streams must be pak-image subspans —
        // the cooker stores mesh blobs uncompressed.
        if (e->flags & ::tour::PakEntryFlag_Lz4)
            return fail("mesh blob compressed (recook from zero): " + e->path);
        const size_t posBytes =
            static_cast<size_t>(vertexCount) * sizeof(::tour::PackedVertexPosition);
        const size_t shadeBytes =
            static_cast<size_t>(vertexCount) * sizeof(::tour::PackedVertexShading);
        const size_t lmBytes =
            lmOff != 0 ? static_cast<size_t>(vertexCount) * sizeof(::tour::PackedVertexLightmap)
                       : 0;
        const size_t idxBytes = static_cast<size_t>(indexCount) * sizeof(uint32_t);
        const auto fits = [&](uint64_t offset, size_t bytes) {
            return offset <= c.img.size() && bytes <= c.img.size() - offset;
        };
        if (!fits(posOff, posBytes) || !fits(shadeOff, shadeBytes) || !fits(lmOff, lmBytes) ||
            !fits(idxOff, idxBytes))
            return fail("mesh stream ranges overrun blob: " + e->path);
        // The meshlet trailer follows the index stream.
        c.off = static_cast<size_t>(idxOff) + idxBytes;
        directs.push_back(StaticGeometrySource{
            e->offset + posOff,
            e->offset + shadeOff,
            0, // lightmaps retired: lmSrc is a no-op (the stream is never uploaded)
            e->offset + idxOff,
            vertexCount,
            indexCount,
            upload.aabbMin,
            upload.aabbMax,
        });
        // Trailing meshlet section. The cooker ALWAYS writes it (possibly
        // count 0), so a missing or malformed trailer is a stale/corrupt
        // pak: hard fail. Meshlets are a COOKED artifact — the runtime
        // never rebuilds them; a mesh without cooked meshlets draws direct
        // (unculled) until the pak is recooked.
        CookedMeshlets cooked;
        {
            if (c.off >= c.img.size())
                return fail("mesh blob has no meshlet trailer (stale pak - "
                            "recook the pak): " +
                            e->path);
            const uint32_t meshletCount = c.u32();
            if (!c.ok || meshletCount > 1024 * 1024)
                return fail("corrupt meshlet trailer: " + e->path);
            cooked.meshlets.reserve(meshletCount);
            for (uint32_t m = 0; m < meshletCount; ++m) {
                Meshlet ml;
                ml.vertexOffset = c.u32();
                ml.vertexCount = c.u32();
                ml.triangleOffset = c.u32();
                ml.triangleCount = c.u32();
                ml.boundCenter = c.vec3();
                ml.boundRadius = c.f32();
                ml.coneApex = c.vec3();
                ml.coneAxis = c.vec3();
                ml.coneCutoff = c.f32();
                if (!c.ok || ml.vertexCount > 255 || ml.triangleCount > 512)
                    return fail("corrupt meshlet trailer: " + e->path);
                cooked.meshlets.push_back(ml);
            }
            const uint32_t vertCount = c.u32();
            if (!c.ok || vertCount > 64 * 1024 * 1024)
                return fail("corrupt meshlet trailer: " + e->path);
            cooked.vertices.reserve(vertCount);
            for (uint32_t v = 0; v < vertCount; ++v)
                cooked.vertices.push_back(c.u32());
            const uint32_t triBytes = c.u32();
            if (!c.ok || triBytes > 256 * 1024 * 1024 || c.off + triBytes > c.img.size())
                return fail("corrupt meshlet trailer: " + e->path);
            cooked.triangles.assign(c.img.data() + c.off, c.img.data() + c.off + triBytes);
            c.off += triBytes;
            cooked.maxLocalVertex = c.u32();
            if (!c.ok)
                return fail("corrupt meshlet trailer: " + e->path);
            // Cross-check windows against the payload sizes.
            for (const Meshlet& ml : cooked.meshlets) {
                if ((size_t)ml.vertexOffset + ml.vertexCount > cooked.vertices.size() ||
                    (size_t)ml.triangleOffset + (size_t)ml.triangleCount * 3 >
                        cooked.triangles.size()) {
                    return fail("corrupt meshlet trailer: " + e->path);
                }
            }
        }
        // Trailing skin-stream section (the Northlight data path; the
        // writer ALWAYS writes it after the meshlet trailer): u32 count +
        // count * 8 raw ::tour::PackedSkinInfluences bytes. An ABSENT section (a pre-skin
        // pak, blob ends right after the meshlets) = a static mesh.
        std::vector<::tour::PackedSkinInfluences> skin;
        if (c.off < c.img.size()) {
            const uint32_t skinCount = c.u32();
            if (!c.ok || skinCount > 16 * 1024 * 1024 ||
                c.off + uint64_t(skinCount) * sizeof(::tour::PackedSkinInfluences) > c.img.size())
                return fail("corrupt mesh skin section: " + e->path);
            skin.assign(
                reinterpret_cast<const ::tour::PackedSkinInfluences*>(c.img.data() + c.off),
                reinterpret_cast<const ::tour::PackedSkinInfluences*>(c.img.data() + c.off) +
                    skinCount);
            c.off += size_t(skinCount) * sizeof(::tour::PackedSkinInfluences);
        }
        // Trailing impostor-proxy section (sparse, optional): present only
        // when more bytes follow the skin section (a baked six-view depth
        // proxy). u32 posCount + posCount * 12 bytes (glm::vec3) + u32
        // idxCount + idxCount * 4 bytes (u32).
        std::vector<glm::vec3> impostorPositions;
        std::vector<uint32_t> impostorIndices;
        if (c.off < c.img.size()) {
            const uint32_t posCount = c.u32();
            if (!c.ok || posCount > 16 * 1024 * 1024 ||
                c.off + uint64_t(posCount) * sizeof(glm::vec3) > c.img.size())
                return fail("corrupt mesh impostor section: " + e->path);
            impostorPositions.assign(reinterpret_cast<const glm::vec3*>(c.img.data() + c.off),
                                     reinterpret_cast<const glm::vec3*>(c.img.data() + c.off) +
                                         posCount);
            c.off += size_t(posCount) * sizeof(glm::vec3);
            const uint32_t idxCount = c.u32();
            if (!c.ok || idxCount > 64 * 1024 * 1024 ||
                c.off + uint64_t(idxCount) * sizeof(uint32_t) > c.img.size())
                return fail("corrupt mesh impostor section: " + e->path);
            impostorIndices.assign(reinterpret_cast<const uint32_t*>(c.img.data() + c.off),
                                   reinterpret_cast<const uint32_t*>(c.img.data() + c.off) +
                                       idxCount);
            c.off += size_t(idxCount) * sizeof(uint32_t);
        }
        if (c.off != c.img.size())
            return fail("mesh trailer does not end the blob: " + e->path);
        // The payload is borrowed only until the batch upload. Deferred
        // siblings inspect their eventual upload source at promotion.
        std::span<const uint8_t> canopyPayload;
        if (skin.empty() && !lod.shadowOnly &&
            ::tour::canopy::SingleSurface(upload.surfaces, indexCount))
            canopyPayload = c.img;
        meshMetas.push_back(MeshMeta{std::move(uri),
                                     e->offset,
                                     sphere,
                                     lmChunk,
                                     std::move(lmXforms),
                                     lod,
                                     std::move(cooked),
                                     std::move(skin),
                                     std::move(impostorPositions),
                                     std::move(impostorIndices),
                                     canopyPayload});
    }
    {
        // ---- ::tour::Geometry LOD streaming split (Renderer/geometry_streamer.h).
        // Streaming OFF: one batch over every parsed source - byte for
        // byte the historical path. Streaming ON: a sibling (lodIndex >
        // 0, no skin stream, not its group's PINNED coarsest fallback)
        // is DEFERRED - its LodInfo registers (RebuildLodChains must see
        // the full chain) but the payload does not upload; the promote
        // record parks on the cluster. Bases (lodIndex 0 - what scenes
        // reference) and skinned siblings (the v1 exclusion: the
        // deformed-heap parity math must not see ranges disappear)
        // always upload.
        const bool geoStream = tour::GeometryStreamingEnabled();
        std::vector<bool> defer(meshMetas.size(), false);
        if (geoStream) {
            std::unordered_map<uint32_t, uint32_t> coarsestOfGroup;
            for (size_t i = 0; i < meshMetas.size(); ++i) {
                const LodInfo& li = meshMetas[i].lod;
                if (li.lodIndex == 0 || !meshMetas[i].skin.empty())
                    continue;
                auto it = coarsestOfGroup.find(li.groupId);
                if (it == coarsestOfGroup.end() || li.lodIndex > it->second)
                    coarsestOfGroup[li.groupId] = li.lodIndex;
            }
            for (size_t i = 0; i < meshMetas.size(); ++i) {
                const LodInfo& li = meshMetas[i].lod;
                if (li.lodIndex == 0 || !meshMetas[i].skin.empty())
                    continue;
                auto it = coarsestOfGroup.find(li.groupId);
                const bool isPinnedCoarsest =
                    it != coarsestOfGroup.end() && li.lodIndex >= it->second;
                if (!isPinnedCoarsest && (!district || !directRefs[i]))
                    defer[i] = true;
            }
        }
        std::vector<StaticGeometrySource> uploadSrcs;
        std::vector<::tour::WorldPageStaticMeshHandle> handles;
        uploadSrcs.reserve(meshMetas.size());
        for (size_t i = 0; i < meshMetas.size(); ++i)
            if (!defer[i] && meshReferenced[i])
                uploadSrcs.push_back(directs[i]);
        if (district) {
            auto& batch = district->initial->meshes;
            batch.sources = std::move(uploadSrcs);
            handles.reserve(batch.sources.size());
            for (const auto& src : batch.sources) {
                ::tour::StaticMesh mesh{};
                mesh.geometry.aabbMin = src.aabbMin;
                mesh.geometry.aabbMax = src.aabbMax;
                mesh.geometry.vertexCount = src.vertexCount;
                mesh.geometry.indexCount = src.indexCount;
                auto row = cluster->staticMeshes.create(std::move(mesh));
                if (!row)
                    return fail("district mesh pool exhausted");
                handles.push_back(row);
            }
            batch.rows = handles;
        } else if (!uploadSrcs.empty()) {
            handles = cluster->UploadStaticMeshesDirect(
                reader.ImageData(), std::span<const StaticGeometrySource>(uploadSrcs));
            if (handles.empty()) {
                uint64_t totalVerts = 0;
                for (const auto& s : uploadSrcs)
                    totalVerts += s.vertexCount;
                std::string detail =
                    "UploadStaticMeshesDirect failed (" + std::to_string(uploadSrcs.size()) +
                    " source(s), " + std::to_string(totalVerts) + " total verts, heap cap " +
                    std::to_string(smvk::staticVertexFmtHeap.m_staticVertexBlock.Capacity()) +
                    "): " + meshMetas.front().uri;
                // The static monoblock is oversubscribed. This is a hard OOM:
                // never a silent fallback (a skipped page renders a partial
                // world) — abort loudly so the budget/cook is sized correctly.
                std::fprintf(
                    stderr, "[Cluster] FATAL: static heap oversubscribed: %s\n", detail.c_str());
                std::fflush(stderr);
                std::abort();
            }
        }
        size_t up = 0; // cursor into handles (upload order == pak order)
        uint64_t deferredBytes = 0;
        size_t deferredCount = 0;
        size_t impostorLoadedCount = 0;
        for (size_t i = 0; i < meshMetas.size(); ++i) {
            MeshMeta& meta = meshMetas[i];
            if (!meshReferenced[i]) {
                // Shared-blob-pool mesh owned by another scene: no handle,
                // no payload — keep the pak-id alignment.
                deferredByPakId.emplace_back();
                meshByPakId.push_back(::tour::WorldPageStaticMeshHandle{});
                continue;
            }
            if (defer[i]) {
                ::tour::WorldPage::DeferredMeshLod d;
                d.uri = std::move(meta.uri);
                d.src = directs[i];
                d.entryOffset = meta.entryOffset;
                d.sphere = meta.sphere;
                d.lmChunk = 0xFFFFFFFFu; // lightmaps retired: loading is a no-op
                // d.lmXforms deliberately dropped — the runtime never reads it
                d.lod = meta.lod;
                d.checkCanopy = !meta.canopyPayload.empty();
                d.meshlets = std::move(meta.meshlets);
                deferredByPakId.push_back(d.uri);
                deferredBytes += cluster->DeferMeshLod(std::move(d));
                ++deferredCount;
                // Metadata-only registration: the chain builder sees this
                // sibling (GetMeshLod), the payload lookup does not
                // (FindMeshByUri misses) - the deferred state, exactly.
                cluster->RegisterMeshLod(deferredByPakId.back(), meta.lod);
                meshByPakId.push_back(::tour::WorldPageStaticMeshHandle{});
                continue;
            }
            deferredByPakId.emplace_back();
            const ::tour::WorldPageStaticMeshHandle h = handles[up++];
            // The direct upload fills AABB only; restore the cooked sphere
            // and the lightmap chunk (rides the draw ring to the lit
            // fragment).
            if (::tour::StaticMesh* m = cluster->staticMeshes.get(h)) {
                m->geometry.sphereRadius = meta.sphere;
                m->lmChunk = 0xFFFFFFFFu; // lightmaps retired: loading is a no-op
                // m->lmChartXforms deliberately dropped — never sampled
                if (!meta.meshlets.empty())
                    m->meshlets = std::move(meta.meshlets);
                m->skinned = !meta.skin.empty();
            }
            if (!meta.canopyPayload.empty())
                cluster->RegisterCanopyRanges(h, directs[i], meta.canopyPayload, meta.entryOffset);
            cluster->RegisterMeshUri(meta.uri, h);
            cluster->RegisterMeshLod(meta.uri, meta.lod);
            if (::tour::StaticMesh* m = cluster->staticMeshes.get(h)) {
                if (m->meshlets && !m->meshlets->empty())
                    cluster->RegisterMeshMeshlets(meta.uri, *m->meshlets);
            }
            // The skin stream (the Northlight data path): stored
            // runtime-side (the draw path's source until the binding-2
            // GPU allocation lands; the cluster skeleton loads from the
            // scene blob below).
            if (!meta.skin.empty())
                cluster->SetMeshSkinStream(h, std::move(meta.skin));
            // Impostor RT proxy (sparse): upload the six-view depth proxy
            // as a HIDDEN sibling mesh (positions-only — the BLAS reads
            // positions; it never raster-draws) and register its heap
            // offsets against the base mesh. Uses the base AABB (the proxy
            // soup lives within it).
            if (district && !meta.impostorIndices.empty() && !meta.impostorPositions.empty()) {
                district->initial->PackProxy(
                    h, directs[i], meta.impostorPositions, meta.impostorIndices);
            } else if (!district && !meta.impostorIndices.empty()) {
                ::tour::MeshData proxyUp{};
                proxyUp.vertices.resize(meta.impostorPositions.size());
                for (size_t v = 0; v < meta.impostorPositions.size(); ++v)
                    proxyUp.vertices[v].pos = meta.impostorPositions[v];
                proxyUp.indices = std::move(meta.impostorIndices);
                proxyUp.aabbMin = directs[i].aabbMin;
                proxyUp.aabbMax = directs[i].aabbMax;
                const ::tour::WorldPageStaticMeshHandle proxyH = cluster->UploadMesh(proxyUp);
                if (!proxyH.empty()) {
                    cluster->RegisterImpostorProxy(h, proxyH);
                    ++impostorLoadedCount;
                }
            }
            meshByPakId.push_back(h);
        }
        if (impostorLoadedCount > 0)
            std::fprintf(stderr,
                         "[Impostor] loaded %zu impostor proxies from the pak\n",
                         impostorLoadedCount);
        if (deferredCount > 0)
            std::fprintf(stderr,
                         "[GeometryStreaming] cluster load: %zu meshes resident, "
                         "%zu LOD siblings deferred (%.2f MiB payload held back)\n",
                         handles.size(),
                         deferredCount,
                         double(deferredBytes) / (1024.0 * 1024.0));
    }

    // --- Lights (definitions; the Scene blob links nodes to pak ids) -------
    // Loaded exactly like meshes: one pool entry per blob, URI
    // re-registered, and the scene's (node, pakId) pairs below remap to
    // fresh pool handle indices.
    const auto lightEntries = reader.BlobsOfKind(::tour::PakAssetKind::Light);
    std::vector<::tour::WorldPageLightHandle> lightByPakId;
    lightByPakId.reserve(lightEntries.size());
    for (const ::tour::PakTocEntry* e : lightEntries) {
        Cursor c{reader.Payload(*e), 0};
        const std::string uri = c.str();
        const uint32_t type = c.u32();
        const glm::vec3 color = c.vec3();
        const float intensity = c.f32();
        const float range = c.f32();
        const float inner = c.f32();
        const float outer = c.f32();
        const std::string name = c.str();
        if (!c.ok)
            return fail("truncated light blob: " + e->path);
        if (type > 2)
            return fail("bad light type in: " + e->path);
        // Trailing flags section (v5): kSceneLightFlag_* (static = bake
        // source). v4 blobs end after the name — default to 0.
        uint32_t lightFlags = 0;
        if (c.off + 4 <= c.img.size())
            lightFlags = c.u32();
        if (!c.ok)
            return fail("truncated light flags: " + e->path);
        // Trailing gobo/function section (v6 light blobs; v5 blobs end
        // after the flags): the spot cookie URI (.texture path or image
        // URI — empty = none) + the procedural light function (type/
        // speed/scale). Old readers stop after the flags (exact-end
        // check) and fail v6 blobs loudly — the sanctioned break.
        std::string lightCookie;
        uint32_t lightFn = 0;
        float lightFnSpeed = 1.0f;
        float lightFnScale = 0.5f;
        if (c.off < c.img.size())
            lightCookie = c.str();
        if (c.off + 12 <= c.img.size()) {
            lightFn = c.u32();
            lightFnSpeed = c.f32();
            lightFnScale = c.f32();
        }
        if (!c.ok)
            return fail("truncated light gobo section: " + e->path);
        ::tour::SceneLight l;
        l.type = static_cast<::tour::SceneLight::Type>(type);
        l.color = color;
        l.intensity = intensity;
        l.range = range;
        l.innerConeAngle = inner;
        l.outerConeAngle = outer;
        l.name = name;
        l.flags = lightFlags;
        l.cookieUri = std::move(lightCookie);
        l.functionType = lightFn;
        l.functionSpeed = lightFnSpeed;
        l.functionScale = lightFnScale;
        // New cooked light payload: light linking mask after light function.
        l.layerMask = (c.off + 4 <= c.img.size()) ? c.u32() : 0xffffffffu;
        if (!c.ok)
            return fail("truncated light layer mask: " + e->path);
        const ::tour::WorldPageLightHandle h = cluster->CreateLight(std::move(l));
        if (!h.valid())
            return fail("CreateLight failed for: " + uri);
        cluster->RegisterLightUri(uri, h);
        lightByPakId.push_back(h);
    }

    // --- Cameras (definitions; the Scene blob links nodes to pak ids) ----
    // Loaded exactly like lights: one pool entry per blob, URI
    // re-registered, and the scene's (node, pakId) pairs below remap to
    // fresh pool handle indices.
    const auto cameraEntries = reader.BlobsOfKind(::tour::PakAssetKind::Camera);
    std::vector<::tour::WorldPageCameraHandle> camByPakId;
    camByPakId.reserve(cameraEntries.size());
    for (const ::tour::PakTocEntry* e : cameraEntries) {
        Cursor c{reader.Payload(*e), 0};
        const std::string uri = c.str();
        const uint32_t proj = c.u32();
        const float fovY = c.f32();
        const float halfH = c.f32();
        const float nearClip = c.f32();
        const float farClip = c.f32();
        const std::string name = c.str();
        ::tour::SceneCamera cam;
        if (proj == 2) {
            cam.lens.enabled = true;
            for (const auto& p : tour::kLensProperties)
                cam.lens.*p.member = c.f32();
            if (!cam.lens.valid())
                return fail("invalid physical lens in: " + e->path);
        }
        if (!c.ok)
            return fail("truncated camera blob: " + e->path);
        if (proj > 2)
            return fail("bad camera projection in: " + e->path);
        if (c.off != c.img.size())
            return fail("trailing bytes in camera blob: " + e->path);
        cam.projection = (proj == 1) ? ::tour::SceneCamera::Projection::Orthographic
                                     : ::tour::SceneCamera::Projection::Perspective;
        cam.fovYDeg = fovY;
        cam.orthoHalfH = halfH;
        cam.nearClip = nearClip;
        cam.farClip = farClip;
        cam.name = name;
        const ::tour::WorldPageCameraHandle h = cluster->CreateCamera(std::move(cam));
        if (!h.valid())
            return fail("CreateCamera failed for: " + uri);
        cluster->RegisterCameraUri(uri, h);
        camByPakId.push_back(h);
    }

    // --- Decals (definitions; the Scene blob links nodes to pak ids) ----
    // Loaded exactly like lights: one pool entry per blob, URI
    // re-registered, and the scene's (node, pakId) pairs below remap to
    // fresh pool handle indices. The SHAPE rides the node transform.
    const auto decalEntries = reader.BlobsOfKind(::tour::PakAssetKind::Decal);
    std::vector<::tour::WorldPageDecalHandle> decalByPakId;
    decalByPakId.reserve(decalEntries.size());
    for (const ::tour::PakTocEntry* e : decalEntries) {
        Cursor c{reader.Payload(*e), 0};
        const std::string uri = c.str();
        const std::string albedoUri = c.str();
        const std::string normalUri = c.str();
        const glm::vec3 tint = c.vec3();
        const float opacity = c.f32();
        const float normalStrength = c.f32();
        const float roughnessTarget = c.f32();
        const float metalTarget = c.f32();
        const float depthFadeStart = c.f32();
        const uint32_t seed = c.u32();
        const std::string name = c.str();
        if (!c.ok)
            return fail("truncated decal blob: " + e->path);
        if (c.off != c.img.size())
            return fail("trailing bytes in decal blob: " + e->path);
        ::tour::SceneDecal d;
        d.albedoUri = std::move(albedoUri);
        d.normalUri = std::move(normalUri);
        d.tint = tint;
        d.opacity = opacity;
        d.normalStrength = normalStrength;
        d.roughnessTarget = roughnessTarget;
        d.metalTarget = metalTarget;
        d.depthFadeStart = depthFadeStart;
        d.seed = seed;
        d.name = std::move(name);
        const ::tour::WorldPageDecalHandle h = cluster->CreateDecal(std::move(d));
        if (!h.valid())
            return fail("CreateDecal failed for: " + uri);
        cluster->RegisterDecalUri(uri, h);
        decalByPakId.push_back(h);
    }

    // --- Scene (indexed; 0 = default) --------------------------------------
    // (sceneEntries + the index validation resolved above, before the mesh
    // upload; the referenced-mesh peek needed the same lookup.)
    {
        SceneLinkMaps maps{&meshByPakId, &matByPakId, &lightByPakId, &camByPakId, &decalByPakId};
        std::string sceneName, perr;
        // The process default (RunPakApp flips it OFF: the runtime render
        // lanes consume zero node names; editors/tools keep it ON).
        const bool wantNodeNames = tour::SceneNodeNamesWanted();
        CookedStaticBvhOut cookedBvh;
        if (!ParseSceneBlob(reader.Payload(*sceneEntries[sceneIndex]),
                            cluster->m_hierarchy,
                            sceneName,
                            &maps,
                            perr,
                            &cluster->skeleton,
                            &cluster->hasSkeleton,
                            wantNodeNames,
                            &cookedBvh,
                            &cluster->hierarchyInstances)) {
            if (district)
                return fail(perr);
            // SELF-HEAL (geometry streaming only): ParseSceneBlob hard-
            // fails on an invalid mesh pak id - with streaming on, a
            // DEFERRED sibling sits invalid in meshByPakId. Cooked scenes
            // reference LOD0 bases only, so this is the hand-authored
            // "scene names <base>/lodN directly" anomaly. Promote every
            // deferred sibling (the anomaly is rare; all-in is fine),
            // patch the pak id table, reparse ONCE on a fresh Scene.
            bool healed = false;
            size_t healedCount = 0;
            for (size_t pid = 0; pid < deferredByPakId.size(); ++pid) {
                if (deferredByPakId[pid].empty())
                    continue;
                if (auto r = cluster->PromoteDeferredMeshLod(deferredByPakId[pid])) {
                    meshByPakId[pid] = r->handle;
                    deferredByPakId[pid].clear();
                    ++healedCount;
                    healed = true;
                }
            }
            if (healed) {
                std::fprintf(stderr,
                             "[GeometryStreaming] scene referenced %zu deferred "
                             "sibling(s) - promoted at link time\n",
                             healedCount);
                cluster->m_hierarchy.ResetForResolve();
                cluster->skeleton = {};
                cluster->hasSkeleton = false;
                sceneName.clear();
                perr.clear();
                cookedBvh = CookedStaticBvhOut{}; // the failed parse wrote nothing; be explicit
                healed = ParseSceneBlob(reader.Payload(*sceneEntries[sceneIndex]),
                                        cluster->m_hierarchy,
                                        sceneName,
                                        &maps,
                                        perr,
                                        &cluster->skeleton,
                                        &cluster->hasSkeleton,
                                        wantNodeNames,
                                        &cookedBvh,
                                        &cluster->hierarchyInstances);
            }
            if (!healed)
                return fail(perr);
        }
        // The cooked static-cull tree (present on new paks; empty +
        // hash 0 on pre-section paks — the ::tour::World rebuild stays the
        // fallback). Consumed by ::tour::World::AdoptCookedStaticBvh.
        cluster->cookedStaticBvh = std::move(cookedBvh.tree);
        cluster->cookedStaticBvhStateHash = cookedBvh.stateHash;
        cluster->cookedStaticBvhNodeCount = cookedBvh.bakedNodeCount;
        cluster->cookedStaticBvhPresent = cookedBvh.present;
        // Optional data, retained for the adoption seam; no production
        // rejection is enabled here. The static BVH hash is a necessary,
        // not sufficient, condition for trusting future occlusion proofs.
        namespace lb = ::tour::gpu_scene::leaf_bake;
        if (const auto* leafEntry =
                reader.Find(::tour::PakAssetKind::Plan, lb::Path(sceneEntries[sceneIndex]->path))) {
            try {
                lb::Data leaves;
                if (lb::Parse(reader.Payload(*leafEntry), leaves) && cookedBvh.present &&
                    leaves.stateHash == cookedBvh.stateHash &&
                    leaves.nodeCount == cookedBvh.bakedNodeCount)
                    cluster->cookedGpuLeaves = std::move(leaves);
            } catch (const std::exception&) {
                std::fprintf(stderr, "[LeafBake] unreadable payload; runtime fallback\n");
            }
        }
        if (!sceneName.empty())
            std::cerr << "DeserializeCluster: scene[" << sceneIndex << "] '" << sceneName << "'\n";
        // The skeleton (the knight's joint table + inverse binds) landed
        // on the cluster - the per-mesh ::tour::PackedSkinInfluences streams (the mesh
        // blobs' trailing sections, loaded above into
        // SetMeshSkinStream) index it. The palette build
        // (tour::BuildSkinPalette) evaluates it per frame.
        if (cluster->hasSkeleton)
            std::cerr << "DeserializeCluster: cluster skeleton: " << cluster->skeleton.Count()
                      << " joints\n";
    }
    return cluster;
}

std::unique_ptr<::tour::WorldPage> DeserializeCluster(
    ResourceManager& ctx,
    const ::tour::PakReader& reader,
    std::string* err,
    uint32_t sceneIndex,
    ::tour::TextureStreamer* streamer,
    std::shared_ptr<const tour::PakImage> imagePin,
    const ExternalTextureResolver* externalTexture,
    size_t sceneNodeBudget,
    size_t textureMaxThreads,
    bool localUploadDrain) {
    return ReadCluster(&ctx,
                       reader,
                       err,
                       sceneIndex,
                       streamer,
                       std::move(imagePin),
                       externalTexture,
                       sceneNodeBudget,
                       textureMaxThreads,
                       localUploadDrain,
                       nullptr);
}

} // namespace smvk

namespace tour {

DistrictBatchPtr DecodeDistrict(const PakBackend& backend,
                                uint32_t index,
                                bool streaming,
                                bool fullCutouts,
                                const DistrictTextureReader& readTexture,
                                DistrictBatchPtr batch) {
    if (!batch) {
        batch.reset(new DistrictBatch);
        batch->fullCutouts = fullCutouts;
        batch->initial.reset(new DistrictUpload);
        batch->initial->source = backend.Image();
        std::string err;
        batch->initial->page = smvk::ReadCluster(nullptr,
                                                 backend.Reader(),
                                                 &err,
                                                 index,
                                                 nullptr,
                                                 backend.Image(),
                                                 nullptr,
                                                 0,
                                                 1,
                                                 false,
                                                 batch.get());
        if (!batch->initial->page)
            throw std::runtime_error(err);
        if (readTexture) {
            std::unordered_set<std::string> seen;
            for (const auto& t : batch->textures)
                seen.insert(t.uri);
            for (const auto& binding : batch->initial->bindings)
                for (const auto& uri : binding.uris)
                    if (!uri.empty() && seen.insert(uri).second)
                        batch->textures.push_back({uri, {}});
        }
    }
    // Bound the decoded working set separately from the transfer budget.
    // Finish the image that crosses the threshold, then return to the scheduler.
    batch->decoded.clear();
    size_t bytes = 0;
    while (batch->next < batch->textures.size() && bytes < 8 * 1024 * 1024) {
        auto& t = batch->textures[batch->next];
        auto src = t.payload.ktxBytes;
        std::optional<std::vector<uint8_t>> owned;
        if (src.empty() && readTexture) {
            owned = readTexture(t.uri);
            if (!owned || owned->empty()) {
                batch->textures.erase(batch->textures.begin() + batch->next);
                continue;
            }
            src = *owned;
        }
        ++batch->next;
        ktxTexture2* image = nullptr;
        if (!IsKtx2Magic(src.data(), src.size()) ||
            ktxTexture2_CreateFromMemory(
                src.data(), src.size(), KTX_TEXTURE_CREATE_LOAD_IMAGE_DATA_BIT, &image) !=
                KTX_SUCCESS ||
            !image)
            throw std::runtime_error("district KTX decode failed: " + t.uri);
        DistrictBatch::Image decoded{{image, &ktxTexture2_Destroy}, 0};
        if (ktxTexture2_NeedsTranscoding(image) &&
            ktxTexture2_TranscodeBasis(image, KTX_TTF_BC7_RGBA, 0) != KTX_SUCCESS)
            throw std::runtime_error("district BC7 transcode failed: " + t.uri);
        const auto tails = TextureStreamer::MipTails::FromKtx(*image);
        const uint32_t mip = t.hasMeta && streaming && !t.opacity
                                 ? std::min(t.meta.tailFirstMip, std::max(1u, image->numLevels) - 1)
                                 : 0;
        decoded.bytes = tails.bytes[mip];
        bytes += std::max(size_t(1), size_t(image->dataSize));
        batch->decoded.push_back(std::move(decoded));
    }
    return batch;
}

static void BeginDistrict(smvk::ResourceManager& ctx,
                          TextureStreamer* textures,
                          DistrictBatch& batch,
                          DistrictUpload& state) {
    auto& page = *state.page;
    page.ctx_ = &ctx;
    auto& meshes = state.meshes;
    if (!meshes.sources.empty() &&
        page.UploadStaticMeshesDirect(
                state.source->data(), meshes.sources, &state.copies, meshes.rows)
            .empty())
        throw std::runtime_error("district mesh allocation failed");
    if (!state.proxies.sources.empty()) {
        auto proxies = page.UploadStaticMeshesDirect(
            state.proxyBlob.data(), state.proxies.sources, &state.copies);
        if (proxies.empty())
            throw std::runtime_error("district proxy allocation failed");
        for (size_t i = 0; i < proxies.size(); ++i)
            page.RegisterImpostorProxy(state.proxyBases[i], proxies[i]);
    }
    if (textures && !batch.textures.empty()) {
        textures->TrackPage(page);
        const auto available = textures->GetConfig().budgetBytes;
        const auto used = textures->GetStats().residentBytes;
        state.caps = TextureStreamer::InitialShares(
            available - std::min(available, used), batch.textures.size(), {});
    }
}

static void BindDistrictMaterials(DistrictUpload& state) {
    auto& page = *state.page;
    auto resolve = [&](const std::string& uri) -> int32_t {
        if (uri.empty())
            return -1;
        auto found = page.FindTextureByUri(uri);
        return found && !found->empty() ? int32_t(found->index()) : -1;
    };
    for (const auto& binding : state.bindings) {
        auto& v = page.materials.get(binding.handle)->values;
        for (int i = 0; i < 4; ++i)
            v.textures[i] = resolve(binding.uris[i]);
        v.textures2[0] = resolve(binding.uris[4]);
        v.textures2[1] = resolve(binding.uris[5]);
    }
}

DistrictProgress SubmitDistrict(smvk::ResourceManager& ctx,
                                TextureStreamer* textures,
                                DistrictBatch& batch,
                                DistrictUploadPtr& upload,
                                size_t& remaining,
                                size_t limit,
                                std::unique_ptr<WorldPage>& completed) {
    if (!upload) {
        upload = std::move(batch.initial);
        BeginDistrict(ctx, textures, batch, *upload);
    }
    auto& state = *upload;
    if (!state.copies.Submit(ctx, remaining))
        return DistrictProgress::Pending;
    auto& page = *state.page;
    while (batch.cursor < batch.decoded.size()) {
        auto& image = batch.decoded[batch.cursor];
        if (image.bytes > remaining && remaining != limit)
            return DistrictProgress::Pending;
        const auto& t = batch.textures[batch.next - batch.decoded.size() + batch.cursor];
        const auto src = t.payload.ktxBytes;
        smvk::Holder<smvk::TextureHandle> holder;
        if (textures && t.hasMeta) {
            smvk::KtxTailJob job{0, t.meta.tailFirstMip, src.data(), src.size(), t.uri, t.opacity};
            holder = UploadDecodedTail(ctx, textures, job, {}, state.caps, image.data.get());
        } else {
            smvk::ImageCreateInfo ci{};
            ci.hostTransfer = true;
            holder = ctx.CreateTexture(*image.data, t.uri.c_str(), ci);
        }
        if (!holder.valid())
            throw std::runtime_error("district image upload failed: " + t.uri);
        smvk::TextureHandle handle = holder;
        page.textures.create(std::move(holder));
        page.RegisterTextureUri(t.uri, handle);
        page.RegisterTextureSampler(
            t.uri,
            smvk::TextureSamplerDesc{
                t.payload.magFilter, t.payload.minFilter, t.payload.wrapS, t.payload.wrapT});
        if (!textures && !src.empty())
            page.SetTextureSource(t.uri, std::vector<uint8_t>(src.begin(), src.end()));
        remaining -= std::min(remaining, image.bytes);
        ++batch.cursor;
    }
    if (batch.next < batch.textures.size()) {
        batch.cursor = 0;
        return DistrictProgress::DecodeMore;
    }
    BindDistrictMaterials(state);
    completed = std::move(state.page);
    return DistrictProgress::Complete;
}

} // namespace tour
