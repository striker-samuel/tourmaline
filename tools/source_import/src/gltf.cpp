// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TINYGLTF_IMPLEMENTATION

#include <Engine/Asset/asset_registry.h>
#include <Engine/Asset/mesh_optimizer.h>
#include <Engine/Asset/mesh_preparation_policy.h>
#include <Engine/Asset/prefab_reference.h>
#include <Engine/Asset/texture_tileset.h>
#include <Engine/Placement/canopy_indices.h>
#include <Engine/Renderer/texture_streamer.h>
#include <Engine/Renderer/vertex_pack.h>
#include <Engine/Utils/texture_loader.h>
#include <Engine/Utils/thread_pool.h>
#include <Engine/core.h>
#include <ktx.h>
#include <source_import/asset_export.h>
#include <source_import/gltf.h>
#include <source_import/source_scene.h>
#include <source_import/usd_adapter.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <glm/gtc/matrix_transform.hpp>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {
constexpr uint32_t DEFAULT_MATERIAL_INDEX = 0;
// Source material semantics live in the engine-independent source scene.
using GltfAlphaMode = smvk::source::AlphaMode;
using GltfTextureRef = smvk::source::TextureRef;
using GltfMaterial = smvk::source::Material;
bool starts_with(const std::string& s, const char* prefix) {
    return s.rfind(prefix, 0) == 0;
}
size_t gltfElementSize(const tinygltf::Accessor& a) {
    using namespace tinygltf;
    int numComps = (a.type == TINYGLTF_TYPE_SCALAR) ? 1
                   : (a.type == TINYGLTF_TYPE_VEC2) ? 2
                   : (a.type == TINYGLTF_TYPE_VEC3) ? 3
                   : (a.type == TINYGLTF_TYPE_VEC4) ? 4
                   : (a.type == TINYGLTF_TYPE_MAT2) ? 4
                   : (a.type == TINYGLTF_TYPE_MAT3) ? 9
                   : (a.type == TINYGLTF_TYPE_MAT4) ? 16
                                                    : 0;

    size_t compSize = (a.componentType == TINYGLTF_COMPONENT_TYPE_BYTE ||
                       a.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE)
                          ? 1
                      : (a.componentType == TINYGLTF_COMPONENT_TYPE_SHORT ||
                         a.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT)
                          ? 2
                      : (a.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT ||
                         a.componentType == TINYGLTF_COMPONENT_TYPE_FLOAT)
                          ? 4
                          : 0;

    return numComps * compSize;
}
const uint8_t* gltfPtr(const tinygltf::Model& m, const tinygltf::Accessor& a, size_t index) {
    const auto& bv = m.bufferViews[a.bufferView];
    const auto& buf = m.buffers[bv.buffer];
    size_t elemSize = gltfElementSize(a);
    size_t stride = bv.byteStride ? bv.byteStride : elemSize;

    size_t base = (bv.byteOffset ? bv.byteOffset : 0) + (a.byteOffset ? a.byteOffset : 0);
    return buf.data.data() + base + index * stride;
}
GltfAlphaMode ParseAlphaMode(const std::string& s) {
    if (s == "MASK")
        return GltfAlphaMode::Mask;
    if (s == "BLEND")
        return GltfAlphaMode::Blend;
    return GltfAlphaMode::Opaque; // default or "OPAQUE"
}
glm::vec4 readVec4F(const tinygltf::Model& m, const tinygltf::Accessor& a, size_t i) {
    // Expect FLOAT VEC4
    const float* p = reinterpret_cast<const float*>(gltfPtr(m, a, i));
    return glm::vec4(p[0], p[1], p[2], p[3]);
}
glm::vec3 readVec3F(const tinygltf::Model& m, const tinygltf::Accessor& a, size_t i) {
    // Expect FLOAT VEC3
    const float* p = reinterpret_cast<const float*>(gltfPtr(m, a, i));
    return glm::vec3(p[0], p[1], p[2]);
}
glm::vec2 readVec2F(const tinygltf::Model& m, const tinygltf::Accessor& a, size_t i) {
    // Expect FLOAT VEC2
    const float* p = reinterpret_cast<const float*>(gltfPtr(m, a, i));
    return glm::vec2(p[0], p[1]);
}
// COLOR_0 as RGBA floats: handles FLOAT vec3/vec4 and normalized
// UNSIGNED_BYTE / UNSIGNED_SHORT vec3/vec4 (the common authored forms).
// Anything else falls back to white.
glm::vec4 readColorRGBA(const tinygltf::Model& m,
                        const tinygltf::Accessor& a,
                        size_t i,
                        int compCount) {
    glm::vec4 c{1.0f, 1.0f, 1.0f, 1.0f};
    if (compCount < 3)
        return c;
    const uint8_t* p = gltfPtr(m, a, i);
    const int n = compCount >= 4 ? 4 : 3;
    if (a.componentType == TINYGLTF_COMPONENT_TYPE_FLOAT) {
        const float* f = reinterpret_cast<const float*>(p);
        for (int k = 0; k < n; ++k)
            c[k] = f[k];
    } else if (a.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE) {
        for (int k = 0; k < n; ++k)
            c[k] = static_cast<float>(p[k]) * (1.0f / 255.0f);
    } else if (a.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT) {
        const uint16_t* s = reinterpret_cast<const uint16_t*>(p);
        for (int k = 0; k < n; ++k)
            c[k] = static_cast<float>(s[k]) * (1.0f / 65535.0f);
    }
    return c;
}
// -------------------------------------------------------------------------
// Tangent-frame synthesis lives in Engine/Asset/mesh_optimizer.h
// (ComputeSmoothNormals / GenerateTangents) so the LOD cooker can share it.
// -------------------------------------------------------------------------
uint32_t readIndex(const tinygltf::Model& m, const tinygltf::Accessor& a, size_t i) {
    using namespace tinygltf;
    const uint8_t* p = gltfPtr(m, a, i);
    switch (a.componentType) {
    case TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE:
        return *reinterpret_cast<const uint8_t*>(p);
    case TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT:
        return *reinterpret_cast<const uint16_t*>(p);
    case TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT:
        return *reinterpret_cast<const uint32_t*>(p);
    default:
        throw std::runtime_error("Unsupported index componentType");
    }
}
// Shared by host textures and scene references. Read into a single allocation.
// Large geometry artifacts can be hundreds of MiB, so iterator-by-iterator
// input and repeated vector growth are visible on every editor reopen.
inline std::optional<std::vector<uint8_t>> ReadHostBytes(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary | std::ios::ate);
    if (!f)
        return std::nullopt;
    const auto size = f.tellg();
    if (size < 0)
        return std::nullopt;
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    f.seekg(0);
    if (!bytes.empty())
        f.read(reinterpret_cast<char*>(bytes.data()), size);
    if (!f && !bytes.empty())
        return std::nullopt;
    return bytes;
}
// VFS-style asset URI base for a model path. Relative/VFS paths
// normalize directly. Absolute host paths (drive-letter or
// posix-absolute) are rejected by NormalizeAssetUri — without a
// fallback modelUriBase stays empty and the importer silently drops
// mesh/material URIs, and with them LOD chains + meshlets (all
// gated on a non-empty base). Fall back to the `content/`-relative
// suffix when present (matches CLI cooks of the same file), else
// the bare filename. Deterministic for a given path, so the editor
// and the cooker agree.
inline std::string ResolveUriBase(const std::string& path) {
    const smvk::StringViewT n = smvk::NormalizeAssetUri(smvk::StringViewT(path));
    if (!n.empty())
        return smvk::AssetFilePart(n);
    if (path.empty())
        return {};
    std::string posix = path;
    for (char& c : posix)
        if (c == '\\')
            c = '/';
    const std::string marker = "content/";
    std::string fallback;
    if (const size_t at = posix.find(marker); at != std::string::npos)
        fallback = posix.substr(at + marker.size());
    else
        fallback = std::filesystem::path(posix).filename().generic_string();
    const smvk::StringViewT fn = smvk::NormalizeAssetUri(smvk::StringViewT(fallback));
    if (fn.empty())
        return {};
    return smvk::AssetFilePart(fn);
}
// KTX2 file identifier (first 12 bytes) for payload validation.
inline bool IsKtx2Payload(const std::vector<uint8_t>& bytes) {
    static constexpr uint8_t kMagic[12] = {
        0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32, 0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A};
    return bytes.size() >= 12 && memcmp(bytes.data(), kMagic, 12) == 0;
}
// Texture-conversion cache key: FNV-1a 64 over the SOURCE bytes
// with the transfer mixed in, then the same length/avalanche
// finish as smvk::cache::HashBytes. The ONLY producer of these
// keys is this TU; stores treat them as opaque strings.
inline std::string TextureConversionHashImpl(const void* data, size_t size, bool srgb) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i) {
        h ^= bytes[i];
        h *= 1099511628211ull;
    }
    h ^= (srgb ? 0x9E3779B97F4A7C15ull : 0xC2B2AE3D27D4EB4Full);
    h ^= uint64_t(size) * 0x9E3779B97F4A7C15ull;
    h *= 0xFF51AFD7ED558CCDull;
    h ^= h >> 32;
    char hex[32];
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(h));
    return hex;
}
// ---- KTX auto-convert (file nodes + `.ktx2` sidecar cache) ----
// Lowercase basename / stem for file-node matching (editor image defs
// carry absolute host paths; glTF images carry relative URIs — the
// basename bridges them, like the staging scripts' stem keys).
inline std::string LowerStr(std::string s) {
    for (char& c : s)
        c = char(std::tolower(uint8_t(c)));
    return s;
}
inline std::string BaseNameOf(const std::string& p) {
    std::string posix = p;
    for (char& c : posix)
        if (c == '\\')
            c = '/';
    const size_t s = posix.find_last_of('/');
    const std::string base = (s == std::string::npos) ? posix : posix.substr(s + 1);
    return LowerStr(base);
}
inline std::string StemOf(const std::string& p) {
    const std::string base = BaseNameOf(p);
    const size_t d = base.find_last_of('.');
    return (d == std::string::npos) ? base : base.substr(0, d);
}
inline std::string ExtOf(const std::string& p) {
    const size_t d = p.find_last_of('.');
    const size_t s = p.find_last_of("/\\");
    if (d == std::string::npos || (s != std::string::npos && d < s))
        return {};
    return LowerStr(p.substr(d));
}
// HDR sources (.hdr/.exr) need float pipelines the in-process
// transcoder doesn't have yet — stb would silently mangle them to
// LDR, so they stay skipped (status quo) until an RGBA16F path lands.
inline bool IsHdrImagePath(const std::string& p) {
    const std::string e = ExtOf(p);
    return e == ".hdr" || e == ".exr";
}
// True when sidecar KTX2 bytes carry a VTXfer stamp disagreeing with
// the requested transfer (or fail to parse at all — a torn sidecar
// must retranscode, never promote). Foreign sidecars (toktx, ...) carry
// no stamp and are trusted by mtime.
inline bool SidecarTransferMismatch(const std::vector<uint8_t>& ktx, bool wantSrgb) {
    ktxTexture2* tex = nullptr;
    if (ktxTexture2_CreateFromMemory(ktx.data(), ktx.size(), 0, &tex) != KTX_SUCCESS || !tex) {
        if (tex)
            ktxTexture2_Destroy(tex);
        return true;
    }
    unsigned int len = 0;
    void* val = nullptr;
    const bool found = ktxHashList_FindValue(&tex->kvDataHead, "VTXfer", &len, &val) == KTX_SUCCESS;
    bool mismatch = false;
    if (found) {
        const char* want = wantSrgb ? "srgb" : "linear";
        const size_t wantLen = std::strlen(want);
        mismatch = (len != wantLen) || std::memcmp(val, want, wantLen) != 0;
    }
    ktxTexture2_Destroy(tex);
    return mismatch;
}
// GL sampler enums (core, stable): the file-node wrap/filter intent
// maps onto the stashed TextureSamplerDesc in the same vocabulary
// the glTF sampler path uses. Min filter assumes the generated chain.
inline void ApplyFileNodeSampler(smvk::TextureSamplerDesc& samp, const tour::FileNode& fn) {
    samp.wrapS = samp.wrapT = (fn.wrap == 1)   ? 33071  // CLAMP_TO_EDGE
                              : (fn.wrap == 2) ? 33648  // MIRRORED_REPEAT
                                               : 10497; // REPEAT
    if (fn.filter != 0) {
        samp.magFilter = 9728; // NEAREST
        samp.minFilter = 9728; // NEAREST (no mips sampled)
    } else {
        samp.magFilter = 9729; // LINEAR
        samp.minFilter = 9987; // LINEAR_MIPMAP_LINEAR
    }
}
}; // namespace

SourceSceneImporter::SourceSceneImporter(tour::WorldPage& inCluster,
                                         const smvk::source::Scene& inScene,
                                         std::filesystem::path inGltfModelPath)
    : cluster(inCluster), sourceScene_(inScene), gltfModelPath(std::move(inGltfModelPath)),
      textureSource(std::make_shared<HostTextureSource>(gltfModelPath.parent_path())),
      modelUriBase(ResolveUriBase(gltfModelPath.generic_string())),
      materialCache(inScene.materials.size()) {
    meshCache.resize(inScene.meshes.size());
    for (size_t i = 0; i < inScene.meshes.size(); ++i)
        meshCache[i].resize(inScene.meshes[i].primitives.size());
    lightCache.resize(inScene.lights.size());
}

void SourceSceneImporter::setTextureSource(std::shared_ptr<TextureSource> source) {
    if (source)
        textureSource = std::move(source);
}

void SourceSceneImporter::setModelUriBase(const std::string& vfsPath) {
    const std::string base = ResolveUriBase(vfsPath);
    if (!base.empty())
        modelUriBase = base;
}

void SourceSceneImporter::setMeshOptConfig(const smvk::MeshOptConfig& config) {
    meshOptConfig = config;
}

void SourceSceneImporter::setMeshletConfig(const smvk::MeshletConfig& config) {
    meshletConfig = config;
}

void SourceSceneImporter::setFileNodes(const std::vector<tour::FileNode>& nodes) {
    fileNodes_ = nodes;
}

const tour::FileNode* SourceSceneImporter::matchFileNode(const std::string& imageUri) const {
    if (fileNodes_.empty() || imageUri.empty())
        return nullptr;
    const std::string base = BaseNameOf(imageUri);
    const std::string stem = StemOf(imageUri);
    for (const auto& fn : fileNodes_) { // exact basename first
        if (!fn.path.empty() && BaseNameOf(fn.path) == base)
            return &fn;
    }
    for (const auto& fn : fileNodes_) { // then stem / display name
        if (!fn.path.empty() && StemOf(fn.path) == stem)
            return &fn;
        if (!fn.name.empty() && LowerStr(fn.name) == stem)
            return &fn;
    }
    return nullptr;
}

bool SourceSceneImporter::inferSrgb(int imageIndex) const {
    if (imageIndex < 0)
        return false;
    for (const auto& material : sourceScene_.materials) {
        if ((material.baseColorTex && material.baseColorTex->imageIndex == imageIndex) ||
            (material.emissiveTex && material.emissiveTex->imageIndex == imageIndex))
            return true;
    }
    return false;
}

std::optional<std::vector<uint8_t>> SourceSceneImporter::readImageBytes(const std::string& uri,
                                                                        int imageIndex) const {
    // Look up compressed material inputs before reading a full source image.
    // Explicit KTX2 requests are resolved by the source itself, even with auto-conversion off.
    if (autoKtx_) {
        auto host = textureSource->HostPath(uri);
        if (host && !host->empty() && host->extension() != ".ktx2") {
            std::error_code ec;
            const auto time = std::filesystem::last_write_time(*host, ec);
            if (!ec) {
                host->replace_extension(".ktx2");
                if (auto set = tour::TextureTileset::Find(*host, time)) {
                    const auto* node = matchFileNode(uri);
                    const bool srgb = node ? node->colorspace == 0 : inferSrgb(imageIndex);
                    std::vector<uint8_t> packed;
                    if (set->Read(host->filename().string(), packed) && IsKtx2Payload(packed) &&
                        !SidecarTransferMismatch(packed, srgb))
                        return packed;
                }
            }
        }
    }
    return textureSource->ReadBytes(uri);
}

bool SourceSceneImporter::resolveKtxBytes(const std::string& imageUri,
                                          std::vector<uint8_t> srcBytes,
                                          int imageIndex,
                                          std::vector<uint8_t>& out,
                                          std::string& err) const {
    out.clear();
    if (IsKtx2Payload(srcBytes)) {
        out = std::move(srcBytes);
        return true;
    }
    // Off restores the old warn-and-skip wholesale (no promotion either:
    // a stale sidecar must never override an explicit opt-out).
    if (!autoKtx_) {
        err = "not a KTX2 payload (auto-ktx off): " + imageUri;
        return false;
    }
    // Conversion intent first: it validates the sidecar below (a
    // colorspace change must invalidate the cache, not silently reuse it).
    const tour::FileNode* fn = matchFileNode(imageUri);
    const bool srgb = fn ? (fn->colorspace == 0) : inferSrgb(imageIndex);
    // Host-backed sources can persist the conversion: `.ktx2` next to the
    // source, reused while fresher (avoids recooks; the editor promotes
    // the same sidecars at load).
    std::optional<std::filesystem::path> hostPath;
    if (textureSource)
        hostPath = textureSource->HostPath(imageUri);
    std::optional<std::filesystem::path> sidecar;
    if (hostPath && !hostPath->empty()) {
        std::filesystem::path sc = *hostPath;
        sc.replace_extension(".ktx2");
        sidecar = sc;
        std::error_code ec;
        if (std::filesystem::exists(sc, ec) && std::filesystem::exists(*hostPath, ec)) {
            std::error_code ec2;
            const auto tSide = std::filesystem::last_write_time(sc, ec2);
            const auto tSrc = std::filesystem::last_write_time(*hostPath, ec2);
            if (!ec2 && tSide >= tSrc) {
                if (auto sb = ReadHostBytes(sc); sb && IsKtx2Payload(*sb)) {
                    if (SidecarTransferMismatch(*sb, srgb)) {
                        std::cerr << "KTX sidecar stale transfer, reconverting: "
                                  << sc.generic_string() << std::endl;
                    } else {
                        std::cerr << "KTX promoted sidecar: " << sc.generic_string() << std::endl;
                        out = std::move(*sb);
                        return true;
                    }
                }
            }
        }
    }
    if (IsHdrImagePath(imageUri)) {
        err = "HDR source skipped (no float transcode yet): " + imageUri;
        return false;
    }
    // Scratch-disk store (second-chance cache, hash-validated): consult
    // BEFORE transcoding — the source-hash keys the SOURCE bytes +
    // transfer, so a hit is byte-identical to a fresh conversion. The
    // payload magic re-validates (a torn/corrupt entry reprocesses).
    // Never required: a miss (or no hook) just transcodes below, and
    // the shared tail stages the result so the next import/cook of the
    // same source hits (the owner flushes).
    std::string pendingStoreHash;
    if (artifactCache_) {
        const std::string sourceHash =
            TextureConversionHash(srcBytes.data(), srcBytes.size(), srgb);
        std::vector<uint8_t> cached;
        // Has BEFORE Get (registry-validated hit): the hash gates the
        // uri — a DIFFERENT source under the same uri (edited file, or
        // another model's identically-named texture) never serves. The
        // payload magic re-validates a torn entry. Adapters without a
        // registry (default Has=true) keep the legacy accept-any-hit.
        if (artifactCache_->Has("texture", imageUri, sourceHash) &&
            artifactCache_->Get("texture", imageUri, cached) && IsKtx2Payload(cached)) {
            std::cerr << "KTX cache hit (scratch): " << imageUri << " (" << cached.size() << " B)"
                      << std::endl;
            out = std::move(cached);
            return true;
        }
        pendingStoreHash = sourceHash;
    }
    std::vector<uint8_t> ktx;
    std::string terr;
    if (!TranscodeImageToKtx2(srcBytes.data(), srcBytes.size(), srgb, imageUri, ktx, terr)) {
        err = terr;
        return false;
    }
    std::cerr << "KTX converted (" << (srgb ? "srgb" : "linear") << " " << srcBytes.size() << " -> "
              << ktx.size() << " B): " << imageUri << std::endl;
    if (!pendingStoreHash.empty()) {
        if (artifactCache_->Put("texture",
                                imageUri,
                                ktx.data(),
                                ktx.size(),
                                pendingStoreHash,
                                srgb ? "{\"srgb\":1}" : "{\"srgb\":0}"))
            std::cerr << "KTX cache staged (scratch): " << imageUri << " (" << ktx.size() << " B)"
                      << std::endl;
        else
            std::cerr << "KTX cache stage failed (transcode stands): " << imageUri << std::endl;
    }
    if (sidecar) { // best-effort cache; the bytes are used regardless
        std::error_code ec;
        std::filesystem::create_directories(sidecar->parent_path(), ec);
        std::ofstream f(*sidecar, std::ios::binary | std::ios::trunc);
        if (f) {
            f.write(reinterpret_cast<const char*>(ktx.data()), std::streamsize(ktx.size()));
            if (f.good())
                std::cerr << "KTX sidecar cached: " << sidecar->generic_string() << std::endl;
            else
                std::cerr << "KTX sidecar write failed: " << sidecar->generic_string() << std::endl;
        } else {
            std::cerr << "KTX sidecar write failed: " << sidecar->generic_string() << std::endl;
        }
    }
    out = std::move(ktx);
    return true;
}

namespace {
// A glTF node opts into the frozen static set via authoring extras or by
// naming convention (checked in importNodeRecursive):
//   extras: { "smvk.static": true }  (or { "smvk": { "static": true } })
//   -or- name starts with "STATIC_".
bool GltfExtrasStatic(const tinygltf::Value& extras) {
    if (!extras.IsObject())
        return false;
    auto truthy = [](const tinygltf::Value& v) {
        if (v.IsBool())
            return v.Get<bool>();
        if (v.IsNumber())
            return v.GetNumberAsDouble() != 0.0;
        return false;
    };
    if (extras.Has("smvk.static") && truthy(extras.Get("smvk.static")))
        return true;
    if (extras.Has("static") && truthy(extras.Get("static")))
        return true;
    if (extras.Has("smvk")) {
        const tinygltf::Value& sub = extras.Get("smvk");
        if (sub.IsObject() && sub.Has("static") && truthy(sub.Get("static")))
            return true;
    }
    return false;
}

// KHR_lights_punctual -> ::tour::SceneLight (node-local definition; world
// position/direction resolve from the node's global transform at use
// time, so coordFix + parents apply like meshes). Units are passed
// through verbatim: directional = lux, point/spot = candela (both the
// glTF and the engine shader convention, see Renderer/light.h).
// staticLight stamps kSceneLightFlag_Static (bake source; see
// scene.h). Definitions are deduplicated per glTF light index, so the
// FIRST instance's flag wins when several nodes reference the same
// light definition with different extras.
// Returns false for unknown types (caller skips the node link).
// A glTF light node opts its light INTO the static bake set via
// authoring extras (checked in importNodeRecursive; the light NAME
// prefix "STATIC_" is handled in GltfLightToSceneLight):
//   extras: { "smvk.staticLight": true }
//     (also "smvk.static_light", "smvk.static-light",
//      { "smvk": { "staticLight": true } }, plain "staticLight")
// Static lights feed the lightmap/probe bakes and are excluded from
// the runtime forward+ set (see ::tour::SceneLight::kSceneLightFlag_Static).
// KHR_lights_punctual node-level index: tinygltf v2.8.x parses the
// top-level lights array into model.lights but no longer surfaces the
// NODE's light reference as Node::light - it only lands in the node's
// raw extension object. Read it there (extension shape:
// "KHR_lights_punctual": { "light": <index> }).
int GltfNodeLightIndex(const tinygltf::Node& node) {
    auto it = node.extensions.find("KHR_lights_punctual");
    if (it == node.extensions.end())
        return -1;
    const tinygltf::Value& ext = it->second;
    if (!ext.IsObject() || !ext.Has("light"))
        return -1;
    const tinygltf::Value& idx = ext.Get("light");
    if (!idx.IsInt() && !idx.IsNumber())
        return -1;
    return idx.GetNumberAsInt();
}

bool GltfExtrasStaticLight(const tinygltf::Value& extras) {
    if (!extras.IsObject())
        return false;
    auto truthy = [](const tinygltf::Value& v) {
        if (v.IsBool())
            return v.Get<bool>();
        if (v.IsNumber())
            return v.GetNumberAsDouble() != 0.0;
        return false;
    };
    if (extras.Has("smvk.staticLight") && truthy(extras.Get("smvk.staticLight")))
        return true;
    if (extras.Has("smvk.static_light") && truthy(extras.Get("smvk.static_light")))
        return true;
    if (extras.Has("smvk.static-light") && truthy(extras.Get("smvk.static-light")))
        return true;
    if (extras.Has("staticLight") && truthy(extras.Get("staticLight")))
        return true;
    if (extras.Has("smvk")) {
        const tinygltf::Value& sub = extras.Get("smvk");
        if (sub.IsObject()) {
            if (sub.Has("staticLight") && truthy(sub.Get("staticLight")))
                return true;
            if (sub.Has("static_light") && truthy(sub.Get("static_light")))
                return true;
        }
    }
    return false;
}

// A glTF node opts OUT of lightmap charting/baking via authoring extras or
// naming convention (checked in importNodeRecursive):
//   extras: { "smvk.noLightmap": true }
//     (also "smvk.no_lightmap", "smvk.no-lightmap", bare "noLightmap",
//      { "smvk": { "noLightmap"/"no_lightmap": true } })
//   -or- name starts with "NOLM_".
// The flag stamps ::tour::TransformHierarchy::noLightmap on the group node; exclusion is subtree
// scoped (see ::tour::IsNoLightmapNode). The editor writes these extras into its
// cook-time patched glTF; PakCooker skips flagged subtrees in the chart loop.
// NOTE: engine lightmap opt-in lives in the EDITOR (tour setLightmap),
// never in glTF extras — sources stay engine-flag-free.
bool GltfExtrasNoLightmap(const tinygltf::Value& extras) {
    if (!extras.IsObject())
        return false;
    auto truthy = [](const tinygltf::Value& v) {
        if (v.IsBool())
            return v.Get<bool>();
        if (v.IsNumber())
            return v.GetNumberAsDouble() != 0.0;
        return false;
    };
    if (extras.Has("smvk.noLightmap") && truthy(extras.Get("smvk.noLightmap")))
        return true;
    if (extras.Has("smvk.no_lightmap") && truthy(extras.Get("smvk.no_lightmap")))
        return true;
    if (extras.Has("smvk.no-lightmap") && truthy(extras.Get("smvk.no-lightmap")))
        return true;
    if (extras.Has("noLightmap") && truthy(extras.Get("noLightmap")))
        return true;
    if (extras.Has("smvk")) {
        const tinygltf::Value& sub = extras.Get("smvk");
        if (sub.IsObject()) {
            if (sub.Has("noLightmap") && truthy(sub.Get("noLightmap")))
                return true;
            if (sub.Has("no_lightmap") && truthy(sub.Get("no_lightmap")))
                return true;
        }
    }
    return false;
}

// A glTF node opts into dither-on-camera-closeup via authoring extras or
// naming convention (checked in importNodeRecursive):
//   extras: { "smvk.ditherCloseup": true }
//     (also "smvk.dither_closeup", { "smvk": { "ditherCloseup": true } })
//   -or- name starts with "DITHER_".
// Stamps ::tour::TransformHierarchy::ditherCloseup on the group node (subtree scoped).
bool GltfExtrasDitherCloseup(const tinygltf::Value& extras) {
    if (!extras.IsObject())
        return false;
    auto truthy = [](const tinygltf::Value& v) {
        if (v.IsBool())
            return v.Get<bool>();
        if (v.IsNumber())
            return v.GetNumberAsDouble() != 0.0;
        return false;
    };
    if (extras.Has("smvk.ditherCloseup") && truthy(extras.Get("smvk.ditherCloseup")))
        return true;
    if (extras.Has("smvk.dither_closeup") && truthy(extras.Get("smvk.dither_closeup")))
        return true;
    if (extras.Has("ditherCloseup") && truthy(extras.Get("ditherCloseup")))
        return true;
    if (extras.Has("smvk")) {
        const tinygltf::Value& sub = extras.Get("smvk");
        if (sub.IsObject()) {
            if (sub.Has("ditherCloseup") && truthy(sub.Get("ditherCloseup")))
                return true;
            if (sub.Has("dither_closeup") && truthy(sub.Get("dither_closeup")))
                return true;
        }
    }
    return false;
}
} // namespace

// Single memory-decode texture path shared by preloadTextures and the
// per-material fallback: bytes come from the configured TextureSource
// (host files or VFS). Runtime clusters decode/upload via
// LoadKtxTextureMemory; cook-mode clusters skip the GPU entirely and mint
// fake handles (Handle::Mint ids) that only feed MaterialValues slots and
// the serializer's slot->uri remap. Either way the asset URI, sampler
// params and source bytes are registered/stashed on the WorldPage.
smvk::TextureHandle SourceSceneImporter::loadTextureForImage(int imageIndex, int textureIndex) {
    auto cached = textureCache.find(imageIndex);
    if (cached != textureCache.end())
        return cached->second;
    if (imageIndex < 0 || imageIndex >= (int)sourceScene_.images.size())
        return {};
    const smvk::source::Image& img = sourceScene_.images[imageIndex];
    // LoadModelFromSourceFile EXTRACTS embedded images (data: URIs, GLB
    // bufferView payloads) to sidecar files and rewrites their uris, so
    // an empty/data uri here means a model that bypassed the loader —
    // an invariant failure, loud in debug, a missing texture in release.
    if (img.uri.empty() || starts_with(img.uri, "data:")) {
        assert(false && "Internal textures not supported for gltf loading.");
        return {};
    }
    if (!textureSource)
        return {};
    // Input plugs (texture relink; see SourceTextureRemap): an EXACT oldUri
    // match redirects the byte read BEFORE the source is consulted — the
    // registered identity stays the ORIGINAL image's below (the import
    // stays addressable at its authored uri; the plug is a pure input).
    // Read order: the configured source first (relative/VFS-friendly),
    // then the raw host path (the plug is authored as a host path).
    std::optional<std::vector<uint8_t>> bytes;
    if (textureRemaps_) {
        for (const SourceTextureRemap& r : *textureRemaps_) {
            if (r.oldUri != img.uri || r.newPath.empty())
                continue;
            bytes = textureSource->ReadBytes(r.newPath);
            if (!bytes || bytes->empty())
                bytes = ReadHostBytes(std::filesystem::path(r.newPath));
            break;
        }
    }
    if (!bytes)
        bytes = readImageBytes(img.uri, imageIndex);
    if (!bytes || bytes->empty()) {
        std::cerr << "Texture source missing image: " << img.uri << std::endl;
        noteImage(imageIndex, "", false);
        return {};
    }
    const std::string identity = textureSource->ResolveIdentity(img.uri);
    // File-node intent for this image (colorspace for conversion, sampler
    // override below); null when no file node covers it.
    const tour::FileNode* fn = matchFileNode(img.uri);
    // KTX2 passes through; anything else promotes a fresh `.ktx2`
    // sidecar or transcodes in-process (+caches the sidecar when
    // host-backed). Unconvertible sources fail loudly here in both
    // modes (cook mints below, runtime uploads below).
    {
        std::vector<uint8_t> ktx;
        std::string kerr;
        if (!resolveKtxBytes(img.uri, std::move(*bytes), imageIndex, ktx, kerr)) {
            std::cerr << (cluster.IsOfflineMode() ? "Offline: " : "Texture: ") << kerr << std::endl;
            noteImage(imageIndex, "", false);
            return {};
        }
        bytes = std::move(ktx);
    }

    smvk::TextureHandle h;
    if (cluster.IsOfflineMode()) {
        h = smvk::TextureHandle::Mint(cluster.AllocOfflineTextureId());
    } else {
        if (!cluster.ctx_)
            return {};
        if (textureStreamer_ != nullptr && !identity.empty()) {
            // Streaming path: stash the payload in the cluster FIRST – the
            // streamer keeps a non-owning view of it for future upgrades –
            // then upload only the initial tail.
            cluster.SetTextureSource(identity, std::move(*bytes));
            const std::vector<uint8_t>* stored = cluster.GetTextureSource(identity);
            if (!stored || stored->empty())
                return {};
            textureStreamer_->TrackPage(cluster);
            auto holder = textureStreamer_->StreamTexture(stored->data(), stored->size(), identity);
            if (!holder.valid())
                return {};
            h = holder;
            cluster.textures.create(std::move(holder));
        } else {
            auto holder =
                smvk::LoadKtxTextureMemory(*cluster.ctx_, bytes->data(), bytes->size(), identity);
            if (!holder.valid()) {
                noteImage(imageIndex, identity, false);
                return {};
            }
            h = holder;
            cluster.textures.create(std::move(holder));
        }
    }
    textureCache[imageIndex] = h;
    if (!identity.empty()) {
        cluster.RegisterTextureUri(identity, h);
        // Persist authoring sampler (renderer still uses its default;
        // the desc travels into paks for a future sampler pass).
        smvk::TextureSamplerDesc samp;
        if (textureIndex >= 0 && textureIndex < (int)sourceScene_.textures.size()) {
            const int s = sourceScene_.textures[textureIndex].sampler;
            if (s >= 0 && s < (int)sourceScene_.samplers.size()) {
                const auto& ts = sourceScene_.samplers[s];
                samp.magFilter = ts.magFilter;
                samp.minFilter = ts.minFilter;
                samp.wrapS = ts.wrapS;
                samp.wrapT = ts.wrapT;
            }
        }
        // A covering file node wins over the glTF sampler (authored
        // tiling/filter intent travels with the image definition).
        if (fn)
            ApplyFileNodeSampler(samp, *fn);
        cluster.RegisterTextureSampler(identity, samp);
        // The streaming path already stashed the payload above (moved-from
        // `bytes` is empty there); the full-res path stashes it here.
        if (bytes.has_value() && !bytes->empty())
            cluster.SetTextureSource(identity, std::move(*bytes));
    }
    noteImage(imageIndex, identity, true);
    return h;
}

// ---- importer data rows (see setImportImages) --------------------------
SourceImportImage* SourceSceneImporter::importImageRow(int imageIndex) {
    if (!importImages_ || imageIndex < 0 || imageIndex >= (int)sourceScene_.images.size())
        return nullptr;
    auto it = importImageRows_.find(imageIndex);
    if (it != importImageRows_.end())
        return &(*importImages_)[it->second];
    SourceImportImage row{};
    row.source = gltfModelPath.generic_string();
    row.uri = sourceScene_.images[size_t(imageIndex)].uri;
    importImages_->push_back(std::move(row));
    importImageRows_[imageIndex] = importImages_->size() - 1;
    return &importImages_->back();
}

void SourceSceneImporter::noteImage(int imageIndex, const std::string& identity, bool loaded) {
    if (SourceImportImage* row = importImageRow(imageIndex)) {
        row->identity = identity;
        row->loaded = loaded;
    }
}

void SourceSceneImporter::noteImageUser(int imageIndex,
                                        const std::string& materialUri,
                                        const char* slot) {
    if (SourceImportImage* row = importImageRow(imageIndex)) {
        SourceImportImage::User u{};
        u.materialUri = materialUri;
        u.slot = slot;
        row->users.push_back(u);
    }
}

// ---- source-model loading: glTF (ASCII), GLB (binary), OBJ (adapter) ----
namespace {

// Keep-the-bytes image loader (installed on every tinygltf load): an
// image with an authored uri is an EXTERNAL FILE — the importer reads
// it through the TextureSource lane (remaps, VFS, sidecars), so the
// tinygltf-side read+decode is skipped entirely (the default loader
// stb-decodes every image nobody downstream ever looks at). An image
// with an EMPTY uri is EMBEDDED (a data: URI or a GLB bufferView
// payload): tinygltf hands this callback the ENCODED file bytes, and
// they are kept verbatim (as_is) for the extraction below — the whole
// downstream (texture sources, .material TexRefs, project staging,
// the content digest) addresses images as FILES, so
// extract-to-sidecar is the one shape that needs no second texture
// path anywhere in the pipeline.
bool KeepImageBytesAsIs(tinygltf::Image* image,
                        int imageIdx,
                        std::string* err,
                        std::string* warn,
                        int reqWidth,
                        int reqHeight,
                        const unsigned char* bytes,
                        int size,
                        void* userData) {
    (void)imageIdx;
    (void)err;
    (void)warn;
    (void)reqWidth;
    (void)reqHeight;
    (void)userData;
    if (!image || bytes == nullptr || size <= 0)
        return true; // nothing stashed; tinygltf reports empties itself
    if (!image->uri.empty())
        return true; // external file: the TextureSource lane owns it
    image->as_is = true;
    image->image.assign(bytes, bytes + size);
    return true;
}

// The payload file extension for an embedded image: the authored
// mimeType when present (glTF only REQUIRES it with a bufferView, and
// real-world files lie or omit it), then a magic sniff, then ".bin" —
// an unknown payload keeps the sidecar name stable and fails LOUDLY
// in the KTX transcode right after (never a silent wrong decode).
std::string EmbeddedImageExtension(const tinygltf::Image& img) {
    if (img.mimeType == "image/jpeg")
        return ".jpg";
    if (img.mimeType == "image/png")
        return ".png";
    if (img.mimeType == "image/bmp")
        return ".bmp";
    if (img.mimeType == "image/gif")
        return ".gif";
    if (img.mimeType == "image/ktx" || img.mimeType == "image/ktx2")
        return ".ktx2";
    if (img.image.size() >= 12) {
        const uint8_t* b = img.image.data();
        if (b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G')
            return ".png";
        if (b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF)
            return ".jpg";
        if (b[0] == 'B' && b[1] == 'M')
            return ".bmp";
        if (b[0] == 'G' && b[1] == 'I' && b[2] == 'F' && b[3] == '8')
            return ".gif";
        if (IsKtx2Payload(img.image))
            return ".ktx2";
    }
    return ".bin";
}

// Write-if-changed: identical bytes keep the existing file (and its
// mtime) — a re-import of an unchanged source stays watcher-silent,
// and the digest/staleness machinery never sees churn.
bool WriteBytesIfChanged(const std::filesystem::path& p, const std::vector<uint8_t>& bytes) {
    if (auto cur = ReadHostBytes(p); cur && *cur == bytes)
        return true;
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f)
        return false;
    f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    return f.good();
}

// Extract every EMBEDDED image (empty uri: data: URIs, GLB bufferView
// payloads) to a sidecar file beside the source and REWRITE its uri to
// that file (relative + POSIX, so HostTextureSource's baseDir read,
// the .material TexRef, the project dependency staging and the content
// digest all treat it exactly like an authored external texture). The
// name carries the source extension as an infix: foo.gltf and foo.glb
// families sharing ONE directory would otherwise fight over
// foo_img0.png (different content under one name = digest flapping +
// extraction clobber, forever).
//
// A failed write is a LOUD failure (the load fails): every consumer
// downstream needs the file, and an in-memory fallback would silently
// drop the texture out of the .material artifact instead.
bool ExtractEmbeddedImages(tinygltf::Model& model, const std::filesystem::path& sourcePath) {
    const std::string stem = sourcePath.stem().generic_string();
    std::string srcExt = sourcePath.extension().string();
    for (char& c : srcExt)
        c = char(std::tolower((unsigned char)c));
    const std::string srcTag = srcExt.size() > 1 ? srcExt.substr(1) : "src";
    for (size_t i = 0; i < model.images.size(); ++i) {
        tinygltf::Image& img = model.images[i];
        if (!img.uri.empty() && !starts_with(img.uri, "data:"))
            continue; // authored external file — nothing to extract
        if (img.image.empty() || !img.as_is) {
            std::cerr << "Embedded image " << i << " of '" << sourcePath.generic_string()
                      << "' has no kept bytes"
                      << " (image loader mismatch) — cannot extract" << std::endl;
            return false;
        }
        std::ostringstream name;
        name << stem << "_" << srcTag << "_img" << i << EmbeddedImageExtension(img);
        const std::filesystem::path sidecar = sourcePath.parent_path() / name.str();
        if (!WriteBytesIfChanged(sidecar, img.image)) {
            std::cerr << "Embedded-image extraction FAILED (read-only"
                         " source directory?): '"
                      << sidecar.generic_string() << "'" << std::endl;
            return false;
        }
        std::cerr << "Extracted embedded image: " << sidecar.generic_string() << " ("
                  << img.image.size() << " B)" << std::endl;
        img.uri = name.str();
        img.image.clear();
        img.image.shrink_to_fit();
        img.as_is = false;
        img.bufferView = -1; // the uri is the identity now
    }
    return true;
}

} // namespace

// The OpenUSD dispatch pointer. Null in the runtime/cookers (which never link
// the usd_import library); the Import tool + USD tests link usd_import, whose
// static registrar sets it to LoadUsdFileAsModel. This indirection keeps the
// runtime USD-agnostic: source_import carries no USD link and no USD DLLs.
bool (*UsdFileAsModel)(tinygltf::Model&,
                       const std::filesystem::path&,
                       std::vector<std::string>&) = nullptr;

// The baked-placement accessors (the USD PointInstancer expansion), same
// indirection: null in the runtime/cookers, set by usd_import's registrar.
const tour::BakedPlacementAsset* (*LastImportedBakedPlacement)() = nullptr;
tour::BakedPlacementAsset* (*MutableLastImportedBakedPlacement)() = nullptr;

bool LoadModelFromSourceFile(tinygltf::Model& model,
                             const char* filename,
                             std::vector<std::string>* extraDeps) {
    const std::filesystem::path path{filename};
    std::string ext = path.extension().string();
    for (char& c : ext)
        c = char(std::tolower((unsigned char)c));
    // OBJ (tinyobjloader adapter, obj_import.cpp): builds the
    // tinygltf::Model interchange form in memory; the .mtl files it
    // consumed land in extraDeps (source dependencies the synthetic
    // model cannot express for the digest/staging machinery).
    if (ext == ".obj") {
        std::vector<std::string> sink;
        return LoadObjFileAsModel(model, path, extraDeps ? *extraDeps : sink);
    }

    if (ext == ".usd" || ext == ".usda" || ext == ".usdc" || ext == ".usdz") {
        // Lazy-load the optional USD adapter DLL on first .usd import. Until
        // then the process has not touched the OpenUSD runtime, so glTF/OBJ
        // imports never require the USD SDK on PATH.
        if (!UsdFileAsModel) {
            source_import::UsdAdapterApi api;
            std::string err;
            if (!source_import::LoadUsdAdapter(&api, &err)) {
                std::cerr << "USD import disabled: " << err << std::endl;
                return false;
            }
            UsdFileAsModel = api.loadUsdFileAsModel;
            LastImportedBakedPlacement = api.lastBakedPlacement;
            MutableLastImportedBakedPlacement = api.mutableBakedPlacement;
        }
        std::vector<std::string> sink;
        return UsdFileAsModel(model, path, extraDeps ? *extraDeps : sink);
    }

    tinygltf::TinyGLTF loader;
    loader.SetImageLoader(&KeepImageBytesAsIs, nullptr);
    std::string err;
    std::string warn;
    // GLB is detected by MAGIC, never by extension (the CLI's extension
    // gate is a UX hint, not the format decision — a .gltf-named GLB or
    // a .glb-named JSON both load correctly).
    bool isBinary = false;
    {
        std::ifstream f(path, std::ios::binary);
        char magic[4] = {};
        isBinary = f && f.read(magic, 4) && std::memcmp(magic, "glTF", 4) == 0;
    }
    const bool res = isBinary ? loader.LoadBinaryFromFile(&model, &err, &warn, filename)
                              : loader.LoadASCIIFromFile(&model, &err, &warn, filename);
#ifndef NDEBUG
    if (!warn.empty()) {
        std::cout << "WARN: " << warn << std::endl;
    }
#endif

    if (!err.empty()) {
        std::cout << "ERR: " << err << std::endl;
    }

    if (!res)
        std::cout << "Failed to load glTF: " << filename << std::endl;
#ifndef NDEBUG
    else
        std::cout << "Loaded glTF: " << filename << std::endl;
#endif
    if (!res)
        return false;
    // data: URIs + GLB bufferView images become sidecar files here —
    // the ONE place embedded textures enter the file-based pipeline.
    return ExtractEmbeddedImages(model, path);
}
std::optional<GltfTextureRef> GltfResolveTexture(const tinygltf::Model& model,
                                                 const tinygltf::TextureInfo& texInfo) {
    if (texInfo.index < 0 || texInfo.index >= (int)model.textures.size())
        return std::nullopt;
    const tinygltf::Texture& tex = model.textures[texInfo.index];
    GltfTextureRef out{};
    out.textureIndex = texInfo.index;
    out.texCoord = texInfo.texCoord;

    if (tex.source >= 0 && tex.source < (int)model.images.size())
        out.imageIndex = tex.source;
    if (tex.sampler >= 0 && tex.sampler < (int)model.samplers.size())
        out.samplerIndex = tex.sampler;

    if (out.imageIndex < 0)
        return std::nullopt; // some files might omit source if using extensions
    return out;
}
std::optional<GltfTextureRef> GtlfResolveNormalTexture(const tinygltf::Model& model,
                                                       const tinygltf::NormalTextureInfo& nrm) {
    if (nrm.index < 0 || nrm.index >= (int)model.textures.size())
        return std::nullopt;
    const tinygltf::Texture& tex = model.textures[nrm.index];
    GltfTextureRef out{};
    out.textureIndex = nrm.index;
    out.texCoord = nrm.texCoord;
    out.scaleOrStrength = (float)nrm.scale;

    if (tex.source >= 0 && tex.source < (int)model.images.size())
        out.imageIndex = tex.source;
    if (tex.sampler >= 0 && tex.sampler < (int)model.samplers.size())
        out.samplerIndex = tex.sampler;

    if (out.imageIndex < 0)
        return std::nullopt;
    return out;
}
std::optional<GltfTextureRef> GLtfResolveOcclusionTexture(
    const tinygltf::Model& model,
    const tinygltf::OcclusionTextureInfo& occ) {
    if (occ.index < 0 || occ.index >= (int)model.textures.size())
        return std::nullopt;
    const tinygltf::Texture& tex = model.textures[occ.index];
    GltfTextureRef out{};
    out.textureIndex = occ.index;
    out.texCoord = occ.texCoord;
    out.scaleOrStrength = (float)occ.strength;

    if (tex.source >= 0 && tex.source < (int)model.images.size())
        out.imageIndex = tex.source;
    if (tex.sampler >= 0 && tex.sampler < (int)model.samplers.size())
        out.samplerIndex = tex.sampler;

    if (out.imageIndex < 0)
        return std::nullopt;
    return out;
}
// Resolves a raw texture index (used by material extensions that carry
// plain {index, texCoord} objects instead of TextureInfo, e.g.
// KHR_materials_pbrSpecularGlossiness diffuse/specular textures).
std::optional<GltfTextureRef> GltfResolveTextureIndex(const tinygltf::Model& model,
                                                      int texIndex,
                                                      int texCoord = 0) {
    if (texIndex < 0 || texIndex >= (int)model.textures.size())
        return std::nullopt;
    const tinygltf::Texture& tex = model.textures[texIndex];
    GltfTextureRef out{};
    out.textureIndex = texIndex;
    out.texCoord = texCoord;
    if (tex.source >= 0 && tex.source < (int)model.images.size())
        out.imageIndex = tex.source;
    if (tex.sampler >= 0 && tex.sampler < (int)model.samplers.size())
        out.samplerIndex = tex.sampler;
    if (out.imageIndex < 0)
        return std::nullopt;
    return out;
}
// Reads an extension sub-object integer (tinygltf::Value numbers are double).
int GltfExtensionTextureIndex(const tinygltf::Value::Object& obj, const char* key) {
    auto f = obj.find(key);
    if (f == obj.end() || !f->second.IsObject())
        return -1;
    const auto& t = f->second.Get<tinygltf::Value::Object>();
    auto fi = t.find("index");
    if (fi == t.end() || !fi->second.IsNumber())
        return -1;
    int texCoord = 0;
    if (auto tc = t.find("texCoord"); tc != t.end() && tc->second.IsNumber())
        texCoord = static_cast<int>(tc->second.GetNumberAsDouble());
    (void)texCoord;
    return static_cast<int>(fi->second.GetNumberAsDouble());
}
static GltfMaterial ExtractMaterial(const tinygltf::Model& model, int materialIndex) {
    assert(materialIndex >= 0);
    assert(static_cast<size_t>(materialIndex) < model.materials.size());

    const tinygltf::Material& m = model.materials[materialIndex];

    GltfMaterial mat{};

    mat.name = m.name;

    // -------------------------------------------------------------------------
    // PBR Metallic-Roughness
    // -------------------------------------------------------------------------

    if (m.pbrMetallicRoughness.baseColorFactor.size() == 4) {
        for (int k = 0; k < 4; ++k) {
            mat.baseColorFactor[k] = m.pbrMetallicRoughness.baseColorFactor[k];
        }
    }

    mat.metallicFactor = m.pbrMetallicRoughness.metallicFactor;

    mat.roughnessFactor = m.pbrMetallicRoughness.roughnessFactor;

    // -------------------------------------------------------------------------
    // Textures
    // -------------------------------------------------------------------------

    if (auto t = GltfResolveTexture(model, m.pbrMetallicRoughness.baseColorTexture)) {
        mat.baseColorTex = *t;
    }

    if (auto t = GltfResolveTexture(model, m.pbrMetallicRoughness.metallicRoughnessTexture)) {
        mat.metallicRoughnessTex = *t;
    }

    if (auto t = GtlfResolveNormalTexture(model, m.normalTexture)) {
        mat.normalTex = *t;
    }

    if (auto t = GLtfResolveOcclusionTexture(model, m.occlusionTexture)) {
        mat.occlusionTex = *t;
    }

    if (auto t = GltfResolveTexture(model, m.emissiveTexture)) {
        mat.emissiveTex = *t;
    }

    if (m.emissiveFactor.size() == 3) {
        for (int k = 0; k < 3; ++k) {
            mat.emissiveFactor[k] = m.emissiveFactor[k];
        }
    }

    // Extensions: KHR_materials_unlit, KHR_materials_emissive_strength
    {
        auto it = m.extensions.find("KHR_materials_unlit");
        if (it != m.extensions.end()) {
            mat.unlit = true;
        }
        auto it2 = m.extensions.find("KHR_materials_emissive_strength");
        if (it2 != m.extensions.end() && it2->second.IsObject()) {
            const auto& obj = it2->second.Get<tinygltf::Value::Object>();
            auto f = obj.find("emissiveStrength");
            if (f != obj.end() && f->second.IsNumber()) {
                mat.emissiveStrength = f->second.GetNumberAsDouble();
            }
        }
    }

    // SMVK_materials_shadows: cook-stamped shadow participation
    // ({"castShadow": false} on decal overlay materials).
    if (auto it = m.extensions.find("SMVK_materials_shadows");
        it != m.extensions.end() && it->second.IsObject()) {
        const auto& obj = it->second.Get<tinygltf::Value::Object>();
        if (auto f = obj.find("castShadow");
            f != obj.end() && (f->second.IsBool() || f->second.IsNumber())) {
            mat.castsShadows =
                f->second.IsBool() ? f->second.Get<bool>() : f->second.GetNumberAsDouble() != 0.0;
        }
    }

    // SMVK_materials_contactShadows: receive participation for the sun
    // contact march ({"receive": false} on mirror-like / emissive
    // materials). Default receive.
    if (auto it = m.extensions.find("SMVK_materials_contactShadows");
        it != m.extensions.end() && it->second.IsObject()) {
        const auto& obj = it->second.Get<tinygltf::Value::Object>();
        if (auto f = obj.find("receive");
            f != obj.end() && (f->second.IsBool() || f->second.IsNumber())) {
            mat.receiveContactShadows =
                f->second.IsBool() ? f->second.Get<bool>() : f->second.GetNumberAsDouble() != 0.0;
        }
    }

    // Tourmaline cloth extension: opt in to The Order: 1886 velvet BRDF.
    // Standard glTF surfaces remain unchanged unless explicitly tagged.
    // Thin-surface wrap and backlighting on opaque or alpha-tested foliage.
    if (auto it = m.extensions.find("SMVK_materials_translucency");
        it != m.extensions.end() && it->second.IsObject()) {
        const auto& obj = it->second.Get<tinygltf::Value::Object>();
        if (auto f = obj.find("factor"); f != obj.end() && f->second.IsNumber())
            mat.translucency = std::clamp(float(f->second.GetNumberAsDouble()), 0.0f, 1.0f);
        if (auto f = obj.find("keepBackfaceNormals"); f != obj.end() && f->second.IsBool())
            mat.keepBackfaceNormals = f->second.Get<bool>();
    }
    if (auto it = m.extensions.find("SMVK_materials_clothSheen");
        it != m.extensions.end() && it->second.IsObject()) {
        const auto& obj = it->second.Get<tinygltf::Value::Object>();
        if (auto f = obj.find("enabled"); f != obj.end() && f->second.IsBool())
            mat.clothSheen = f->second.Get<bool>();
    }
    if (auto it = m.extensions.find("SMVK_materials_skinDualLobe");
        it != m.extensions.end() && it->second.IsObject()) {
        const auto& obj = it->second.Get<tinygltf::Value::Object>();
        if (auto f = obj.find("enabled"); f != obj.end() && f->second.IsBool())
            mat.skinDualLobe = f->second.Get<bool>();
    }
    if (auto it = m.extensions.find("SMVK_materials_vegetation");
        it != m.extensions.end() && it->second.IsObject()) {
        const auto& obj = it->second.Get<tinygltf::Value::Object>();
        if (auto f = obj.find("enabled"); f != obj.end() && f->second.IsBool())
            mat.vegetation = f->second.Get<bool>();
    }

    // KHR_materials_pbrSpecularGlossiness fallback (FBX2glTF assets such as
    // Bistro: 234/254 materials carry ONLY this extension, no core
    // pbrMetallicRoughness textures). diffuseTexture/diffuseFactor map onto
    // the metal-rough base color; glossinessFactor tunes roughness
    // (metallic forced to dielectric 0). The specular-glossiness packing
    // (specular RGB + glossiness A) has no metal-rough equivalent, so that
    // texture is intentionally skipped.
    {
        auto it = m.extensions.find("KHR_materials_pbrSpecularGlossiness");
        if (it != m.extensions.end() && it->second.IsObject()) {
            const auto& obj = it->second.Get<tinygltf::Value::Object>();
            const int diffuseIdx = GltfExtensionTextureIndex(obj, "diffuseTexture");
            if (!mat.baseColorTex) {
                if (auto t = GltfResolveTextureIndex(model, diffuseIdx))
                    mat.baseColorTex = *t;
            }
            if (auto f = obj.find("diffuseFactor"); f != obj.end() && f->second.IsArray()) {
                const auto& arr = f->second.Get<tinygltf::Value::Array>();
                // tinygltf defaults baseColorFactor to [1,1,1,1] (non-empty),
                // so emptiness can never detect "no core color" — compare
                // against the default instead.
                const auto& bcf = m.pbrMetallicRoughness.baseColorFactor;
                const bool coreFactorDefault = bcf.size() < 4 || (bcf[0] == 1.0 && bcf[1] == 1.0 &&
                                                                  bcf[2] == 1.0 && bcf[3] == 1.0);
                const bool hasPbrColor =
                    m.pbrMetallicRoughness.baseColorTexture.index >= 0 || !coreFactorDefault;
                if (!hasPbrColor && arr.size() >= 3) {
                    for (int k = 0; k < 3 && k < (int)arr.size(); ++k)
                        if (arr[k].IsNumber())
                            mat.baseColorFactor[k] = arr[k].GetNumberAsDouble();
                    if (arr.size() >= 4 && arr[3].IsNumber())
                        mat.baseColorFactor[3] = arr[3].GetNumberAsDouble();
                }
            }
            // Dielectric default for spec-gloss-only materials; glossiness
            // inverts to roughness when the core block is at its default.
            // LUMBERYARD BISTRO NOTE: the spec-gloss specularGlossinessTexture
            // is a near-constant specular COLOR (gray RGB, A=255) — FBX2glTF
            // wired the FBX SpecularColor slot; there is no ORM packing and
            // no per-pixel gloss (A is constant). Per-material gloss lives in
            // glossinessFactor only, so the texture is never sampled.
            const bool coreUntouched = m.pbrMetallicRoughness.metallicFactor == 1.0 &&
                                       m.pbrMetallicRoughness.roughnessFactor == 1.0;
            if (coreUntouched) {
                mat.metallicFactor = 0.0;
                if (auto f = obj.find("glossinessFactor"); f != obj.end() && f->second.IsNumber()) {
                    const double gloss = f->second.GetNumberAsDouble();
                    mat.roughnessFactor = std::clamp(1.0 - gloss, 0.05, 1.0);
                } else {
                    mat.roughnessFactor = 0.6;
                }
            }
        }
    }

    // KHR_materials_transmission -> BLEND transparent. The engine has
    // no transmission path, so transmissive glass (e.g. Bistro windows)
    // is approximated with alpha blend. Alpha derives from
    // (1 - transmissionFactor) unless the material already carries an
    // alpha < 1. Double-sided so panes are visible from both sides
    // (pipeline cull None via doubleSided).
    // Downstream this yields AlphaMode::Blend -> IteratorFlagBit_Transparent
    // (back-to-front sorted transparent pass, no shadow/depth-prepass
    // caster, bypasses the opaque/masked gfx-filter draw sets) with
    // AlphaBlend + depth-test/no-write from MakePipelineStateForMaterial.
    double transmissionFactor = 0.0;
    if (auto it = m.extensions.find("KHR_materials_transmission");
        it != m.extensions.end() && it->second.IsObject()) {
        const auto& obj = it->second.Get<tinygltf::Value::Object>();
        if (auto f = obj.find("transmissionFactor"); f != obj.end() && f->second.IsNumber())
            transmissionFactor = f->second.GetNumberAsDouble();
    }

    // -------------------------------------------------------------------------
    // Rasterization
    // -------------------------------------------------------------------------

    mat.alphaMode = ParseAlphaMode(m.alphaMode);

    mat.alphaCutoff = m.alphaCutoff;

    mat.doubleSided = m.doubleSided;

    // Transmissive override last so it wins over the raw copy above.
    // Metallic is forced dielectric: transmissive panes are glass, and
    // an absent core factor defaults to 1.0 (fully metallic) per spec.
    if (transmissionFactor > 0.001) {
        mat.alphaMode = GltfAlphaMode::Blend;
        mat.metallicFactor = 0.0;
        if (mat.baseColorFactor[3] >= 0.999)
            mat.baseColorFactor[3] = std::clamp(1.0 - transmissionFactor, 0.05, 1.0);
        mat.doubleSided = true;
    }

    // Untouched core PBR block (no metallicRoughness texture, spec-default
    // metallic=1/roughness=1): tinygltf cannot tell "omitted" from
    // "authored 1.0", and the spec default prints every such mesh as metal
    // (F0 = albedo kills diffuse; SSR/specular fire everywhere). Forced
    // dielectric 0 like every other default path here (spec-gloss
    // fallback, transmission, default material). Materials WITH an MR
    // texture keep factor 1.0 (it multiplies the texel, per spec), and an
    // authored roughness < 1.0 keeps its metallic as written.
    if (!mat.metallicRoughnessTex && mat.metallicFactor == 1.0 && mat.roughnessFactor == 1.0)
        mat.metallicFactor = 0.0;

    return mat;
}
void SourceSceneImporter::preloadTextures() {
    // Collect every image referenced by any material (dedup by imageIndex).
    // Per-material creation later hits textureCache; anything missed here
    // still loads sequentially via loadTextureForImage.
    // Bytes come from the configured TextureSource (host or VFS) and are
    // decoded/uploaded in parallel from memory; registration (URI, sampler,
    // source stash) mirrors loadTextureForImage so both paths agree.
    std::vector<int> imageIndices;
    imageIndices.reserve(sourceScene_.images.size());
    std::unordered_map<int, int> firstTextureForImage; // imageIndex -> textureIndex (sampler)
    {
        std::vector<bool> seen(sourceScene_.images.size(), false);
        auto note = [&](const std::optional<GltfTextureRef>& ref) {
            if (!ref || ref->imageIndex < 0 || ref->imageIndex >= (int)sourceScene_.images.size())
                return;
            if (!seen[ref->imageIndex]) {
                seen[ref->imageIndex] = true;
                imageIndices.push_back(ref->imageIndex);
                firstTextureForImage[ref->imageIndex] = ref->textureIndex;
            }
        };
        for (const smvk::source::Material& mat : sourceScene_.materials) {
            note(mat.baseColorTex);
            note(mat.metallicRoughnessTex);
            note(mat.normalTex);
            note(mat.occlusionTex);
            note(mat.emissiveTex);
        }
    }

    if (!textureSource)
        return;

    struct Pending {
        int imageIndex = -1;
        int textureIndex = -1;
        std::string uri; // glTF-relative image URI (sidecar + file-node key)
        std::string identity;
        std::vector<uint8_t> bytes;
    };
    std::vector<Pending> pendings;
    pendings.reserve(imageIndices.size());
    for (int imageIndex : imageIndices) {
        if (textureCache.find(imageIndex) != textureCache.end())
            continue;
        const smvk::source::Image& img = sourceScene_.images[imageIndex];
        // Embedded / data-URI images are EXTRACTED to sidecar files by
        // LoadModelFromSourceFile (uri rewritten), so an empty/data uri
        // here means a model that bypassed the loader — same policy as
        // loadTextureForImage: skip here, the sequential path asserts.
        if (img.uri.empty() || starts_with(img.uri, "data:"))
            continue;
        // Input plugs (texture relink): EXACT oldUri match redirects the
        // read (mirrors loadTextureForImage; the identity stays the
        // original's below).
        std::optional<std::vector<uint8_t>> bytes;
        if (textureRemaps_) {
            for (const SourceTextureRemap& r : *textureRemaps_) {
                if (r.oldUri != img.uri || r.newPath.empty())
                    continue;
                bytes = textureSource->ReadBytes(r.newPath);
                if (!bytes || bytes->empty())
                    bytes = ReadHostBytes(std::filesystem::path(r.newPath));
                break;
            }
        }
        if (!bytes)
            bytes = readImageBytes(img.uri, imageIndex);
        if (!bytes || bytes->empty()) {
            std::cerr << "Texture source missing image: " << img.uri << std::endl;
            continue;
        }
        Pending p;
        p.imageIndex = imageIndex;
        auto tf = firstTextureForImage.find(imageIndex);
        p.textureIndex = tf != firstTextureForImage.end() ? tf->second : -1;
        p.uri = img.uri;
        p.identity = textureSource->ResolveIdentity(img.uri);
        p.bytes = std::move(*bytes);
        pendings.push_back(std::move(p));
    }

    if (pendings.empty())
        return;

    // Cook mode: no GPU at all — KTX2 passes through, anything else
    // promotes a fresh `.ktx2` sidecar or transcodes in-process; then mint
    // stable ids, register uri/sampler/source, done. Everything here is
    // CPU-only so no threads are needed.
    if (cluster.IsOfflineMode()) {
        for (Pending& p : pendings) {
            std::vector<uint8_t> ktx;
            std::string kerr;
            if (!resolveKtxBytes(p.uri, std::move(p.bytes), p.imageIndex, ktx, kerr)) {
                std::cerr << "Offline: " << kerr << std::endl;
                continue;
            }
            p.bytes = std::move(ktx);
            const smvk::TextureHandle h =
                smvk::TextureHandle::Mint(cluster.AllocOfflineTextureId());
            textureCache[p.imageIndex] = h;
            if (!p.identity.empty()) {
                cluster.RegisterTextureUri(p.identity, h);
                smvk::TextureSamplerDesc samp;
                if (p.textureIndex >= 0 && p.textureIndex < (int)sourceScene_.textures.size()) {
                    const int s = sourceScene_.textures[p.textureIndex].sampler;
                    if (s >= 0 && s < (int)sourceScene_.samplers.size()) {
                        const auto& ts = sourceScene_.samplers[s];
                        samp.magFilter = ts.magFilter;
                        samp.minFilter = ts.minFilter;
                        samp.wrapS = ts.wrapS;
                        samp.wrapT = ts.wrapT;
                    }
                }
                // A covering file node wins over the glTF sampler.
                if (const tour::FileNode* fn = matchFileNode(p.uri))
                    ApplyFileNodeSampler(samp, *fn);
                cluster.RegisterTextureSampler(p.identity, samp);
                cluster.SetTextureSource(p.identity, std::move(p.bytes));
            }
        }
#ifndef NDEBUG
        std::cout << "Cook-staged " << pendings.size() << " texture payloads" << std::endl;
#endif
        return;
    }

    // Streaming path: tail-resident uploads through the TextureStreamer.
    // Payloads are stashed in the cluster first (the streamer views
    // cluster-owned bytes for future upgrades); decode + tail upload runs
    // on workers, registration back on this thread. The pool joins before
    // return, so no frames can interleave (same contract as full-res).
    if (textureStreamer_ != nullptr && cluster.ctx_ != nullptr) {
        textureStreamer_->TrackPage(cluster);
        const auto t0 = std::chrono::steady_clock::now();
        for (Pending& p : pendings) {
            if (!p.identity.empty())
                cluster.SetTextureSource(p.identity, std::move(p.bytes));
        }
        size_t threadCount = std::thread::hardware_concurrency();
        if (threadCount == 0)
            threadCount = 4;
        if (threadCount > pendings.size())
            threadCount = pendings.size();
        size_t succeeded = 0, failed = 0;
        {
            smvk::ThreadPool pool(threadCount);
            std::vector<std::future<std::pair<int, smvk::Holder<smvk::TextureHandle>>>> futures;
            futures.reserve(pendings.size());
            for (size_t i = 0; i < pendings.size(); ++i) {
                // Borrow the cluster-owned payload (stable after the stash
                // loop above; registration below only runs after join).
                const std::vector<uint8_t>* stored = cluster.GetTextureSource(pendings[i].identity);
                const std::string identity = pendings[i].identity;
                futures.push_back(pool.enqueue([this, stored, identity] {
                    smvk::Holder<smvk::TextureHandle> holder;
                    if (stored && !stored->empty())
                        holder = textureStreamer_->StreamTexture(
                            stored->data(), stored->size(), identity);
                    return std::make_pair(0, std::move(holder));
                }));
            }
            for (size_t i = 0; i < futures.size(); ++i) {
                try {
                    auto [unused, holder] = futures[i].get();
                    (void)unused;
                    if (!holder.valid()) {
                        ++failed;
                        continue;
                    }
                    ++succeeded;
                    Pending& p = pendings[i];
                    smvk::TextureHandle h = holder;
                    cluster.textures.create(std::move(holder));
                    textureCache[p.imageIndex] = h;
                    if (!p.identity.empty()) {
                        cluster.RegisterTextureUri(p.identity, h);
                        smvk::TextureSamplerDesc samp;
                        if (p.textureIndex >= 0 &&
                            p.textureIndex < (int)sourceScene_.textures.size()) {
                            const int s = sourceScene_.textures[p.textureIndex].sampler;
                            if (s >= 0 && s < (int)sourceScene_.samplers.size()) {
                                const auto& ts = sourceScene_.samplers[s];
                                samp.magFilter = ts.magFilter;
                                samp.minFilter = ts.minFilter;
                                samp.wrapS = ts.wrapS;
                                samp.wrapT = ts.wrapT;
                            }
                        }
                        cluster.RegisterTextureSampler(p.identity, samp);
                        // Payload already stashed above; nothing to move here.
                    }
                } catch (const std::exception& e) {
                    std::cerr << "Texture streaming worker failed: " << e.what() << std::endl;
                    ++failed;
                }
            }
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(t1 - t0).count();
#ifndef NDEBUG
        std::cout << "Stream-preloaded " << succeeded << "/" << pendings.size() << " textures in "
                  << seconds << "s" << (failed ? " (" + std::to_string(failed) + " failed)" : "")
                  << " (tail-resident)" << std::endl;
#else
        (void)seconds;
        (void)failed;
#endif
        return;
    }

    std::vector<smvk::KtxMemoryJob> jobs;
    jobs.reserve(pendings.size());
    for (size_t i = 0; i < pendings.size(); ++i) {
        jobs.push_back(smvk::KtxMemoryJob{
            static_cast<int>(i),
            pendings[i].bytes.data(),
            pendings[i].bytes.size(),
            pendings[i].identity,
        });
    }

    smvk::ParallelTextureStats stats{};
    auto holders = cluster.ctx_
                       ? smvk::LoadKtxTexturesParallelMemory(*cluster.ctx_, jobs, {}, &stats)
                       : std::unordered_map<int, smvk::Holder<smvk::TextureHandle>>{};

    for (size_t i = 0; i < pendings.size(); ++i) {
        auto hit = holders.find(static_cast<int>(i));
        if (hit == holders.end())
            continue;
        Pending& p = pendings[i];
        smvk::TextureHandle h = hit->second;
        cluster.textures.create(std::move(hit->second));
        textureCache[p.imageIndex] = h;
        if (!p.identity.empty()) {
            cluster.RegisterTextureUri(p.identity, h);
            smvk::TextureSamplerDesc samp;
            if (p.textureIndex >= 0 && p.textureIndex < (int)sourceScene_.textures.size()) {
                const int s = sourceScene_.textures[p.textureIndex].sampler;
                if (s >= 0 && s < (int)sourceScene_.samplers.size()) {
                    const auto& ts = sourceScene_.samplers[s];
                    samp.magFilter = ts.magFilter;
                    samp.minFilter = ts.minFilter;
                    samp.wrapS = ts.wrapS;
                    samp.wrapT = ts.wrapT;
                }
            }
            cluster.RegisterTextureSampler(p.identity, samp);
            cluster.SetTextureSource(p.identity, std::move(p.bytes));
        }
    }

#ifndef NDEBUG
    std::cout << "Preloaded " << stats.succeeded << "/" << stats.requested << " textures in "
              << stats.seconds << "s ("
              << (stats.failed ? std::to_string(stats.failed) + " failed, " : "") << jobs.size()
              << " jobs)" << std::endl;
#endif
    // Uploads are batched into the streamer ring (256MB threshold);
    // GltfToCluster issues the final FlushUploads after scene import.
}

// Basis conversion for the IMPORTED CHAIN TOP (see importUnder): the
// coordFix basis applies ONCE at the top of every imported chain
// (C * M_top) instead of baking vertices + conjugating every node's
// local. Node locals stay RAW (exactly as the glTF author wrote them:
// identity nodes stay identity, rotations/translations read as
// written) and vertices/normals/tangents/AABBs stay raw — the world
// basis of every node is C * gltfWorld, so the render lands exactly
// where the per-node conjugation put it, but the authoring frame is
// honest. Modes:
//   0 = engine fix (180 deg Y: -X,+Y,-Z, det +1, winding preserved)
//   1/3 = skip (already in engine space)
//   2 = Y mirror (det -1; mirrored winding is NOT reflipped — same
//       limitation as before)
inline glm::mat4 CoordFixBasis(int coordFix) {
    glm::mat4 c(1.0f);
    if (coordFix == 2)
        c[1][1] = -1.0f;
    else if (coordFix == 0) {
        c[0][0] = -1.0f;
        c[2][2] = -1.0f;
    }
    return c;
}

glm::mat4 GetNodeLocalTransform(const tinygltf::Node& n) {
    glm::mat4 m(1.0f);
    if (!n.matrix.empty() && n.matrix.size() >= 16) {
        // tinygltf stores matrices as doubles in column-major order;
        // convert element-wise (memcpy would reinterpret double bits).
        float* dst = glm::value_ptr(m);
        for (int i = 0; i < 16; ++i)
            dst[i] = static_cast<float>(n.matrix[i]);
    } else {
        glm::vec3 t(0.0f);
        glm::quat r(1, 0, 0, 0);
        glm::vec3 s(1.0f);

        if (!n.translation.empty())
            t = glm::vec3(n.translation[0], n.translation[1], n.translation[2]);

        if (!n.rotation.empty())
            r = glm::quat(n.rotation[3], n.rotation[0], n.rotation[1], n.rotation[2]);

        if (!n.scale.empty())
            s = glm::vec3(n.scale[0], n.scale[1], n.scale[2]);

        m = glm::translate(glm::mat4(1.0f), t) * glm::mat4_cast(r) * glm::scale(glm::mat4(1.0f), s);
    }
    // RAW as authored: the coordFix basis rides the chain top
    // (importUnder), never the node locals.
    return m;
}

std::string TextureConversionHash(const void* data, size_t size, bool srgb) {
    return TextureConversionHashImpl(data, size, srgb);
}

tour::WorldPageMaterialHandle SourceSceneImporter::getOrCreateMaterial(int gltfMaterialIndex) {
    if (gltfMaterialIndex < 0) {
        if (!defaultMaterialHandle.empty())
            return defaultMaterialHandle;
        tour::MaterialCreateInfo def{};
        def.baseColorFactor = glm::vec4(1.0f);
        def.metallicFactor = 0.0f;
        def.roughnessFactor = 0.9f;
        def.emissiveFactor = glm::vec3(0.0f);
        def.emissiveStrength = 1.0f;
        def.occlusionStrength = 1.0f;
        def.normalScale = 1.0f;
        def.alphaMode = tour::AlphaMode::Opaque;
        def.shadingModel = tour::ShadingModel::DefaultLit;
        def.alphaCutoff = 0.5f;
        def.doubleSided = false;
        defaultMaterialHandle = cluster.CreateMaterial(def);
        if (!modelUriBase.empty())
            cluster.RegisterMaterialUri(smvk::MakeSubUri(modelUriBase, "mat.default"),
                                        defaultMaterialHandle);
        return defaultMaterialHandle;
    }

    assert(static_cast<size_t>(gltfMaterialIndex) < materialCache.size());

    auto& slot = materialCache[gltfMaterialIndex];

    if (!slot.empty()) {
        return slot;
    }

    const smvk::source::Material& mat = sourceScene_.materials[size_t(gltfMaterialIndex)];

    // Importer data users (see setImportImages): every (material, slot)
    // pair that references an image gets noted — loaded AND failed rows
    // alike (the failed ones are exactly what the relink flow targets).
    // The material uri matches the registration below ("<base>#mat.N").
    const std::string matUri =
        modelUriBase.empty()
            ? std::string()
            : smvk::MakeSubUri(modelUriBase, "mat." + std::to_string(gltfMaterialIndex)).Str();
    auto load = [&](const std::optional<GltfTextureRef>& ref,
                    const char* slotName) -> smvk::TextureHandle {
        if (!ref)
            return {};
        noteImageUser(ref->imageIndex, matUri, slotName);
        const smvk::TextureHandle h = loadTextureForImage(ref->imageIndex, ref->textureIndex);
        if (h.valid()) {
            // The PRELOAD path registered this texture without passing
            // here's recording (textureCache short-circuits above); the
            // sequential path already noted the identical row inside
            // loadTextureForImage — this note is idempotent for it and
            // fills the preloaded case.
            noteImage(ref->imageIndex,
                      textureSource ? textureSource->ResolveIdentity(
                                          sourceScene_.images[size_t(ref->imageIndex)].uri)
                                    : std::string(),
                      true);
        }
        return h;
    };

    smvk::TextureHandle baseColorHandle = load(mat.baseColorTex, "baseColorTex");
    smvk::TextureHandle metallicRoughHandle = load(mat.metallicRoughnessTex, "metallicRoughTex");
    smvk::TextureHandle normalHandle = load(mat.normalTex, "normalTex");
    smvk::TextureHandle occlusionHandle = load(mat.occlusionTex, "occlusionTex");
    smvk::TextureHandle emissiveHandle = load(mat.emissiveTex, "emissiveTex");

    tour::MaterialCreateInfo ci{};
    ci.baseColorTexture = baseColorHandle;
    ci.metallicRoughnessTexture = metallicRoughHandle;
    ci.normalTexture = normalHandle;
    ci.occlusionTexture = occlusionHandle;
    ci.emissiveTexture = emissiveHandle;
    // legacy alias
    ci.diffuse = baseColorHandle;
    ci.baseColorFactor = glm::vec4(static_cast<float>(mat.baseColorFactor[0]),
                                   static_cast<float>(mat.baseColorFactor[1]),
                                   static_cast<float>(mat.baseColorFactor[2]),
                                   static_cast<float>(mat.baseColorFactor[3]));
    ci.metallicFactor = static_cast<float>(mat.metallicFactor);
    ci.roughnessFactor = static_cast<float>(mat.roughnessFactor);
    ci.emissiveFactor = glm::vec3(static_cast<float>(mat.emissiveFactor[0]),
                                  static_cast<float>(mat.emissiveFactor[1]),
                                  static_cast<float>(mat.emissiveFactor[2]));
    ci.emissiveStrength = static_cast<float>(mat.emissiveStrength);
    ci.occlusionStrength = mat.occlusionTex ? mat.occlusionTex->scaleOrStrength : 1.0f;
    ci.normalScale = mat.normalTex ? mat.normalTex->scaleOrStrength : 1.0f;
    // KHR_materials_unlit overrides shading model
    if (mat.unlit) {
        ci.shadingModel = tour::ShadingModel::Unlit;
        // Alpha still handled via alphaMode
        switch (mat.alphaMode) {
        case GltfAlphaMode::Opaque:
            ci.alphaMode = tour::AlphaMode::Opaque;
            break;
        case GltfAlphaMode::Mask:
            ci.alphaMode = tour::AlphaMode::Mask;
            break;
        case GltfAlphaMode::Blend:
            ci.alphaMode = tour::AlphaMode::Blend;
            break;
        }
    } else {
        switch (mat.alphaMode) {
        case GltfAlphaMode::Opaque:
            ci.alphaMode = tour::AlphaMode::Opaque;
            ci.shadingModel = tour::ShadingModel::DefaultLit;
            break;
        case GltfAlphaMode::Mask:
            ci.alphaMode = tour::AlphaMode::Mask;
            ci.shadingModel = tour::ShadingModel::Masked;
            break;
        case GltfAlphaMode::Blend:
            ci.alphaMode = tour::AlphaMode::Blend;
            ci.shadingModel = tour::ShadingModel::DefaultLit;
            break;
        }
    }
    ci.alphaCutoff = static_cast<float>(mat.alphaCutoff);
    ci.doubleSided = mat.doubleSided;
    ci.castsShadows = mat.castsShadows;
    ci.receiveContactShadows = mat.receiveContactShadows;
    ci.translucency = mat.translucency;
    ci.clothSheen = mat.clothSheen;
    ci.skinDualLobe = mat.skinDualLobe;
    ci.vegetation = mat.vegetation;
    ci.keepBackfaceNormals = mat.keepBackfaceNormals;
    // Far-LOD shading program (see ShaderLodPolicy): DEFAULT OFF — the
    // derivation only runs when the derive config opts in
    // (DeriveConfig::shaderLods / setDeriveShaderLods). The cheap
    // vertex-lit program has no alpha-texture cutout and no blending, so
    // only opaque materials may downgrade at distance - masked/blend stay
    // fully lit regardless. Tour authors can still program any material
    // either way (farVertexLit).
    ci.allowFarVertexLit = deriveShaderLods_ && (ci.alphaMode == tour::AlphaMode::Opaque);

    slot = cluster.CreateMaterial(ci);
    if (!modelUriBase.empty())
        cluster.RegisterMaterialUri(
            smvk::MakeSubUri(modelUriBase, "mat." + std::to_string(gltfMaterialIndex)), slot);

    return slot;
}

tour::WorldPageLightHandle SourceSceneImporter::getOrCreateLight(int gltfLightIndex,
                                                                 bool staticLight) {
    assert(gltfLightIndex >= 0);
    assert(static_cast<size_t>(gltfLightIndex) < sourceScene_.lights.size());

    auto& slot = lightCache[gltfLightIndex];
    if (!slot.empty()) {
        return slot;
    }

    ::tour::SceneLight dst;
    const smvk::source::Light& src = sourceScene_.lights[size_t(gltfLightIndex)];
    if (src.type == smvk::source::LightType::Unknown)
        return {};
    dst.name = src.name;
    dst.color = src.color;
    dst.intensity = src.intensity;
    dst.range = src.range;
    dst.innerConeAngle = src.innerConeAngle;
    dst.outerConeAngle = src.outerConeAngle;
    dst.flags = (staticLight || src.name.rfind("STATIC_", 0) == 0)
                    ? ::tour::SceneLight::kSceneLightFlag_Static
                    : 0u;
    dst.type = src.type == smvk::source::LightType::Directional
                   ? ::tour::SceneLight::Type::Directional
               : src.type == smvk::source::LightType::Spot
                   ? ::tour::SceneLight::Type::Spot
                   : ::tour::SceneLight::Type::Point; // unknown type: skip the node link

    slot = cluster.CreateLight(std::move(dst));
    if (!slot.valid())
        return {};
    if (!modelUriBase.empty())
        cluster.RegisterLightUri(
            smvk::MakeSubUri(modelUriBase, "light." + std::to_string(gltfLightIndex)), slot);
    return slot;
}

// glTF decoding stops at the owned source representation. The downstream
// mesh optimization/packing path consumes decoded Tourmaline attributes.
static smvk::source::Primitive DecodeGltfPrimitive(const tinygltf::Model& model,
                                                   const tinygltf::Primitive& primitive) {
    smvk::source::Primitive raw{};
    raw.material = primitive.material;
    const auto positionIt = primitive.attributes.find("POSITION");
    if (positionIt == primitive.attributes.end())
        return raw;

    const tinygltf::Accessor& pos = model.accessors[positionIt->second];
    if (pos.minValues.size() >= 3 && pos.maxValues.size() >= 3) {
        raw.aabbMin = glm::vec3(pos.minValues[0], pos.minValues[1], pos.minValues[2]);
        raw.aabbMax = glm::vec3(pos.maxValues[0], pos.maxValues[1], pos.maxValues[2]);
    } else {
        assert(false && "failed to get bb");
    }

    raw.hasUv0 = primitive.attributes.count("TEXCOORD_0") != 0;
    raw.hasUv1 = primitive.attributes.count("TEXCOORD_1") != 0;
    raw.hasTangents = primitive.attributes.count("TANGENT") != 0;
    raw.hasNormals = primitive.attributes.count("NORMAL") != 0;
    raw.hasColors = primitive.attributes.count("COLOR_0") != 0;
    raw.vertices.resize(pos.count);
    for (size_t i = 0; i < pos.count; ++i)
        raw.vertices[i].position = readVec3F(model, pos, i);

    if (raw.hasColors) {
        const auto& a = model.accessors[primitive.attributes.at("COLOR_0")];
        const int components = tinygltf::GetNumComponentsInType(a.type);
        for (size_t i = 0; i < a.count && i < raw.vertices.size(); ++i)
            raw.vertices[i].color = readColorRGBA(model, a, i, components);
    }
    if (raw.hasUv0) {
        const auto& a = model.accessors[primitive.attributes.at("TEXCOORD_0")];
        for (size_t i = 0; i < a.count && i < raw.vertices.size(); ++i)
            raw.vertices[i].uv0 = readVec2F(model, a, i);
    }
    if (raw.hasUv1) {
        const auto& a = model.accessors[primitive.attributes.at("TEXCOORD_1")];
        for (size_t i = 0; i < a.count && i < raw.vertices.size(); ++i)
            raw.vertices[i].uv1 = readVec2F(model, a, i);
    }
    if (raw.hasTangents) {
        const auto& a = model.accessors[primitive.attributes.at("TANGENT")];
        for (size_t i = 0; i < a.count && i < raw.vertices.size(); ++i) {
            const glm::vec4 t = readVec4F(model, a, i);
            // Degenerate/non-finite tangents (the Amazon Bistro ships a few)
            // fall back to a well-defined tangent; a NaN here would poison the
            // packed tangent and the scene validation would fail the import.
            raw.vertices[i].tangent = (std::isfinite(t.x) && std::isfinite(t.y) &&
                                       std::isfinite(t.z) && std::isfinite(t.w))
                                          ? t
                                          : glm::vec4(1.0f, 0.0f, 0.0f, 1.0f);
        }
    }
    if (raw.hasNormals) {
        const auto& a = model.accessors[primitive.attributes.at("NORMAL")];
        for (size_t i = 0; i < a.count && i < raw.vertices.size(); ++i) {
            const glm::vec3 n = readVec3F(model, a, i);
            const float l2 = glm::dot(n, n);
            // Zero-length (or non-finite) normals normalize to NaN; fall back
            // to +Z so degenerate authoring data imports instead of failing.
            raw.vertices[i].normal = (l2 > 1e-20f && std::isfinite(l2))
                                         ? glm::normalize(n)
                                         : glm::vec3(0.0f, 0.0f, 1.0f);
        }
    }
    if (primitive.indices >= 0) {
        const auto& a = model.accessors[primitive.indices];
        raw.indices.reserve(a.count);
        for (size_t i = 0; i < a.count; ++i)
            raw.indices.push_back(readIndex(model, a, i));
    }
    // Preserve the unquantized authoring skin stream in source vertices.
    // Packing happens only when preparing the renderer's mesh upload.
    const auto jt = primitive.attributes.find("JOINTS_0");
    const auto wt = primitive.attributes.find("WEIGHTS_0");
    if (jt != primitive.attributes.end() && wt != primitive.attributes.end() && jt->second >= 0 &&
        wt->second >= 0 && size_t(jt->second) < model.accessors.size() &&
        size_t(wt->second) < model.accessors.size()) {
        const auto& jAcc = model.accessors[size_t(jt->second)];
        const auto& wAcc = model.accessors[size_t(wt->second)];
        if (jAcc.count == raw.vertices.size() && wAcc.count >= jAcc.count) {
            raw.hasSkinWeights = true;
            for (size_t i = 0; i < raw.vertices.size(); ++i) {
                const uint8_t* jp = gltfPtr(model, jAcc, i);
                const uint8_t* wp = gltfPtr(model, wAcc, i);
                if (jp) {
                    for (int k = 0; k < 4; ++k) {
                        uint32_t index = 0;
                        if (jAcc.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE)
                            index = jp[k];
                        else if (jAcc.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT) {
                            uint16_t v = 0;
                            std::memcpy(&v, jp + k * sizeof(v), sizeof(v));
                            index = v;
                        } else if (jAcc.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT) {
                            std::memcpy(&index, jp + k * sizeof(index), sizeof(index));
                        }
                        raw.vertices[i].joints[k] = index;
                    }
                }
                if (wp) {
                    for (int k = 0; k < 4; ++k) {
                        float weight = raw.vertices[i].weights[k];
                        if (wAcc.componentType == TINYGLTF_COMPONENT_TYPE_FLOAT) {
                            std::memcpy(&weight, wp + k * sizeof(float), sizeof(float));
                        } else if (wAcc.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE) {
                            weight = float(wp[k]) / 255.0f;
                        } else if (wAcc.componentType == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT) {
                            uint16_t v = 0;
                            std::memcpy(&v, wp + k * sizeof(v), sizeof(v));
                            weight = float(v) / 65535.0f;
                        }
                        raw.vertices[i].weights[k] = weight;
                    }
                }
            }
        }
    }
    return raw;
}

// Renderer/asset preparation sees no parser-owned types or accessor layout.
static tour::MeshData SourcePrimitiveToMeshData(const smvk::source::Primitive& raw) {
    tour::MeshData data{};
    data.aabbMin = raw.aabbMin;
    data.aabbMax = raw.aabbMax;
    data.indices = raw.indices;
    data.vertices.reserve(raw.vertices.size());
    for (const auto& v : raw.vertices) {
        tour::MeshVertex out{};
        out.pos = v.position;
        out.normal = v.normal;
        out.tangent = v.tangent;
        out.texCoord = v.uv0;
        out.texCoord2 = v.uv1;
        out.color = v.color;
        data.vertices.push_back(out);
    }
    if (!raw.hasNormals)
        smvk::ComputeSmoothNormals(data);
    if (!raw.hasTangents && raw.hasUv0)
        smvk::GenerateTangents(data);
    return data;
}

// Packs a primitive's JOINTS_0/WEIGHTS_0 into the PackedSkinInfluences stream
// (top-4 renormalized RGBA8; joint ids in the glTF JOINTS_0 order = the
// cluster Skeleton joint table). Built in the POSITION-accessor order,
// parallel to the mesh upload's vertices, so OptimizeMeshData can
// keep it in lockstep through the vertex remap. Returns false for an
// unskinned primitive (missing/invalid attributes or empty).
// Source skin weights are authoring floats; GPU packing remains a distinct
// derivation step, preserving the same 4-influence normalization as before.
static bool PackSourceSkinStream(const smvk::source::Primitive& primitive,
                                 std::vector<tour::PackedSkinInfluences>& out) {
    if (!primitive.hasSkinWeights || primitive.vertices.empty())
        return false;
    out.resize(primitive.vertices.size());
    for (size_t i = 0; i < primitive.vertices.size(); ++i) {
        const auto& vertex = primitive.vertices[i];
        glm::vec4 weights = vertex.weights;
        glm::uvec4 joints = vertex.joints;
        float sum = weights.x + weights.y + weights.z + weights.w;
        if (!(sum > 1e-6f)) {
            joints = glm::uvec4(0u);
            weights = glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
            sum = 1.0f;
        }
        out[i].joints = (joints.x & 0xFFu) | ((joints.y & 0xFFu) << 8u) |
                        ((joints.z & 0xFFu) << 16u) | ((joints.w & 0xFFu) << 24u);
        out[i].weights = glm::packUnorm4x8(weights / sum);
    }
    return true;
}

static bool PrimitiveShapeFacts(const smvk::source::Primitive& primitive,
                                glm::vec3* aabbMin,
                                glm::vec3* aabbMax,
                                size_t* indexCount) {
    if (primitive.vertices.empty())
        return false;
    *aabbMin = primitive.aabbMin;
    *aabbMax = primitive.aabbMax;
    *indexCount = primitive.indices.empty() ? primitive.vertices.size() : primitive.indices.size();
    return true;
}

void SourceSceneImporter::prepareMeshes() {
    if (meshesPrepared_)
        return;
    meshesPrepared_ = true;
    meshDerived_.resize(sourceScene_.meshes.size());
    for (size_t i = 0; i < sourceScene_.meshes.size(); ++i)
        meshDerived_[i].resize(sourceScene_.meshes[i].primitives.size());

    // Skinned + large-placed flags resolved by a SINGLE node walk (the old
    // per-mesh traversal inside getOrCreateMesh was O(meshes x nodes) — for a
    // district that is ~7k meshes x ~400k nodes, a billion world-transform
    // multiplies). skinned[mesh][prim] = any node with a valid skin references
    // it; largePlaced[mesh][prim] = any instance's world transform clears the
    // LOD gate (EligibleForSpatialDerivatives).
    std::vector<std::vector<bool>> skinned(sourceScene_.meshes.size());
    std::vector<std::vector<bool>> largePlaced(sourceScene_.meshes.size());
    for (size_t i = 0; i < sourceScene_.meshes.size(); ++i) {
        skinned[i].resize(sourceScene_.meshes[i].primitives.size(), false);
        largePlaced[i].resize(sourceScene_.meshes[i].primitives.size(), false);
    }
    {
        std::vector<glm::mat4> worldOf(sourceScene_.nodes.size(), glm::mat4(1.0f));
        std::vector<uint8_t> visited(sourceScene_.nodes.size(), 0);
        std::vector<uint8_t> child(sourceScene_.nodes.size(), 0);
        for (const auto& n : sourceScene_.nodes)
            for (int c : n.children)
                if (c >= 0 && size_t(c) < child.size())
                    child[size_t(c)] = 1;
        auto walk = [&](auto&& self, int idx, const glm::mat4& parent) -> void {
            if (idx < 0 || size_t(idx) >= sourceScene_.nodes.size() || visited[size_t(idx)])
                return;
            visited[size_t(idx)] = 1;
            const auto& n = sourceScene_.nodes[size_t(idx)];
            worldOf[size_t(idx)] = parent * n.localTransform;
            for (int c : n.children)
                self(self, c, worldOf[size_t(idx)]);
        };
        for (size_t i = 0; i < sourceScene_.nodes.size(); ++i)
            if (!child[i])
                walk(walk, int(i), glm::mat4(1.0f));
        // Orphan/cyclic malformed inputs, handled conservatively (same as
        // the old per-mesh traversal).
        for (size_t i = 0; i < sourceScene_.nodes.size(); ++i)
            if (!visited[i])
                walk(walk, int(i), glm::mat4(1.0f));

        for (size_t ni = 0; ni < sourceScene_.nodes.size(); ++ni) {
            const smvk::source::Node& n = sourceScene_.nodes[ni];
            if (n.mesh < 0 || (size_t)n.mesh >= sourceScene_.meshes.size())
                continue;
            const bool hasSkin = n.skin >= 0 && (size_t)n.skin < sourceScene_.skins.size();
            const smvk::source::Mesh& mesh = sourceScene_.meshes[(size_t)n.mesh];
            for (int pi = 0; pi < (int)mesh.primitives.size(); ++pi) {
                if (hasSkin)
                    skinned[(size_t)n.mesh][(size_t)pi] = true;
                glm::vec3 mn, mx;
                size_t idxCount = 0;
                if (!PrimitiveShapeFacts(mesh.primitives[(size_t)pi], &mn, &mx, &idxCount))
                    continue;
                if (smvk::EligibleForSpatialDerivatives(mn, mx, idxCount, worldOf[ni], hasSkin))
                    largePlaced[(size_t)n.mesh][(size_t)pi] = true;
            }
        }
    }

    // Flatten the unique (mesh, primitive) work list, then derive each in
    // PARALLEL (one task per mesh — the meshopt/meshlet/LOD passes are pure
    // over `model` + the configs and write only their own DerivedMesh).
    struct Work {
        int mesh;
        int prim;
        bool skinned;
        bool largePlaced;
    };
    std::vector<Work> work;
    work.reserve(sourceScene_.meshes.size());
    for (size_t m = 0; m < sourceScene_.meshes.size(); ++m)
        for (size_t p = 0; p < sourceScene_.meshes[m].primitives.size(); ++p)
            work.push_back(Work{int(m), int(p), skinned[m][p], largePlaced[m][p]});
    if (work.empty())
        return;

    if (work.size() > 1 && std::thread::hardware_concurrency() > 1) {
        try {
            // Default pool: hardware_concurrency workers, capped at
            // kNumPoolShards-1 (15). The meshopt passes are CPU-bound and
            // scale near-linearly, so this is the ~15x win for free.
            smvk::ThreadPool pool;
            std::vector<std::future<DerivedMesh>> futures;
            futures.reserve(work.size());
            for (const Work& w : work)
                futures.push_back(pool.enqueue(
                    [this, w] { return deriveMesh(w.mesh, w.prim, w.skinned, w.largePlaced); }));
            for (size_t i = 0; i < work.size(); ++i)
                meshDerived_[(size_t)work[i].mesh][(size_t)work[i].prim] = futures[i].get();
            return;
        } catch (const std::exception& e) {
            // All pool shards leased elsewhere (>= 15 live workers): degrade
            // to sequential derivation — the honest fallback, never a deadlock
            // (mirrors PakCrc32Parallel's serial CRC fallback).
            (void)e;
        }
    }
    for (const Work& w : work)
        meshDerived_[(size_t)w.mesh][(size_t)w.prim] =
            deriveMesh(w.mesh, w.prim, w.skinned, w.largePlaced);
}

SourceSceneImporter::DerivedMesh SourceSceneImporter::deriveMesh(int gltfMeshIndex,
                                                                 int primitiveIndex,
                                                                 bool skinned,
                                                                 bool largePlaced) const {
    DerivedMesh out;
    const smvk::source::Primitive& primitive =
        sourceScene_.meshes[(size_t)gltfMeshIndex].primitives[(size_t)primitiveIndex];

    out.data = SourcePrimitiveToMeshData(primitive);

    // Attach the skin stream BEFORE the meshopt pass so the weld +
    // vertex-fetch remaps carry it in lockstep with `out.data.vertices`
    // (OptimizeMeshData remaps `skin` alongside). A stream
    // attached after optimization would be in ACCESSOR order while the
    // vertices are reordered - bind-pose masks it (all joints = bind) but
    // animation scatters the weights into spikes.
    if (skinned)
        PackSourceSkinStream(primitive, out.data.skin);

    // Cook-time meshoptimizer pass (off by default; the cooker enables it
    // via setMeshOptConfig). Overdraw optimization is gated off for
    // non-opaque primitives — it can hurt cutout rendering.
    out.lod.groupId = static_cast<uint32_t>(gltfMeshIndex);
    if (meshOptConfig.enabled && !out.data.vertices.empty() && !out.data.indices.empty()) {
        bool opaque = true;
        if (primitive.material >= 0 && primitive.material < (int)sourceScene_.materials.size()) {
            const smvk::source::AlphaMode am =
                sourceScene_.materials[size_t(primitive.material)].alphaMode;
            opaque = (am == smvk::source::AlphaMode::Opaque);
        }
        smvk::MeshOptConfig cfg = meshOptConfig;
        if (!opaque)
            cfg.overdraw = false;
        smvk::MeshOptStats optStats;
        const size_t inVerts = out.data.vertices.size();
        if (OptimizeMeshData(
                out.data, cfg, static_cast<uint32_t>(gltfMeshIndex), &optStats, &out.lod)) {
#ifndef NDEBUG
            std::cout << "MeshOpt mesh." << gltfMeshIndex << "/prim." << primitiveIndex
                      << ": verts " << inVerts << "->" << out.data.vertices.size() << " tris "
                      << optStats.triangles << " ACMR " << optStats.acmrBefore << "->"
                      << optStats.acmrAfter << " overdraw " << optStats.overdrawBefore << "->"
                      << optStats.overdrawAfter << std::endl;
#endif
        }
    } else {
        out.lod.triCount = static_cast<uint32_t>(out.data.indices.size() / 3);
    }

    // Keep the entire surface for ordinary draws, meshlets and RT. Canopy
    // placement can draw a prefix of this same range as snow coverage drops.
    const size_t material = size_t(primitive.material);
    out.canopy = !skinned && primitive.hasColors && primitive.hasUv0 &&
                 material < sourceScene_.materials.size() &&
                 sourceScene_.materials[material].vegetation &&
                 sourceScene_.materials[material].alphaMode != GltfAlphaMode::Blend;
    if (out.canopy)
        tour::canopy::Partition(out.data);

    // The LOD chain and ordinary meshlets use the same triangle floor.
    // A fitted canopy card, however, can repeat thousands of times in
    // one counted placement batch. Even a two-triangle prototype needs
    // its complete cluster for the card mesh shader.
    const size_t triCount = out.data.indices.size() / 3;
    const bool gpuDriven = smvk::EligibleForGpuDrivenMesh(triCount);

    // Meshlet cook path (opt-in): builds from the optimized upload so the
    // meshlet windows match the vertex-cache-friendly triangle order.
    if (meshletConfig.enabled && (gpuDriven || out.canopy) && !out.data.vertices.empty() &&
        !out.data.indices.empty()) {
        std::string merr;
        smvk::MeshletStats meshletStats;
        if (BuildMeshletsForUpload(out.data, meshletConfig, &out.cooked, &meshletStats, &merr)) {
            out.haveMeshlets = true;
#ifndef NDEBUG
            std::cout << "Meshlets mesh." << gltfMeshIndex << "/prim." << primitiveIndex
                      << ": count " << meshletStats.meshletCount << " tris "
                      << meshletStats.totalTriangles << " maxVerts " << meshletStats.maxVertsUsed
                      << " maxTris " << meshletStats.maxTrisUsed << std::endl;
#endif
        } else if (!merr.empty() && merr != "meshlets disabled") {
#ifndef NDEBUG
            std::cout << "Meshlets mesh." << gltfMeshIndex << "/prim." << primitiveIndex
                      << " skipped: " << merr << std::endl;
#endif
        }
    }

    // Cooked LOD chain (opt-in via MeshOptConfig::generateLods): simplify
    // LOD0 into sibling uploads. Local errors are recorded here; world
    // scaling by node scale happens in FinalizeLodWorldErrors once globals
    // are final (shared meshes use the max instanced scale).
    // SKINNED meshes keep a SINGLE-LEVEL chain: meshopt simplification
    // cannot carry the per-vertex skin stream (the packed influences
    // parallel the UNSIMPLIFIED vertex order - a sibling's remapped
    // vertices have no stream), so the runtime's strict admission
    // (EnsureSkinnedGpuData + the draw-side selected-LOD gate) honestly
    // drops every stream-less sibling to bind pose - an animated mesh
    // silently freezing at LOD-switch distance. Skipping the siblings
    // here keeps every draw on the streamed base mesh, which is also
    // the GPU-driven raster eligibility shape (single-level chains).
    if (meshOptConfig.generateLods && out.data.skin.empty() && !out.data.vertices.empty() &&
        largePlaced && gpuDriven) {
        // Alpha cutout (MASK) and blended foliage sample coverage from the
        // base-color alpha via the UVs: positions-only simplify collapses
        // quad borders and stretches UVs, flashing background through the
        // leaves on every LOD switch. Use the coverage-preserving path.
        bool preserveCoverage = false;
        if (primitive.material >= 0 && primitive.material < (int)sourceScene_.materials.size()) {
            const smvk::source::AlphaMode am =
                sourceScene_.materials[size_t(primitive.material)].alphaMode;
            preserveCoverage = (am != smvk::source::AlphaMode::Opaque);
        }
        if (smvk::BuildLodChainForUpload(out.data, meshOptConfig, out.lodChain, preserveCoverage)) {
            if (out.canopy)
                for (auto& sibling : out.lodChain)
                    tour::canopy::Partition(sibling.upload);
#ifndef NDEBUG
            for (size_t li = 0; li < out.lodChain.size(); ++li) {
                std::cout << "LOD mesh." << gltfMeshIndex << "/prim." << primitiveIndex << "/lod"
                          << (li + 1) << ": tris " << out.lodChain[li].triCount << " localErr "
                          << out.lodChain[li].localError << std::endl;
            }
#endif
        }
    }

    // Shadow proxy LOD: append a 12-tri AABB box as the coarsest level for
    // EVERY GPU-driven static mesh — NOT gated on largePlaced. Chain-less
    // meshes (gpuDriven but not largePlaced) otherwise pin at LOD 0 in the far
    // cascades, which is exactly the 55% of casters the texel selector could
    // not simplify. The box carries the exact AABB, so the silhouette stays
    // conservative. Error: 4x the coarsest meshopt level when a chain exists,
    // else the bounding-sphere radius (half the AABB diagonal — the box's
    // maximum deviation from the mesh).
    if (meshOptConfig.boxProxyLod && out.data.skin.empty() && !out.data.vertices.empty() &&
        gpuDriven) {
        smvk::CookedLod proxy;
        const glm::vec3 mn = out.data.aabbMin;
        const glm::vec3 mx = out.data.aabbMax;
        const glm::vec3 c[8] = {
            {mn.x, mn.y, mn.z},
            {mx.x, mn.y, mn.z},
            {mx.x, mx.y, mn.z},
            {mn.x, mx.y, mn.z},
            {mn.x, mn.y, mx.z},
            {mx.x, mn.y, mx.z},
            {mx.x, mx.y, mx.z},
            {mn.x, mx.y, mx.z},
        };
        static const uint32_t kBoxIndices[36] = {
            0, 2, 1, 0, 3, 2, // -Z
            4, 5, 6, 4, 6, 7, // +Z
            0, 1, 5, 0, 5, 4, // -Y
            3, 7, 6, 3, 6, 2, // +Y
            0, 4, 7, 0, 7, 3, // -X
            1, 2, 6, 1, 6, 5, // +X
        };
        const glm::vec3 center = (mn + mx) * 0.5f;
        proxy.upload.vertices.resize(8);
        for (uint32_t i = 0; i < 8u; ++i) {
            tour::MeshVertex v{};
            v.pos = c[i];
            v.color = glm::vec4(1.0f);
            v.texCoord = glm::vec2(0.0f);
            v.texCoord2 = glm::vec2(0.0f);
            v.normal = glm::normalize(c[i] - center);
            v.tangent = glm::vec4(1.0f, 0.0f, 0.0f, 1.0f);
            v.chartId = 0xFFFFFFFFu;
            proxy.upload.vertices[i] = v;
        }
        proxy.upload.indices.assign(kBoxIndices, kBoxIndices + 36);
        proxy.upload.aabbMin = mn;
        proxy.upload.aabbMax = mx;
        // Single surface: the whole box (12 tris). The box is a shadow-only
        // proxy, so it shares the base mesh's material and needs no lightmap
        // chart.
        proxy.upload.surfaces.push_back(tour::Surface{0u, 36u, 0 /* baseVertex */});
        proxy.localError = out.lodChain.empty() ? 0.5f * glm::length(mx - mn)
                                                : out.lodChain.back().localError * 4.0f;
        proxy.relativeError = 1.0f; // maximally simplified
        proxy.triCount = 12u;
        proxy.shadowOnly = true;
        out.lodChain.push_back(std::move(proxy));
    }

    return out;
}

void SourceSceneImporter::uploadPreparedMeshes() {
    if (meshesUploaded_)
        return;
    meshesUploaded_ = true;
    prepareMeshes();

    // Flat, deterministic (mesh, prim, sibling) order for ONE batch upload.
    // Each slot carries its registration payload (URI/LOD/meshlets); the
    // derived uploads are MOVED into `uploads` — the cluster retains its own
    // copy (retainedUploads_), so the derived payload is released below like
    // the old per-mesh path. Sibling meshlets derive BEFORE the move (they
    // read the sibling upload).
    struct Slot {
        int mesh = -1;
        int prim = -1;
        int sibling = -1; // -1 = base
        std::string uri;
        smvk::LodInfo lod{};
        smvk::CookedMeshlets meshlets; // sibling meshlets (base reads derived.cooked)
        bool haveMeshlets = false;
    };
    std::vector<Slot> slots;
    std::vector<tour::MeshData> uploads;
    for (size_t m = 0; m < meshDerived_.size(); ++m) {
        auto& prims = meshDerived_[m];
        for (size_t p = 0; p < prims.size(); ++p) {
            DerivedMesh& d = prims[p];
            std::string baseUri;
            // The mesh URI fragment keys on the SOURCE mesh's stableKey
            // ("mesh.<gltf mesh index>"), NOT the part-local array index `m`.
            // Partitioned families (P1) renumber meshes per part, so the
            // array index diverges from the glTF index across parts — a
            // "mesh.<partLocal>" fragment is ambiguous (part 0 and part 1
            // both mint "mesh.0/prim.0") and can never be joined back to the
            // authored (mesh, prim) identity (the baked placement resolver
            // keys on it). The stableKey survives the partition verbatim, so
            // it is the stable global identity.
            const std::string meshFrag = sourceScene_.meshes[m].stableKey.empty()
                                             ? ("mesh." + std::to_string(m))
                                             : sourceScene_.meshes[m].stableKey;
            if (!modelUriBase.empty())
                baseUri =
                    smvk::MakeSubUri(modelUriBase, meshFrag + "/prim." + std::to_string(p)).Str();
            slots.push_back(Slot{int(m), int(p), -1, baseUri, d.lod, {}, d.haveMeshlets});
            Slot& baseSlot = slots.back();
            baseSlot.lod.candidateCount = uint32_t(1 + d.lodChain.size());
            baseSlot.lod.lodIndex = 0;
            baseSlot.lod.simplifyError = 0.0f;
            uploads.push_back(std::move(d.data));
            for (size_t li = 0; li < d.lodChain.size(); ++li) {
                smvk::CookedLod& kept = d.lodChain[li];
                Slot sib;
                sib.mesh = int(m);
                sib.prim = int(p);
                sib.sibling = int(li);
                if (!baseUri.empty())
                    sib.uri =
                        smvk::LodSiblingUri(smvk::StringViewT(baseUri), uint32_t(li + 1)).Str();
                sib.lod.groupId = d.lod.groupId;
                sib.lod.lodIndex = uint32_t(li + 1);
                sib.lod.candidateCount = baseSlot.lod.candidateCount;
                sib.lod.simplifyError = kept.localError;
                sib.lod.screenThreshold = -1.0f;
                sib.lod.triCount = kept.triCount;
                sib.lod.acmr = 0.0f;
                sib.lod.shadowOnly = kept.shadowOnly;
                if (meshletConfig.enabled &&
                    smvk::EligibleForGpuDrivenMesh(kept.upload.indices.size() / 3) &&
                    !kept.upload.vertices.empty() && !kept.upload.indices.empty()) {
                    smvk::MeshletStats st;
                    std::string merr;
                    if (smvk::BuildMeshletsForUpload(
                            kept.upload, meshletConfig, &sib.meshlets, &st, &merr) &&
                        !sib.meshlets.empty())
                        sib.haveMeshlets = true;
                }
                slots.push_back(std::move(sib));
                uploads.push_back(std::move(kept.upload));
            }
        }
    }

    if (uploads.empty())
        return;

    // ONE batch upload (the GPU bulk-copy path, or the offline per-mesh loop).
    std::vector<tour::WorldPageStaticMeshHandle> handles = cluster.UploadMeshes(uploads);
    if (handles.size() != uploads.size()) {
        // All-or-nothing batch failure (GPU mode rejects the whole batch).
        meshOverflow_ = true;
        meshOverflowCount_ += uploads.size();
        return;
    }

    // Distribute handles + register URIs/LODs/meshlets. Base handles land in
    // meshCache; siblings register by URI (the old per-mesh path did both
    // inline). Offline mode reports a per-mesh overflow as an empty handle.
    for (size_t i = 0; i < slots.size(); ++i) {
        const Slot& s = slots[i];
        const tour::WorldPageStaticMeshHandle h = handles[i];
        if (h.empty()) {
            meshOverflow_ = true;
            ++meshOverflowCount_;
            continue;
        }
        if (s.sibling < 0) {
            meshCache[size_t(s.mesh)][size_t(s.prim)] = h;
            if (!s.uri.empty()) {
                cluster.RegisterMeshUri(smvk::StringViewT(s.uri), h);
                cluster.RegisterMeshLod(smvk::StringViewT(s.uri), s.lod);
                if (s.haveMeshlets) {
                    const smvk::CookedMeshlets& cooked =
                        meshDerived_[size_t(s.mesh)][size_t(s.prim)].cooked;
                    cluster.RegisterMeshMeshlets(smvk::StringViewT(s.uri), cooked);
                    if (tour::StaticMesh* mm = cluster.staticMeshes.get(h))
                        mm->meshlets = cooked;
                }
            }
        } else if (!s.uri.empty()) {
            cluster.RegisterMeshUri(smvk::StringViewT(s.uri), h);
            cluster.RegisterMeshLod(smvk::StringViewT(s.uri), s.lod);
            if (s.haveMeshlets) {
                cluster.RegisterMeshMeshlets(smvk::StringViewT(s.uri), s.meshlets);
                if (tour::StaticMesh* mm = cluster.staticMeshes.get(h))
                    mm->meshlets = s.meshlets;
            }
        }
        if (meshDerived_[size_t(s.mesh)][size_t(s.prim)].canopy && !s.lod.shadowOnly)
            cluster.RegisterCanopyRanges(h, uploads[i]);
    }

    // Release the derived payloads (the cluster's retained uploads own the
    // copies) — the old per-mesh path released each after its upload.
    for (auto& prims : meshDerived_)
        for (auto& d : prims) {
            d.data = tour::MeshData{};
            d.cooked = smvk::CookedMeshlets{};
            d.lodChain.clear();
            d.lodChain.shrink_to_fit();
        }
}

tour::WorldPageStaticMeshHandle SourceSceneImporter::getOrCreateMesh(int gltfMeshIndex,
                                                                     int primitiveIndex) {
    assert(gltfMeshIndex >= 0);
    assert(static_cast<size_t>(gltfMeshIndex) < sourceScene_.meshes.size());
    assert(primitiveIndex >= 0);
    assert(static_cast<size_t>(primitiveIndex) <
           sourceScene_.meshes[gltfMeshIndex].primitives.size());

    // Phase A2 (uploadPreparedMeshes) batch-uploads EVERY prepared mesh +
    // sibling in ONE WorldPage::UploadMeshes call, then registers them. This is
    // a pure cache lookup: the batch runs once on the first reference.
    uploadPreparedMeshes();
    return meshCache[gltfMeshIndex][primitiveIndex];
}

void SourceSceneImporter::applyPreTransform(::tour::TransformHierarchy& scene, int rootNode) {
    // Identity fast path (exact float compare is fine for a default matrix).
    static const glm::mat4 kIdentity{1.0f};
    if (preTransform_ == kIdentity)
        return;
    if (rootNode < 0 || (size_t)rootNode >= scene.localTransform.size())
        return;
    scene.localTransform[(size_t)rootNode] = preTransform_ * scene.localTransform[(size_t)rootNode];
}
// Decode authored hierarchy and import policy once into Tourmaline-owned
// source nodes. The glTF parser remains responsible for source-format extras;
// scene traversal consumes these normalized nodes rather than tinygltf::Node.
bool DecodeGltfSourceScene(const tinygltf::Model& model,
                           smvk::source::Scene& scene,
                           std::string* error) {
    scene = smvk::source::Scene{};
    scene.nodes.resize(model.nodes.size());
    scene.meshes.resize(model.meshes.size());
    for (size_t mi = 0; mi < model.meshes.size(); ++mi) {
        scene.meshes[mi].name = model.meshes[mi].name;
        scene.meshes[mi].stableKey = "mesh." + std::to_string(mi);
        auto& outMesh = scene.meshes[mi];
        outMesh.primitives.reserve(model.meshes[mi].primitives.size());
        for (const auto& primitive : model.meshes[mi].primitives)
            outMesh.primitives.push_back(DecodeGltfPrimitive(model, primitive));
    }
    for (size_t i = 0; i < model.nodes.size(); ++i) {
        const tinygltf::Node& in = model.nodes[i];
        auto& out = scene.nodes[i];
        out.name = in.name;
        out.stableKey = "node." + std::to_string(i);
        out.localTransform = GetNodeLocalTransform(in);
        out.mesh = in.mesh;
        out.skin = in.skin;
        out.light = GltfNodeLightIndex(in);
        out.staticRoot =
            GltfExtrasStatic(in.extras) || (!in.name.empty() && in.name.rfind("STATIC_", 0) == 0);
        out.noLightmap =
            GltfExtrasNoLightmap(in.extras) || (!in.name.empty() && in.name.rfind("NOLM_", 0) == 0);
        out.ditherCloseup = GltfExtrasDitherCloseup(in.extras) ||
                            (!in.name.empty() && in.name.rfind("DITHER_", 0) == 0);
        out.staticLight = GltfExtrasStaticLight(in.extras);
        out.children.reserve(in.children.size());
        for (int child : in.children) {
            if (child < 0 || size_t(child) >= scene.nodes.size())
                continue;
            out.children.push_back(uint32_t(child));
        }
    }
    for (size_t i = 0; i < scene.nodes.size(); ++i) {
        for (uint32_t child : scene.nodes[i].children)
            scene.nodes[child].parent = uint32_t(i);
    }
    for (size_t i = 0; i < scene.nodes.size(); ++i)
        if (scene.nodes[i].parent == smvk::source::InvalidIndex)
            scene.roots.push_back(uint32_t(i));
    scene.materials.reserve(model.materials.size());
    for (size_t mi = 0; mi < model.materials.size(); ++mi)
        scene.materials.push_back(ExtractMaterial(model, int(mi)));
    scene.skins.reserve(model.skins.size());
    for (const auto& in : model.skins) {
        smvk::source::Skin out{};
        out.name = in.name;
        out.skeleton = in.skeleton;
        out.joints.reserve(in.joints.size());
        for (int joint : in.joints)
            out.joints.push_back(joint < 0 ? smvk::source::InvalidIndex : uint32_t(joint));
        out.inverseBind.resize(in.joints.size(), glm::mat4(1.0f));
        if (in.inverseBindMatrices >= 0 &&
            size_t(in.inverseBindMatrices) < model.accessors.size()) {
            const tinygltf::Accessor& accessor = model.accessors[size_t(in.inverseBindMatrices)];
            for (size_t i = 0; i < out.inverseBind.size() && i < accessor.count; ++i) {
                const uint8_t* raw = gltfPtr(model, accessor, i);
                if (!raw)
                    break;
                const float* p = reinterpret_cast<const float*>(raw);
                for (int c = 0; c < 4; ++c)
                    for (int row = 0; row < 4; ++row)
                        out.inverseBind[i][c][row] = p[c * 4 + row];
            }
        }
        scene.skins.push_back(std::move(out));
    }
    scene.images.reserve(model.images.size());
    for (const auto& image : model.images)
        scene.images.push_back(smvk::source::Image{image.uri});
    scene.textures.reserve(model.textures.size());
    for (const auto& tex : model.textures)
        scene.textures.push_back(smvk::source::Texture{tex.source, tex.sampler});
    scene.samplers.reserve(model.samplers.size());
    for (const auto& sampler : model.samplers)
        scene.samplers.push_back(smvk::source::Sampler{
            sampler.magFilter, sampler.minFilter, sampler.wrapS, sampler.wrapT});
    // Decode source animation sampler payloads into owned time/value tracks.
    // Tourmaline's .anim conversion no longer needs glTF accessor layout.
    auto animRead =
        [&](const tinygltf::Accessor& acc, size_t index, double* values, size_t count) -> bool {
        if (index >= acc.count || acc.bufferView < 0 ||
            size_t(acc.bufferView) >= model.bufferViews.size())
            return false;
        const uint8_t* p = gltfPtr(model, acc, index);
        if (!p)
            return false;
        for (size_t c = 0; c < count; ++c) {
            if (acc.componentType == TINYGLTF_COMPONENT_TYPE_FLOAT) {
                float v = 0.0f;
                std::memcpy(&v, p + c * sizeof(float), sizeof(float));
                values[c] = v;
            } else if (acc.componentType == TINYGLTF_COMPONENT_TYPE_DOUBLE) {
                double v = 0.0;
                std::memcpy(&v, p + c * sizeof(double), sizeof(double));
                values[c] = v;
            } else {
                return false;
            }
        }
        return true;
    };
    scene.animations.reserve(model.animations.size());
    for (const auto& animation : model.animations) {
        smvk::source::Animation out{};
        out.name = animation.name;
        for (const auto& channel : animation.channels) {
            if (channel.sampler < 0 || size_t(channel.sampler) >= animation.samplers.size() ||
                channel.target_node < 0 || size_t(channel.target_node) >= model.nodes.size())
                continue;
            const auto& sampler = animation.samplers[size_t(channel.sampler)];
            if (sampler.input < 0 || sampler.output < 0 ||
                size_t(sampler.input) >= model.accessors.size() ||
                size_t(sampler.output) >= model.accessors.size())
                continue;
            const auto& times = model.accessors[size_t(sampler.input)];
            const auto& values = model.accessors[size_t(sampler.output)];
            smvk::source::AnimationTrack track{};
            track.node = uint32_t(channel.target_node);
            track.channel =
                channel.target_path == "rotation"  ? smvk::source::AnimationChannel::Rotation
                : channel.target_path == "scale"   ? smvk::source::AnimationChannel::Scale
                : channel.target_path == "weights" ? smvk::source::AnimationChannel::Weights
                                                   : smvk::source::AnimationChannel::Translation;
            track.interpolation =
                sampler.interpolation == "STEP"          ? smvk::source::Interpolation::Step
                : sampler.interpolation == "CUBICSPLINE" ? smvk::source::Interpolation::CubicSpline
                                                         : smvk::source::Interpolation::Linear;
            if (track.channel == smvk::source::AnimationChannel::Weights) {
                const int meshIndex = model.nodes[size_t(channel.target_node)].mesh;
                if (meshIndex < 0 || size_t(meshIndex) >= model.meshes.size())
                    continue;
                const auto& mesh = model.meshes[size_t(meshIndex)];
                if (mesh.primitives.empty())
                    continue;
                const size_t targets = mesh.primitives.front().targets.size();
                const bool cubic = track.interpolation == smvk::source::Interpolation::CubicSpline;
                const size_t groups = cubic ? 3u : 1u;
                if (!targets || targets >= uint64_t(UINT32_MAX) || !times.count ||
                    times.type != TINYGLTF_TYPE_SCALAR || values.type != TINYGLTF_TYPE_SCALAR ||
                    values.count % groups || values.count / groups % targets ||
                    values.count / groups / targets != times.count)
                    continue;
                bool consistent = true;
                for (const auto& primitive : mesh.primitives)
                    if (primitive.targets.size() != targets)
                        consistent = false;
                if (!consistent)
                    continue;
                std::vector<smvk::source::AnimationTrack> decoded;
                decoded.reserve(targets);
                for (size_t target = 0; target < targets; ++target) {
                    auto scalar = track;
                    scalar.morphTarget = uint32_t(target);
                    if (mesh.extras.IsObject() && mesh.extras.Has("targetNames")) {
                        const auto& names = mesh.extras.Get("targetNames");
                        if (names.IsArray() && target < names.ArrayLen() &&
                            names.Get(int(target)).IsString())
                            scalar.morphName = names.Get(int(target)).Get<std::string>();
                    }
                    scalar.keys.reserve(times.count);
                    for (size_t k = 0; k < times.count; ++k) {
                        double time = 0, weight = 0, in = 0, outTangent = 0;
                        const size_t base = k * groups * targets + target;
                        if (!animRead(times, k, &time, 1) ||
                            !animRead(values, base + (cubic ? targets : 0), &weight, 1) ||
                            (cubic && (!animRead(values, base, &in, 1) ||
                                       !animRead(values, base + 2 * targets, &outTangent, 1))) ||
                            !std::isfinite(time) || time < 0 ||
                            (!scalar.keys.empty() && time <= scalar.keys.back().time) ||
                            !std::isfinite(float(weight)) || !std::isfinite(float(in)) ||
                            !std::isfinite(float(outTangent))) {
                            consistent = false;
                            break;
                        }
                        smvk::source::AnimationKey key{};
                        key.time = time;
                        key.value = glm::vec4(float(weight), float(in), float(outTangent), 0);
                        scalar.keys.push_back(key);
                    }
                    if (!consistent)
                        break;
                    decoded.push_back(std::move(scalar));
                }
                if (consistent)
                    for (auto& scalar : decoded)
                        out.tracks.push_back(std::move(scalar));
                continue;
            }
            const size_t count = std::min(times.count, values.count);
            const size_t components =
                track.channel == smvk::source::AnimationChannel::Rotation ? 4u : 3u;
            track.keys.reserve(count);
            for (size_t k = 0; k < count; ++k) {
                double t = 0.0;
                double v[4] = {};
                if (!animRead(times, k, &t, 1) || !animRead(values, k, v, components))
                    break;
                smvk::source::AnimationKey key{};
                key.time = t;
                key.value = glm::vec4(
                    float(v[0]), float(v[1]), float(v[2]), components == 4 ? float(v[3]) : 1.0f);
                track.keys.push_back(key);
            }
            out.tracks.push_back(std::move(track));
        }
        scene.animations.push_back(std::move(out));
    }
    scene.lights.reserve(model.lights.size());
    for (const auto& light : model.lights) {
        smvk::source::Light out{};
        out.name = light.name;
        if (light.color.size() >= 3)
            out.color =
                glm::vec3(float(light.color[0]), float(light.color[1]), float(light.color[2]));
        out.intensity = float(light.intensity);
        out.range = float(light.range);
        if (light.type == "directional")
            out.type = smvk::source::LightType::Directional;
        else if (light.type == "point")
            out.type = smvk::source::LightType::Point;
        else if (light.type == "spot") {
            out.type = smvk::source::LightType::Spot;
            out.innerConeAngle = float(light.spot.innerConeAngle);
            out.outerConeAngle = float(light.spot.outerConeAngle);
        }
        scene.lights.push_back(out);
    }

    // The default glTF scene determines the roots that become placed
    // instances. Keep all authored nodes in the source table for animation
    // identity and validation, including unused nodes.
    if (model.defaultScene >= 0 && size_t(model.defaultScene) < model.scenes.size()) {
        for (int i : model.scenes[size_t(model.defaultScene)].nodes)
            if (i >= 0 && size_t(i) < scene.nodes.size())
                scene.activeRoots.push_back(uint32_t(i));
    } else if (!model.scenes.empty()) {
        for (int i : model.scenes.front().nodes)
            if (i >= 0 && size_t(i) < scene.nodes.size())
                scene.activeRoots.push_back(uint32_t(i));
    } else {
        scene.activeRoots = scene.roots;
    }
    for (const auto& buffer : model.buffers)
        if (!buffer.uri.empty() && buffer.uri.rfind("data:", 0) != 0)
            scene.dependencies.push_back({buffer.uri});
    for (const auto& image : scene.images)
        if (!image.uri.empty() && image.uri.rfind("data:", 0) != 0)
            scene.dependencies.push_back({image.uri});
    std::string failure;
    if (!smvk::source::Validate(scene, failure)) {
        if (error)
            *error = "invalid decoded source scene: " + failure;
        return false;
    }
    return true;
}

void SourceSceneImporter::importNodeRecursive(int gltfNodeIndex,
                                              int parentSceneNode,
                                              int level,
                                              bool topOfImport) {
    const smvk::source::Node& sourceNode = sourceScene_.nodes[size_t(gltfNodeIndex)];

    // glTF node index -> cluster id map (the asset derivation retargets
    // animations/material bindings onto the deterministic cluster ids).
    if (gltfNodeMap_.size() < sourceScene_.nodes.size())
        gltfNodeMap_.resize(sourceScene_.nodes.size(), -1);

    // Always create a "group" node that owns name + transform and preserves hierarchy.
    const int groupNode = addNode(cluster.m_hierarchy, parentSceneNode, level);
    gltfNodeMap_[size_t(gltfNodeIndex)] = groupNode;

    ::tour::setNodeName(cluster.m_hierarchy,
                        groupNode,
                        sourceNode.name.empty() ? "Node" : sourceNode.name,
                        /*dedupe=*/false);

    // RAW local (as authored). The TOP node of each imported chain
    // (importUnder) additionally carries the coordFix basis on the
    // left (C * M_top): the whole chain lands exactly where the old
    // per-node conjugation put it, while every descendant's transform
    // stays the honest glTF TRS (identity nodes stay identity —
    // the local gizmo + the inspector read true).
    cluster.m_hierarchy.localTransform[groupNode] =
        (topOfImport ? CoordFixBasis(coordFix_) : glm::mat4(1.0f)) * sourceNode.localTransform;
    cluster.m_hierarchy.globalTransform[groupNode] = glm::mat4(1.0f); // resolved later

    // Static-subtree opt-in: authoring extras or STATIC_ name prefix.
    // Flag is stamped directly; the staticNode cache is rebuilt once at the
    // end of the import flow (see GltfToClusterFromVfs / GltfToCluster).
    {
        const bool wantStatic = sourceNode.staticRoot;
        if (wantStatic && (size_t)groupNode < cluster.m_hierarchy.staticRoot.size())
            cluster.m_hierarchy.staticRoot[(size_t)groupNode] = 1;
    }

    // Lightmap opt-out: authoring extras or NOLM_ name prefix. Stored on
    // the group node; ::tour::IsNoLightmapNode() resolves subtree membership.
    {
        const bool wantNoLm = sourceNode.noLightmap;
        if (wantNoLm) {
            if (cluster.m_hierarchy.noLightmap.size() != cluster.m_hierarchy.hierarchy.size())
                cluster.m_hierarchy.noLightmap.resize(cluster.m_hierarchy.hierarchy.size(), 0);
            if ((size_t)groupNode < cluster.m_hierarchy.noLightmap.size())
                cluster.m_hierarchy.noLightmap[(size_t)groupNode] = 1;
        }
    }

    // Dither on camera closeup: authoring extras or DITHER_ name prefix.
    // Stored on the group node; ::tour::IsDitherCloseupNode() resolves subtree
    // membership. Cooked into the pak scene blob (v6 section).
    {
        const bool wantDither = sourceNode.ditherCloseup;
        if (wantDither) {
            if (cluster.m_hierarchy.ditherCloseup.size() != cluster.m_hierarchy.hierarchy.size())
                cluster.m_hierarchy.ditherCloseup.resize(cluster.m_hierarchy.hierarchy.size(), 0);
            if ((size_t)groupNode < cluster.m_hierarchy.ditherCloseup.size())
                cluster.m_hierarchy.ditherCloseup[(size_t)groupNode] = 1;
        }
    }

    // KHR_lights_punctual: node.light indexes the top-level lights array
    // (tinygltf 2.8.x keeps it only in the node's raw extension object -
    // GltfNodeLightIndex reads it back). Definitions
    // are deduplicated into the WorldPage light pool under "light.<gltf
    // index>" URIs (same registry as meshes); the group node stores the
    // pool index in lightForNode, and world position/direction resolve
    // from globalTransform at cook/runtime so parents + coordFix apply
    // exactly like meshes. Node extras "smvk.staticLight" (or a STATIC_
    // light name) flags the light as a bake source - first instance
    // wins when the definition is shared.
    const int gltfNodeLight = sourceNode.light;
    if (gltfNodeLight >= 0 && gltfNodeLight < (int)sourceScene_.lights.size()) {
        const tour::WorldPageLightHandle h =
            getOrCreateLight(gltfNodeLight, sourceNode.staticLight);
        if (h.valid())
            SetLight(cluster.m_hierarchy, (uint32_t)groupNode, h.index());
    }

    // Unroll primitives into separate meshes (your current approach).
    if (sourceNode.mesh >= 0) {
        const smvk::source::Mesh& gltfMesh = sourceScene_.meshes[sourceNode.mesh];
        const bool hasSkin =
            sourceNode.skin >= 0 && (size_t)sourceNode.skin < sourceScene_.skins.size();

        for (int primIndex = 0; primIndex < (int)gltfMesh.primitives.size(); ++primIndex) {
            const smvk::source::Primitive& primitive = gltfMesh.primitives[primIndex];

            const int primNode = addNode(cluster.m_hierarchy, groupNode, level + 1);
            ::tour::setNodeName(cluster.m_hierarchy,
                                primNode,
                                (sourceNode.name.empty() ? "Node" : sourceNode.name) +
                                    std::string("Shape") + std::to_string(primIndex),
                                /*dedupe=*/false);
            cluster.m_hierarchy.localTransform[primNode] = glm::mat4(1.0f);
            cluster.m_hierarchy.globalTransform[primNode] = glm::mat4(1.0f);
            const tour::WorldPageStaticMeshHandle primMesh =
                getOrCreateMesh(sourceNode.mesh, primIndex);
            SetMesh(cluster.m_hierarchy, primNode, primMesh.index());
            SetMaterial(
                cluster.m_hierarchy, primNode, getOrCreateMaterial(primitive.material).index());
            ::tour::markAsChanged(cluster.m_hierarchy, primNode);
            // SKIN RECORD (the Northlight data path): node.skin indexes
            // the top-level skins array; the JOINTS_0/WEIGHTS_0 streams +
            // the Skeleton build in the POST pass (BuildSkinData - the
            // gltfNodeMap must be fully populated first; joint nodes may
            // import after this one). Recording here keeps the primitive's
            // own attributes available (the post pass re-reads them from
            // the recorded indices).
            if (hasSkin && primMesh.valid())
                skinRefs_.push_back(SkinRef{primMesh, sourceNode.skin, sourceNode.mesh, primIndex});
        }
    }

    // Recurse children under the group node to preserve hierarchy
    // (never top-of-import: only the chain's first node carries the
    // coordFix basis).
    for (uint32_t child : sourceNode.children) {
        importNodeRecursive(child, groupNode, level + 1, false);
    }
}

// ---------------------------------------------------------------------------
// SKIN post pass (the Northlight data path). The node walk recorded every
// (mesh, node.skin) pair; this builds the cluster Skeleton (joints via the
// FULLY-POPULATED gltfNodeMap - joint nodes may import after the meshes
// that reference them, which is why this is a post pass) and patches every
// recorded mesh's retained upload with the packed PackedSkinInfluences stream
// (mesh.h, binding 2: RGBA8_UInt joint ids + RGBA8_UNorm weights, top-4
// influences renormalized). The stream rides the upload through the
// serializer (the mesh blob's trailing skin section); the skeleton lands in
// the scene blob's trailing section. Both load back at pak load.
//
// The cluster carries ONE Skeleton (the FIRST skin wins - the knight has
// exactly one; a per-mesh table is the multi-skin generalization,
// deliberately deferred). A joint node outside the scene graph (never
// imported) aborts the whole pass loudly: a half-skinned skeleton renders
// wrong in ways nothing downstream can detect.
// ---------------------------------------------------------------------------
int SourceSceneImporter::BuildSkinData() {
    if (skinRefs_.empty())
        return 0;
    if (sourceScene_.skins.empty()) {
        std::cerr << "[Skin] node.skin references exist but the glTF"
                     " carries no skins (skinned as static)"
                  << std::endl;
        skinRefs_.clear();
        return 0;
    }
    // The cluster Skeleton: the FIRST skin wins (documented above).
    if (!cluster.hasSkeleton) {
        const smvk::source::Skin& skin = sourceScene_.skins[size_t(skinRefs_[0].skinIndex)];
        tour::Skeleton& sk = cluster.skeleton;
        sk.joints.clear();
        sk.inverseBind.clear();
        sk.joints.reserve(skin.joints.size());
        sk.inverseBind.resize(skin.joints.size(), glm::mat4(1.0f));
        for (size_t i = 0; i < skin.joints.size(); ++i) {
            const int j = skin.joints[i];
            const int clusterNode =
                (j >= 0 && (size_t)j < gltfNodeMap_.size()) ? gltfNodeMap_[size_t(j)] : -1;
            if (clusterNode < 0) {
                std::cerr << "[Skin] joint node " << j << " ("
                          << (j >= 0 && (size_t)j < sourceScene_.nodes.size()
                                  ? sourceScene_.nodes[size_t(j)].name
                                  : "?")
                          << ") was never imported - the joint hierarchy must"
                             " be part of the scene graph (skin pass aborted,"
                             " meshes render static)"
                          << std::endl;
                skinRefs_.clear();
                return 0;
            }
            sk.joints.push_back(uint32_t(clusterNode));
        }
        // Decoding is performed by the source adapter, not in the WorldPage path.
        sk.inverseBind = skin.inverseBind;
        // Skeleton root: the skin's authored `skeleton` node when
        // present; otherwise the glTF spec fallback - the joint
        // hierarchy's own root (the joint whose parent is not itself a
        // joint; the knight's skin omits `skeleton`). The old hardcoded
        // 0u fallback pointed at the cluster-root placeholder - wrong
        // data for every skin-authored-without-skeleton source.
        if (skin.skeleton >= 0 && (size_t)skin.skeleton < gltfNodeMap_.size() &&
            gltfNodeMap_[size_t(skin.skeleton)] >= 0) {
            sk.root = uint32_t(gltfNodeMap_[size_t(skin.skeleton)]);
        } else {
            // glTF nodes carry no parent field - derive it from the
            // children lists, then take the first joint (skin order)
            // whose parent is missing or not a joint.
            std::unordered_set<int> jointSet(skin.joints.begin(), skin.joints.end());
            std::unordered_map<int, int> parentOf;
            for (size_t ni = 0; ni < sourceScene_.nodes.size(); ++ni) {
                for (uint32_t child : sourceScene_.nodes[ni].children)
                    parentOf[child] = int(ni);
            }
            int rootGltf = -1;
            for (uint32_t j : skin.joints) {
                const auto pit = parentOf.find(j);
                if (pit == parentOf.end() || !jointSet.count(pit->second)) {
                    rootGltf = int(j);
                    break;
                }
            }
            sk.root = (rootGltf >= 0 && (size_t)rootGltf < gltfNodeMap_.size() &&
                       gltfNodeMap_[size_t(rootGltf)] >= 0)
                          ? uint32_t(gltfNodeMap_[size_t(rootGltf)])
                          : 0u;
            std::cerr << "[Skin] skeleton root derived from the joint"
                         " hierarchy: node "
                      << sk.root << " ("
                      << (sk.root < cluster.m_hierarchy.hierarchy.size()
                              ? ::tour::getNodeName(cluster.m_hierarchy, int(sk.root))
                              : std::string("?"))
                      << ") - the skin omits 'skeleton'\n";
        }
        cluster.hasSkeleton = true;
    }
    // Per-recorded-mesh skin streams: JOINTS_0/WEIGHTS_0 -> packed
    // PackedSkinInfluences (top-4 renormalized RGBA8).
    int patched = 0;
    for (const SkinRef& r : skinRefs_) {
        if (r.skinIndex < 0 || (size_t)r.skinIndex >= sourceScene_.skins.size() ||
            r.gltfMeshIndex < 0 || (size_t)r.gltfMeshIndex >= sourceScene_.meshes.size())
            continue;
        const smvk::source::Mesh& gm = sourceScene_.meshes[size_t(r.gltfMeshIndex)];
        if (r.primitiveIndex < 0 || (size_t)r.primitiveIndex >= gm.primitives.size())
            continue;
        const smvk::source::Primitive& prim = gm.primitives[size_t(r.primitiveIndex)];
        // The stream attached in getOrCreateMesh (BEFORE the meshopt pass)
        // already rode OptimizeMeshData's vertex remap, so it is in
        // FINAL vertex order - prefer it. The accessor-order pack is the
        // fallback for an unoptimized mesh (no reorder => the orders agree).
        std::vector<tour::PackedSkinInfluences> stream;
        if (const std::vector<tour::PackedSkinInfluences>* existing =
                cluster.GetRetainedSkinStream(r.mesh);
            existing && !existing->empty()) {
            stream = *existing;
        } else if (!PackSourceSkinStream(prim, stream)) {
            std::cerr << "[Skin] mesh '" << gm.name
                      << "' has node.skin but no JOINTS_0/WEIGHTS_0"
                         " (skinned as static)"
                      << std::endl;
            continue;
        }
        cluster.PatchRetainedSkinStream(r.mesh, std::move(stream));
        ++patched;
    }
    skinRefs_.clear();
    if (patched > 0)
        std::cout << "[Skin] skinned " << patched
                  << " mesh(es); the"
                     " cluster skeleton has "
                  << cluster.skeleton.Count() << " joints" << std::endl;
    return patched;
}

HostTextureSource::HostTextureSource(std::filesystem::path baseDir)
    : baseDir_(std::move(baseDir)) {}

std::optional<std::vector<uint8_t>> HostTextureSource::ReadBytes(const std::string& imageUri) {
    if (imageUri.empty() || starts_with(imageUri, "data:"))
        return std::nullopt;
    const std::filesystem::path full =
        (baseDir_ / std::filesystem::path(imageUri)).lexically_normal();
    if (full.extension() == ".ktx2") {
        if (auto set = tour::TextureTileset::Find(full, std::filesystem::file_time_type::min())) {
            std::vector<uint8_t> bytes;
            if (set->Read(full.filename().string(), bytes) && IsKtx2Payload(bytes))
                return bytes;
        }
    }
    return ReadHostBytes(full);
}

std::string HostTextureSource::ResolveIdentity(const std::string& imageUri) const {
    if (imageUri.empty())
        return {};
    const std::string joined = (baseDir_.empty() ? std::filesystem::path(imageUri)
                                                 : (baseDir_ / std::filesystem::path(imageUri)))
                                   .generic_string();
    const smvk::StringViewT n = smvk::NormalizeAssetUri(joined);
    return n.empty() ? imageUri : n.Str();
}

std::optional<std::filesystem::path> HostTextureSource::HostPath(
    const std::string& imageUri) const {
    if (imageUri.empty() || starts_with(imageUri, "data:"))
        return std::nullopt;
    return (baseDir_ / std::filesystem::path(imageUri)).lexically_normal();
}

VfsTextureSource::VfsTextureSource(const smvk::OverlayVfs* vfs, std::string vfsBaseDir)
    : vfs_(vfs), vfsBaseDir_(std::move(vfsBaseDir)) {}

namespace {
// True when uri already lives under dir (a full VFS URI, not a bare
// filename): joining it again would double the path (base + base/file)
// and miss. Derivations store either form (the MeshImporter writes
// full URIs; older derivations wrote bare names) - both must read.
bool VfsUriUnderDir(const std::string& uri, const std::string& dir) {
    if (dir.empty() || uri.size() <= dir.size())
        return false;
    if (uri.compare(0, dir.size(), dir) != 0)
        return false;
    const char c = uri[dir.size()];
    return c == '/' || c == '\\';
}
} // namespace

std::optional<std::vector<uint8_t>> VfsTextureSource::ReadBytes(const std::string& imageUri) {
    if (!vfs_ || imageUri.empty() || starts_with(imageUri, "data:"))
        return std::nullopt;
    if (VfsUriUnderDir(imageUri, vfsBaseDir_))
        return vfs_->TryRead(imageUri);
    return vfs_->TryRead(smvk::vfs::Join(vfsBaseDir_, imageUri));
}

std::string VfsTextureSource::ResolveIdentity(const std::string& imageUri) const {
    // Named local: NormalizeAssetUri returns a BORROWED view (into its
    // input's storage), so feeding it a temporary Join() result leaves the
    // view dangling at the end of the full expression — the UAF that
    // crashed every cook at preloadTextures (ASan: freed at :2119, read at
    // :2120). Mirror HostTextureSource::ResolveIdentity's named `joined`.
    // Full VFS URIs resolve as-is (see ReadBytes above); bare names join.
    const std::string joined =
        VfsUriUnderDir(imageUri, vfsBaseDir_) ? imageUri : smvk::vfs::Join(vfsBaseDir_, imageUri);
    const smvk::StringViewT n = smvk::NormalizeAssetUri(joined);
    return n.empty() ? imageUri : n.Str();
}

std::vector<SourceTextureRemap> ReadTextureRemapPlugs(const std::string& resolvedSourcePath) {
    // INPUT PLUGS (see gltf.h's block): texture-relink rows serialized in
    // the SOURCE asset's .meta sidecar — "plug.texture.<n>.old=<uri>" +
    // "plug.texture.<n>.new=<path>" pairs. The sidecar FORMAT is owned by
    // artifact_cache (assetdb.h — its write side rewrites the whole file and
    // preserves these rows); this is the tolerant read every import entry
    // point shares. Missing sidecar / no plug rows = empty (the common case).
    std::vector<SourceTextureRemap> out;
    if (resolvedSourcePath.empty())
        return out;
    std::ifstream in(resolvedSourcePath + ".meta", std::ios::binary);
    if (!in)
        return out;
    // Index-keyed halves, paired below (an unpaired row skips — the writer
    // always writes pairs, so this only rejects hand edits).
    std::map<size_t, std::pair<std::string, std::string>> halves;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty() || line[0] == '#')
            continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = line.substr(0, eq);
        const std::string val = line.substr(eq + 1);
        // key = plug.texture.<n>.old | plug.texture.<n>.new
        if (key.rfind("plug.texture.", 0) != 0)
            continue;
        const size_t lastDot = key.rfind('.');
        if (lastDot == std::string::npos)
            continue;
        const std::string idxStr =
            key.substr(sizeof("plug.texture.") - 1, lastDot - (sizeof("plug.texture.") - 1));
        const std::string half = key.substr(lastDot + 1);
        if (idxStr.empty() || idxStr.find_first_not_of("0123456789") != std::string::npos)
            continue;
        size_t idx = 0;
        try {
            idx = std::stoull(idxStr);
        } catch (...) {
            continue;
        }
        auto& pair = halves[idx];
        if (half == "old")
            pair.first = val;
        else if (half == "new")
            pair.second = val;
    }
    for (auto& [idx, pair] : halves) {
        (void)idx;
        if (!pair.first.empty() && !pair.second.empty())
            out.push_back(SourceTextureRemap{pair.first, pair.second});
    }
    return out;
}

// ---------------------------------------------------------------------------
// Nested scene references (see ApplySceneReferences in gltf.h).
// ---------------------------------------------------------------------------
// (The VFS glTF import entries — LoadGltfModelFromVfs /
// ListGltfScenesFromVfs / GltfToClusterFromVfs — were REMOVED: glTF is
// IMPORT-ONLY (the MeshImporter, asset_export.h ImportMeshSource, parses
// the HOST source once and writes the .geometry artifact family). The
// runtime/build side (the editor, PakCooker, GiBaker, this reference
// resolution) reads the ARTIFACTS through the VFS/host — the VFS stays the
// runtime abstraction (patching, overlays, pak-embedded artifacts later);
// it just never carries glTF. Raw --in-vfs model paths name the .geometry.)
// ---------------------------------------------------------------------------
namespace {

// <stem>.tour next to a scene source (editor convention).
std::string ReferenceTourPathFor(const std::filesystem::path& src) {
    auto t = src;
    t.replace_extension(".tour");
    return t.generic_string();
}

// ".tour" source (any case): an authored scene — its source gltf is
// imported, then its tour commands replay with id offsets.
bool IsTourSource(const std::string& source) {
    const size_t dot = source.find_last_of('.');
    if (dot == std::string::npos)
        return false;
    std::string ext = source.substr(dot);
    for (char& c : ext)
        c = char(std::tolower((unsigned char)c));
    return ext == ".tour";
}

// Read a whole tour file (VFS when vfs != null, else host fs).
bool ReadTourTextAt(const std::string& tourPath, const smvk::OverlayVfs* vfs, std::string& out) {
    if (vfs) {
        if (auto b = vfs->TryRead(tourPath)) {
            out.assign(reinterpret_cast<const char*>(b->data()), b->size());
            return true;
        }
        return false;
    }
    std::ifstream tf(tourPath, std::ios::binary);
    if (!tf)
        return false;
    std::stringstream ss;
    ss << tf.rdbuf();
    out = ss.str();
    return true;
}

} // namespace

// (See the header decl for the contract.) The definition stays here beside
// the reference resolution (its primary consumer) + the helpers it shares
// (ReferenceTourPathFor / the anonymous-namespace block above).
size_t BuildFromMeshAsset(
    tour::WorldPage& cluster,
    tour::TextureStreamer* streamer,
    const smvk::assets::MeshAsset& asset,
    const smvk::assets::AssetManifest& manifest,
    const std::string& meshBaseUri,
    int ph,
    const std::shared_ptr<SourceSceneImporter::TextureSource>& textureSource,
    bool autoKtx,
    SourceArtifactCache* artifactCache,
    const std::function<std::optional<std::vector<uint8_t>>(const std::string&)>& readSibling,
    std::map<std::string, BuiltMeshCacheEntry>* reuseCache,
    const std::string& cacheKey) {
    // Per-source reuse (see BuiltMeshCacheEntry): the geometry uploads +
    // materials are GLOBAL to the cluster; only the node hierarchy +
    // bindings below differ per reference. An instanced scene (N `source`
    // lines naming one .geometry) reuses the first build instead of
    // re-uploading the geometry N times.
    std::vector<tour::WorldPageStaticMeshHandle> handles;
    std::unordered_map<std::string, tour::WorldPageMaterialHandle> matOf;
    const bool reused = reuseCache && reuseCache->find(cacheKey) != reuseCache->end();
    if (reused) {
        const BuiltMeshCacheEntry& entry = reuseCache->find(cacheKey)->second;
        handles = entry.handles;
        matOf = entry.matOf;
    } else {
        // 1) Geometry uploads (base blobs + LOD sibling blobs, AoS via the
        // inverse pack — UploadMesh handles cook + GPU + streaming).
        auto makeUpload = [](const smvk::assets::MeshAsset::Geometry& g) {
            tour::MeshData up{};
            up.vertices.resize(g.positions.size());
            // Uncharted blobs carry NO lightmap stream (count-gated on disk);
            // the unpack uses an all-uncharted record for those (the inverse
            // pack's sentinel round-trips to chartId 0xFFFFFFFF anyway).
            const tour::PackedVertexLightmap lmNone{};
            for (size_t v = 0; v < g.positions.size(); ++v)
                tour::UnpackMeshVertex(g.positions[v],
                                       g.shading[v],
                                       !g.lightmap.empty() ? g.lightmap[v] : lmNone,
                                       up.vertices[v]);
            up.indices = g.indices;
            up.aabbMin = g.aabbMin;
            up.aabbMax = g.aabbMax;
            // The skin stream (the Northlight data path): the BASE blobs
            // carry it (the .geometry's trailing skin section); the upload
            // rides it to the retained upload (the pak serializer's source).
            up.skin = g.skin;
            // Impostor RT proxy (sparse: only a small subset of meshes carry
            // one). Unpack the packed-SoA proxy positions back to AoS for the
            // hidden proxy upload below.
            if (!g.impostorIndices.empty()) {
                up.impostorPositions.reserve(g.impostorPositions.size());
                for (const tour::PackedVertexPosition& p : g.impostorPositions)
                    up.impostorPositions.push_back(p.pos);
                up.impostorIndices = g.impostorIndices;
            }
            return up;
        };
        std::vector<tour::MeshData> uploads;
        uploads.reserve(asset.geometry.size());
        for (const auto& g : asset.geometry)
            uploads.push_back(makeUpload(g));
        for (const auto& chain : asset.lodChains)
            for (const auto& s : chain)
                uploads.push_back(makeUpload(s.geo));
        if (uploads.empty())
            return 0;
        handles = cluster.UploadMeshes(uploads);
        if (handles.size() != uploads.size())
            return 0;
    }

    // 2) Texture loader (loadTextureForImage's mirror, URI-driven from
    // the .material refs; the identity dedupes shared images).
    auto loadTexture = [&](const std::string& uri, bool srgb) -> smvk::TextureHandle {
        if (!textureSource || uri.empty())
            return {};
        const std::string identity = textureSource->ResolveIdentity(uri);
        if (identity.empty())
            return {};
        if (auto hit = cluster.FindTextureByUri(identity))
            return *hit;
        auto bytes = textureSource->ReadBytes(uri);
        if (!bytes || bytes->empty())
            return {};
        std::vector<uint8_t> ktx;
        if (IsKtx2Payload(*bytes)) {
            ktx = std::move(*bytes);
        } else {
            if (!autoKtx)
                return {};
            const std::string hash = TextureConversionHash(bytes->data(), bytes->size(), srgb);
            const bool hitCache = artifactCache && artifactCache->Has("texture", identity, hash) &&
                                  artifactCache->Get("texture", identity, ktx) &&
                                  IsKtx2Payload(ktx);
            if (!hitCache) {
                std::string terr;
                if (!TranscodeImageToKtx2(bytes->data(), bytes->size(), srgb, uri, ktx, terr))
                    return {};
                if (artifactCache)
                    artifactCache->Put("texture",
                                       identity,
                                       ktx.data(),
                                       ktx.size(),
                                       hash,
                                       srgb ? "{\"srgb\":1}" : "{\"srgb\":0}");
            }
        }
        smvk::TextureHandle h;
        bool streamingSourceStashed = false;
        if (cluster.IsOfflineMode()) {
            h = smvk::TextureHandle::Mint(cluster.AllocOfflineTextureId());
        } else if (!cluster.ctx_) {
            return {};
        } else if (streamer && !identity.empty()) {
            cluster.SetTextureSource(identity, std::move(ktx));
            streamingSourceStashed = true;
            const std::vector<uint8_t>* stored = cluster.GetTextureSource(identity);
            if (!stored || stored->empty())
                return {};
            streamer->TrackPage(cluster);
            auto holder = streamer->StreamTexture(stored->data(), stored->size(), identity);
            if (!holder.valid())
                return {};
            h = holder;
            cluster.textures.create(std::move(holder));
        } else {
            auto holder =
                smvk::LoadKtxTextureMemory(*cluster.ctx_, ktx.data(), ktx.size(), identity);
            if (!holder.valid())
                return {};
            h = holder;
            cluster.textures.create(std::move(holder));
        }
        cluster.RegisterTextureUri(identity, h);
        // Offline cooking and full-resident loads still need the source
        // stashed for serialization. The streaming path already moved ktx
        // into the cluster and registered a borrowed pointer to it: stashing
        // the moved-from vector again would free that payload, causing
        // KTX2 re-decode failures and a possible access violation.
        if (!streamingSourceStashed)
            cluster.SetTextureSource(identity, std::move(ktx));
        return h;
    };

    // 3) Materials in FIRST-USE order over the node-sorted instances
    // (matches the import's creation order; tour material indices stay
    // stable). GUID -> the manifest entry -> the .material sibling.
    auto materialFor = [&](const std::string& guid) -> tour::WorldPageMaterialHandle {
        if (guid.empty())
            return {};
        auto it = matOf.find(guid);
        if (it != matOf.end())
            return it->second;
        const smvk::assets::AssetEntry* ent = nullptr;
        for (const auto& e : manifest.entries)
            if (e.kind == smvk::assets::AssetKind::Material && e.guid == guid) {
                ent = &e;
                break;
            }
        if (!ent)
            return {};
        auto bytes = readSibling(ent->file);
        if (!bytes || bytes->empty())
            return {};
        smvk::assets::MaterialAsset m;
        std::string merr;
        if (!smvk::assets::LoadMaterialAssetText(
                std::string(bytes->begin(), bytes->end()), m, merr))
            return {};
        tour::MaterialCreateInfo info{};
        info.baseColorFactor = m.info.baseColorFactor;
        info.emissiveFactor = m.info.emissiveFactor;
        info.emissiveStrength = m.info.emissiveStrength;
        info.metallicFactor = m.info.metallicFactor;
        info.roughnessFactor = m.info.roughnessFactor;
        info.normalScale = m.info.normalScale;
        info.occlusionStrength = m.info.occlusionStrength;
        // Shading model: the asset round-trip historically lost Masked
        // here (the exporter wrote shading=lit for alphaMode=mask) - the
        // lit FS's cutout gates on ShadingModel::Masked (== 2.0f), so the
        // lost flag killed the alpha test and masked foliage rendered
        // fully opaque. Derive like the direct glTF import does (the
        // alphaMode mapping at getOrCreateMaterial): Mask + DefaultLit ->
        // Masked. An explicitly-authored Unlit/Masked shading wins.
        info.shadingModel = (m.info.alphaMode == tour::AlphaMode::Mask &&
                             m.info.shadingModel == tour::ShadingModel::DefaultLit)
                                ? tour::ShadingModel::Masked
                                : m.info.shadingModel;
        info.alphaMode = m.info.alphaMode;
        info.alphaCutoff = m.info.alphaCutoff;
        info.doubleSided = m.info.doubleSided;
        info.castsShadows = m.info.castsShadows;
        info.receiveContactShadows = m.info.receiveContactShadows;
        info.translucency = m.info.translucency;
        info.clothSheen = m.info.clothSheen;
        info.skinDualLobe = m.info.skinDualLobe;
        info.vegetation = m.info.vegetation;
        info.keepBackfaceNormals = m.info.keepBackfaceNormals;
        auto loadTex = [&](const smvk::assets::MaterialAsset::TexRef& t,
                           smvk::TextureHandle& slot) {
            if (t.path.empty())
                return;
            smvk::TextureHandle h = loadTexture(t.path, t.srgb);
            if (!h.empty())
                slot = h;
        };
        loadTex(m.baseColor, info.baseColorTexture);
        loadTex(m.metallicRoughness, info.metallicRoughnessTexture);
        loadTex(m.normalTex, info.normalTexture);
        loadTex(m.occlusion, info.occlusionTexture);
        loadTex(m.emissiveTex, info.emissiveTexture);
        info.diffuse = info.baseColorTexture; // legacy alias
        tour::WorldPageMaterialHandle h = cluster.CreateMaterial(info);
        if (!h.empty()) {
            cluster.RegisterMaterialUri("asset://" + guid, h);
            matOf.emplace(guid, h);
        }
        return h;
    };

    // 4) Registry: URIs (the derivation's fragments, re-based on the
    // .mesh path so cooks address identically) + meshlets + LOD chains.
    // GLOBAL per source: registered once on the first build, reused after.
    std::vector<tour::WorldPageStaticMeshHandle> baseHandles;
    if (reused) {
        baseHandles.assign(handles.begin(),
                           handles.begin() +
                               std::min<size_t>(asset.geometry.size(), handles.size()));
    } else {
        size_t up = 0;
        for (size_t gi = 0; gi < asset.geometry.size(); ++gi) {
            const tour::WorldPageStaticMeshHandle h = handles[up++];
            const smvk::assets::MeshAsset::Geometry& g = asset.geometry[gi];
            const std::string uri =
                smvk::MakeSubUri(meshBaseUri,
                                 g.uriFragment.empty() ? "mesh." + std::to_string(gi)
                                                       : g.uriFragment)
                    .Str();
            cluster.RegisterMeshUri(uri, h);
            cluster.RegisterMeshMeshlets(uri, g.meshlets);
            if (auto* m = cluster.staticMeshes.get(h)) {
                m->meshlets = g.meshlets;
                // Cooked lightmap binding (the COOK wrote it back;
                // import.exe leaves it uncharted). Stamping it here
                // restores the bake without running one.
                m->lmChunk = g.lmChunk;
                m->lmChartXforms = g.lmChartXforms;
            }
            smvk::LodInfo lod{};
            lod.lodIndex = 0;
            lod.candidateCount =
                uint32_t(1 + ((gi < asset.lodChains.size()) ? asset.lodChains[gi].size() : 0));
            cluster.RegisterMeshLod(uri, lod);
            baseHandles.push_back(h);
        }
        for (size_t gi = 0; gi < asset.lodChains.size(); ++gi) {
            for (const auto& s : asset.lodChains[gi]) {
                const tour::WorldPageStaticMeshHandle h = handles[up++];
                const std::string baseUri =
                    smvk::MakeSubUri(meshBaseUri, asset.geometry[gi].uriFragment).Str();
                const std::string sibUri =
                    smvk::LodSiblingUri(baseUri, s.lodIndex > 0 ? s.lodIndex : 1).Str();
                cluster.RegisterMeshUri(sibUri, h);
                cluster.RegisterMeshMeshlets(sibUri, s.geo.meshlets);
                if (auto* m = cluster.staticMeshes.get(h)) {
                    m->meshlets = s.geo.meshlets;
                    m->lmChunk = s.geo.lmChunk;
                    m->lmChartXforms = s.geo.lmChartXforms;
                }
                smvk::LodInfo lod{};
                lod.lodIndex = s.lodIndex;
                lod.simplifyError = s.simplifyError;
                lod.screenThreshold = s.screenThreshold;
                lod.triCount = s.triCount;
                lod.acmr = s.acmr;
                lod.shadowOnly = s.shadowOnly;
                cluster.RegisterMeshLod(sibUri, lod);
            }
        }
        // Impostor RT proxies (sparse): upload each baked proxy as a HIDDEN
        // sibling mesh (positions + indices only — the BLAS reads positions)
        // and register its heap offsets against the base mesh. The proxy is
        // never referenced by a node, so it never raster-draws. Offline/cook
        // clusters skip this — the impostor soup rides the retained upload
        // (makeUpload above) into the .geometry/pak serializer, and the PAK
        // loader uploads its own proxy from the deserialized impostor section
        // (no hidden mesh blob is written).
        for (size_t gi = 0; gi < asset.geometry.size() && gi < baseHandles.size(); ++gi) {
            const smvk::assets::MeshAsset::Geometry& g = asset.geometry[gi];
            if (g.impostorPositions.empty() || g.impostorIndices.empty() || cluster.IsOfflineMode())
                continue;
            tour::MeshData proxyUp{};
            proxyUp.vertices.resize(g.impostorPositions.size());
            for (size_t v = 0; v < g.impostorPositions.size(); ++v)
                proxyUp.vertices[v].pos = g.impostorPositions[v].pos;
            proxyUp.indices = g.impostorIndices;
            proxyUp.aabbMin = g.aabbMin;
            proxyUp.aabbMax = g.aabbMax;
            const tour::WorldPageStaticMeshHandle proxyHandle = cluster.UploadMesh(proxyUp);
            if (!proxyHandle.empty())
                cluster.RegisterImpostorProxy(baseHandles[gi], proxyHandle);
        }
    }

    // 5) Scene graph: node 0 of the asset is the derivation's cluster
    // root (the placeholder takes its place); nodes 1.. build under the
    // mapped parents (parent 0 -> the placeholder), ids ph+i aligning
    // with the sibling-glTF import (the .tour replay contract).
    ::tour::TransformHierarchy& scene = cluster.m_hierarchy;
    if (asset.nodes.empty())
        return 0;
    std::vector<int> mapped(asset.nodes.size(), -1);
    mapped[0] = ph;
    for (size_t i = 1; i < asset.nodes.size(); ++i) {
        const int ap = asset.nodes[i].parent;
        const int parent = (ap <= 0) ? ph : mapped[size_t(ap)];
        const int n = addNode(scene, parent, asset.nodes[i].level);
        mapped[i] = n;
        if (i < asset.locals.size())
            scene.localTransform[size_t(n)] = asset.locals[i];
        if (i < asset.names.size() && !asset.names[i].empty())
            ::tour::setNodeName(scene, n, asset.names[i], /*dedupe=*/false);
        // Global resolution is lazy (changedAtThisFrame): mark EVERY
        // mapped node, not just the instanced ones below. Unmarked
        // ancestors keep identity globals, so no-tour bakes read the
        // raw (e.g. centimeter) geometry as meters and the bake
        // octree explodes (the tour replay marks via its own edits,
        // which is why tour bakes never saw this).
        ::tour::markAsChanged(scene, n);
    }
    for (size_t i = 1; i < asset.nodes.size(); ++i) {
        if (i < asset.staticRoot.size() && asset.staticRoot[i]) {
            // Flag-only: the static cache rebuild is O(hierarchy) and runs
            // once at the end of ApplySceneReferences (per-instance
            // ::tour::MarkSubtreeStatic made an instanced scene's static marking
            // O(N^2)).
            if (scene.staticRoot.size() != scene.hierarchy.size())
                scene.staticRoot.assign(scene.hierarchy.size(), 0);
            scene.staticRoot[size_t(mapped[i])] = 1;
        }
        if (i < asset.noLightmap.size() && asset.noLightmap[i])
            ::tour::MarkNoLightmap(scene, mapped[i]);
        if (i < asset.ditherCloseup.size() && asset.ditherCloseup[i])
            ::tour::MarkDitherCloseup(scene, mapped[i]);
    }
    // 5b) SKIN restore (the Northlight data path): the skeleton's joint
    // ids are in the ASSET node space (the node list is a 1:1 copy of the
    // import cluster's scene) - remap them through `mapped`. The joint-0
    // placeholder (the asset root) is invalid for a joint: any joint id 0
    // aborts the skeleton loudly (a half-mapped skeleton renders wrong in
    // ways nothing downstream can detect). The per-BASE-blob skin streams
    // already rode the uploads (makeUpload); stamp the runtime-side map +
    // the skinned flags for the draw path.
    if (asset.hasSkeleton) {
        tour::Skeleton& sk = cluster.skeleton;
        sk = asset.skeleton;
        bool badJoint = false;
        for (uint32_t& j : sk.joints) {
            if (j == 0u || j >= mapped.size() || mapped[j] < 0) {
                badJoint = true;
                break;
            }
            j = uint32_t(mapped[j]);
        }
        if (sk.root < mapped.size() && mapped[sk.root] >= 0)
            sk.root = uint32_t(mapped[sk.root]);
        else
            badJoint = true;
        if (badJoint) {
            cluster.skeleton = tour::Skeleton{};
            cluster.hasSkeleton = false;
            std::fprintf(stderr,
                         "[Skin] .geometry skeleton joint maps outside the"
                         " node range (dropped; meshes render static)\n");
        } else {
            cluster.hasSkeleton = true;
            for (size_t gi = 0; gi < asset.geometry.size() && gi < baseHandles.size(); ++gi) {
                if (!asset.geometry[gi].skin.empty())
                    cluster.SetMeshSkinStream(
                        baseHandles[gi],
                        std::vector<tour::PackedSkinInfluences>(asset.geometry[gi].skin));
            }
        }
    }
    // 6) Bindings: instances (geometry + material), lights, cameras.
    // Shared geometry is eligible only when every use is static vegetation.
    // Resolve the material in the normal first-use order, once per build.
    enum class Use : uint8_t { Unbound, Canopy, Other };
    std::vector<Use> uses(reused ? 0 : baseHandles.size(), Use::Unbound);
    for (const auto& inst : asset.instances) {
        if (inst.node == 0 || inst.node >= asset.nodes.size() ||
            inst.geometry >= baseHandles.size())
            continue;
        const uint32_t n = uint32_t(mapped[inst.node]);
        SetMesh(scene, n, baseHandles[inst.geometry].index());
        tour::WorldPageMaterialHandle mh = materialFor(inst.materialGuid);
        if (!mh.empty())
            SetMaterial(scene, n, mh.index());
        if (!reused && uses[inst.geometry] != Use::Other) {
            const auto* mat = mh.empty() ? nullptr : cluster.materials.get(mh);
            const bool plant = mat && mat->alphaMode != tour::AlphaMode::Blend &&
                               (tour::MaterialFlagsFromWord(mat->values.emissiveFactor.w) &
                                tour::kMaterialFlagVegetation);
            uses[inst.geometry] = plant ? Use::Canopy : Use::Other;
        }
        // Already marked when the mapped node was created above; mesh/material
        // associations do not change its local transform.
    }
    if (!reused) {
        // The upload order is all bases followed by all LOD chains. Borrow
        // the original packed streams, including their half-rounded UVs.
        const auto inspect = [&](tour::WorldPageStaticMeshHandle h,
                                 const smvk::assets::MeshAsset::Geometry& g) {
            if (h && g.skin.empty() && g.positions.size() == g.shading.size() &&
                tour::canopy::SingleSurface(g.surfaces, g.indices.size()))
                cluster.RegisterCanopyRanges(h, g.shading, g.indices);
        };
        size_t sibling = baseHandles.size();
        for (size_t gi = 0; gi < baseHandles.size(); ++gi) {
            const bool plant = uses[gi] == Use::Canopy && asset.geometry[gi].skin.empty();
            if (plant)
                inspect(baseHandles[gi], asset.geometry[gi]);
            if (gi < asset.lodChains.size())
                for (const auto& lod : asset.lodChains[gi]) {
                    if (plant && !lod.shadowOnly)
                        inspect(handles[sibling], lod.geo);
                    ++sibling;
                }
        }
    }
    for (const auto& l : asset.lights) {
        if (l.node == 0 || l.node >= asset.nodes.size())
            continue;
        tour::WorldPageLightHandle h = cluster.CreateLight(l.def);
        if (!h.empty())
            SetLight(scene, uint32_t(mapped[l.node]), h.index());
    }
    for (const auto& c : asset.cameras) {
        if (c.node == 0 || c.node >= asset.nodes.size())
            continue;
        tour::WorldPageCameraHandle h = cluster.CreateCamera(c.def);
        if (!h.empty())
            SetCamera(scene, uint32_t(mapped[c.node]), h.index());
    }
    // Publish the reusable build AFTER the bindings ran (matOf is filled
    // lazily by materialFor during the instance-binding loop above).
    if (reuseCache && !reused)
        (*reuseCache)[cacheKey] = BuiltMeshCacheEntry{std::move(handles), std::move(matOf)};
    return asset.nodes.size() - 1;
}

std::string tour::PrefabNodeUuid(const std::string& scope, const std::string& local) {
    if (scope.empty() || local.empty())
        return local;
    return smvk::assets::DerivedEntryGuidForName(
        local, smvk::assets::AssetKind::Geometry, "prefab-node/" + scope, 0);
}

namespace {
// A variant is an ordinary .tour whose root is another .tour. Follow only
// the root chain here. Child references still use the normal level queue.
// Layers replay base first. One geometry import serves the whole chain.
bool loadPrefab(std::string& source,
                std::string& directory,
                const std::string& contentRoot,
                const smvk::OverlayVfs* vfs,
                SourceGuidResolver* resolver,
                tour::Doc& doc,
                tour::PrefabBinding& binding,
                std::string& error) {
    namespace fs = std::filesystem;
    std::vector<tour::Doc> variants;
    while (IsTourSource(source)) {
        if (binding.layers.size() >= tour::PrefabBinding::maxLayers) {
            error = "prefab base depth exceeded at '" + source + "'";
            return false;
        }
        std::string path;
        if (vfs) {
            path = smvk::NormalizeAssetUri(smvk::StringViewT(source)).Str();
            if (!vfs->Exists(path) && !directory.empty())
                path = smvk::vfs::Join(directory, source);
            if (!vfs->Exists(path))
                path.clear();
        } else {
            const fs::path file = source;
            const std::array<std::string, 3> search{contentRoot, directory, {}};
            for (size_t i = 0; i < search.size(); ++i) {
                const auto& owner = search[i];
                if (owner.empty() && i + 1 < search.size())
                    continue;
                std::error_code ec;
                const auto p = fs::path(owner) / file;
                if (!fs::is_regular_file(p, ec))
                    continue;
                const auto canonical = fs::weakly_canonical(p, ec);
                if (!ec)
                    path = canonical.generic_string();
                break;
            }
        }
        if (path.empty()) {
            error = "cannot resolve tour '" + source + "'";
            return false;
        }
        if (std::any_of(binding.layers.begin(), binding.layers.end(), [&](const auto& layer) {
                return layer.path == path;
            })) {
            error = "prefab base cycle at '" + path + "'";
            return false;
        }
        std::string text;
        if (!ReadTourTextAt(path, vfs, text)) {
            error = "cannot read tour '" + path + "'";
            return false;
        }
        uint64_t stamp = 14695981039346656037ull;
        for (unsigned char c : text)
            stamp = (stamp ^ c) * 1099511628211ull;
        binding.layers.push_back({path, stamp});
        directory = vfs ? smvk::vfs::BaseDir(path) : fs::path(path).parent_path().generic_string();
        tour::Doc layer;
        if (!tour::LoadTourFromString(text, layer, error)) {
            error = "tour parse failed '" + path + "': " + error;
            return false;
        }
        source = layer.source;
        auto root = std::find_if(
            layer.references.begin(), layer.references.end(), [](const auto& r) { return r.root; });
        binding.firstLocalNode = root != layer.references.end() ? 1u : 0u;
        if (root != layer.references.end()) {
            source = root->source;
            if (tour::PrefabById(*root)) {
                source = resolver ? resolver->PathForGuid(root->guid) : std::string{};
                if (!IsTourSource(source)) {
                    error = "unresolved prefab base GUID " + root->guid;
                    return false;
                }
            } else if (resolver && !root->guid.empty()) {
                const auto current = resolver->PathForGuid(root->guid);
                if (!current.empty())
                    source = current;
            }
            layer.references.erase(root);
        }
        if (source.empty()) {
            error = "tour '" + path + "' names no source scene";
            return false;
        }
        if (IsTourSource(source)) {
            variants.push_back(std::move(layer));
            continue;
        }
        doc = std::move(layer);
        doc.source = source;
    }
    for (auto it = variants.rbegin(); it != variants.rend(); ++it) {
        auto append = [](auto& target, auto& rows) {
            target.insert(target.end(),
                          std::make_move_iterator(rows.begin()),
                          std::make_move_iterator(rows.end()));
        };
        append(doc.commands, it->commands);
        append(doc.overrides, it->overrides);
        append(doc.references, it->references);
    }
    return true;
}
} // namespace

size_t ApplySceneReferences(tour::WorldPage& cluster,
                            const tour::Doc& doc,
                            const std::string& ownerBaseDir,
                            smvk::ResourceManager* ctx,
                            tour::TextureStreamer* streamer,
                            const smvk::OverlayVfs* vfs,
                            const smvk::MeshOptConfig& meshOpt,
                            const smvk::MeshletConfig& meshlets,
                            int coordFix,
                            std::vector<int>* outPlaceholderNodes,
                            std::vector<std::string>* outIssues,
                            std::vector<std::string>* outResolvedSources,
                            bool autoKtx,
                            const std::vector<tour::FileNode>* fileNodes,
                            SourceArtifactCache* artifactCache,
                            SourceGuidResolver* guidResolver,
                            std::vector<SourceImportImage>* outImages,
                            const std::string& contentRoot,
                            std::vector<std::unique_ptr<tour::WorldPage>>* outPartPages,
                            std::vector<std::string>* outPartSceneNames,
                            tour::ReferenceLayout* layout) {
    (void)ctx;
    auto issue = [&](const std::string& msg) {
        if (outIssues)
            outIssues->push_back(msg);
    };
    // Per-source build reuse: identical `source` lines (an instanced scene)
    // build the .geometry once and share its uploads/materials across every
    // reference — the node hierarchy + instance bindings still differ.
    std::map<std::string, BuiltMeshCacheEntry> builtMeshCache;
    // Hierarchical-instancing "don't inline": a `reference -instance` source
    // builds its sub-hierarchy ONCE (the prototype); later placements of the
    // SAME source reuse that node range instead of duplicating the subtree.
    // Maps the resolved source -> {prototypeStart, prototypeCount} (merged
    // cluster-local node ids).
    std::map<std::string, std::pair<uint32_t, uint32_t>> instancePrototype;
    // Per-source .geometry PARSE cache (the read + LoadMeshAssetBytes are
    // ALSO per-reference in an instanced scene): the parsed asset + manifest
    // + canonical path are reused across the N `source` lines.
    struct MeshAssetCacheEntry {
        smvk::assets::MeshAsset asset;
        smvk::assets::AssetManifest manifest;
        std::string resolved;
        std::string baseDir;
        bool manifestLoaded = false;
        std::shared_ptr<SourceSceneImporter::TextureSource> textureSource;
    };
    std::map<std::string, MeshAssetCacheEntry> meshAssetCache;
    size_t successfulReferences = 0;
    size_t createdReferenceNodes = 0;
    size_t geometryCacheHits = 0;
    size_t geometryCacheMisses = 0;
    bool preallocatedFlatScene = false;
    // HOST-AWARE path utils: vfs::BaseDir/FileName are VFS-RELATIVE
    // utilities — vfs::Normalize REJECTS drive-letter absolutes (C:/...)
    // by design, so calling them on a resolved HOST path returns EMPTY
    // (the nested-level baseDir died there: relative nested sources
    // like "gear.tour" could never resolve on the host path). This
    // helper pair picks the right machinery per mode.
    auto baseDirOf = [&](const std::string& p) -> std::string {
        if (vfs)
            return smvk::vfs::BaseDir(p);
        return std::filesystem::path(p).parent_path().generic_string();
    };
    auto fileNameOf = [&](const std::string& p) -> std::string {
        if (vfs)
            return smvk::vfs::FileName(p);
        return std::filesystem::path(p).filename().generic_string();
    };
    if (layout)
        layout->begin();
    const auto cursor = [&]() {
        return tour::ReferenceLayout::Cursor{uint32_t(cluster.m_hierarchy.hierarchy.size()),
                                             uint32_t(cluster.materials.numObjects())};
    };
    if (doc.references.empty())
        return 0;
    struct Level {
        tour::Doc doc;                  // owning copy (nested docs parsed fresh)
        std::string baseDir;            // resolve relative sources against this
        std::vector<std::string> chain; // normalized sources up the chain
        std::string nsPrefix;           // reference-namespace chain ("a:b:")
                                        // applied to THIS level's inlines
        std::string scope;
        tour::ReferenceLayout::Key key;
        int depth = 0;
        uint32_t nodeBase = 0; // owner-space offset of THIS level's scene
                               // (0 for the owner itself): nested reference
                               // parents address their own scene's ids
    };
    constexpr int kMaxRefDepth = 8;
    std::vector<Level> queue;
    {
        Level l{};
        l.doc = doc; // copy (cheap enough; references + commands vectors)
        l.baseDir = ownerBaseDir;
        l.depth = 0;
        queue.push_back(std::move(l));
    }
    size_t applied = 0;
    size_t warnings = 0;
    while (!queue.empty()) {
        Level cur = std::move(queue.front());
        queue.erase(queue.begin());
        std::unordered_map<std::string, size_t> occurrences;
        for (size_t index = 0; index < cur.doc.references.size(); ++index) {
            const auto& r = cur.doc.references[index];
            tour::ReferenceLayout::Key key;
            if (layout) {
                key = cur.key;
                key.push_back(uint32_t(index));
            }
            const auto first = cursor();
            // Always retain one slot per top-level occurrence, including
            // unresolved sources. A failed sibling cannot shift later handles.
            if (!cur.depth && outPlaceholderNodes)
                outPlaceholderNodes->push_back(-1);
            // One entry per top-level reference in OUT list order
            // (filled with the canonical path once resolution is
            // known; stays empty on every early exit): keeps the
            // editor's parallel list aligned by construction.
            size_t resolvedIdx = size_t(-1);
            if (cur.depth == 0 && outResolvedSources) {
                resolvedIdx = outResolvedSources->size();
                outResolvedSources->push_back({});
            }
            auto noteResolved = [&](const std::string& canon) {
                if (resolvedIdx != size_t(-1))
                    (*outResolvedSources)[resolvedIdx] = canon;
            };
            // Disabled references INLINE ANYWAY (keep-in-scene
            // semantics): the placeholder + subtree always bind, so
            // every cluster id stays STABLE across enable/disable
            // toggles — edits made on the referenced nodes can never
            // be orphaned by a toggle. Disabled only marks the
            // placeholder subtree hidden (below).
            if (cur.depth >= kMaxRefDepth) {
                const std::string m =
                    "[References] depth cap reached at '" + r.source + "' (skipped)";
                std::cerr << m << "\n";
                issue(m);
                ++warnings;
                continue;
            }
            // Parent ids live in THIS level's scene space: level 0 IS
            // owner space; deeper levels carry the offset their scene
            // was inlined with (the old code treated every parent as an
            // owner id, silently misparenting nested references).
            const uint64_t pRaw = (cur.depth == 0)
                                      ? (layout ? layout->liveNode(r.parent) : r.parent)
                                      : uint64_t(cur.nodeBase) + uint64_t(r.parent);
            const bool isRoot = r.root;
            const int parentNode =
                isRoot ? 0
                       : ((pRaw < uint64_t(cluster.m_hierarchy.hierarchy.size())) ? int(pRaw) : 0);
            const int level = cluster.m_hierarchy.hierarchy[size_t(parentNode)].level + 1;
            glm::mat4 refTransform(1.0f);
            if (!isRoot) {
                if (r.hasTranslate || r.hasRotate || r.hasScale) {
                    // Each occurrence gets its OWN frame. The referenced
                    // scene's local transforms remain unchanged.
                    if (r.hasTranslate)
                        refTransform = glm::translate(refTransform, r.translate);
                    if (r.hasRotate) {
                        refTransform =
                            glm::rotate(refTransform, glm::radians(r.rotate.x), glm::vec3(1, 0, 0));
                        refTransform =
                            glm::rotate(refTransform, glm::radians(r.rotate.y), glm::vec3(0, 1, 0));
                        refTransform =
                            glm::rotate(refTransform, glm::radians(r.rotate.z), glm::vec3(0, 0, 1));
                    }
                    if (r.hasScale)
                        refTransform = glm::scale(refTransform, r.scale);
                }
            }
            const auto placeholder = [&](const std::string& name) {
                const int node = addNode(cluster.m_hierarchy, parentNode, level);
                ::tour::setNodeName(
                    cluster.m_hierarchy, node, r.local ? name : "REF " + name, /*dedupe=*/false);
                cluster.m_hierarchy.localTransform[size_t(node)] = refTransform;
                if (!cur.depth && outPlaceholderNodes)
                    outPlaceholderNodes->back() = node;
                return node;
            };
            // Count before unload so a sibling retains its identity when
            // an earlier occurrence is outside the editor working set.
            std::string localName;
            size_t ordinal = 0;
            if (!isRoot && (r.local || tour::PrefabById(r) || IsTourSource(r.source))) {
                localName = !r.nameSpace.empty() ? r.nameSpace
                            : !r.name.empty()    ? r.name
                                                 : std::filesystem::path(r.source).stem().string();
                ordinal = occurrences[localName]++;
            }
            // Session unload keeps the authored transform and the document
            // entry, but does not open the asset or walk its nested references.
            if (layout && !cur.depth && !isRoot && layout->unloaded.contains(index)) {
                placeholder(r.name.empty() ? std::filesystem::path(r.source).stem().string()
                                           : r.name);
                layout->record(key, {}, first, cursor());
                continue;
            }
            // Resolve the source (as-is, then owner-relative). A .tour
            // source is an authored scene: parse it now; its `source`
            // gltf (resolved against the tour's dir first) is what gets
            // imported below, then its commands replay with offsets.
            tour::Doc refTour;
            bool haveRefTour = false;
            std::string refTourDir;
            std::string modelSource = r.source;
            // PARTITIONED-FAMILY state (P1): when the referenced .geometry
            // is a partitioned family (its manifest carries geometry.<part>
            // rows), the parts are built into SEPARATE clusters (outPart
            // Pages) instead of the caller's cluster. Empty = unsplit.
            std::vector<std::string> partFiles;
            std::string partitionDir; // the resolved district dir (manifest home)
            smvk::assets::AssetManifest partitionManifest; // the shared family manifest
            bool partitioned = false;
            // Resolve the SOURCE-IDENTITY manifest sidecar (<stem>.<ext>.meta)
            // for a .geometry reference — the partition detection + the shared
            // material table. Tries the known source extensions (USD first)
            // under the same candidate base dirs as the .geometry resolution.
            auto loadFamilyManifest = [&](const std::string& source)
                -> std::optional<std::pair<smvk::assets::AssetManifest, std::string>> {
                std::string stem = fileNameOf(source);
                const size_t gdot = stem.rfind(".geometry");
                const size_t mdot = stem.rfind(".mesh");
                if (gdot != std::string::npos)
                    stem = stem.substr(0, gdot);
                else if (mdot != std::string::npos)
                    stem = stem.substr(0, mdot);
                std::vector<std::string> dirs;
                const std::string srcDir = baseDirOf(source);
                if (!srcDir.empty())
                    dirs.push_back(srcDir);
                if (!contentRoot.empty() && std::filesystem::path(source).is_relative())
                    dirs.push_back((std::filesystem::path(contentRoot) / source)
                                       .parent_path()
                                       .generic_string());
                if (!cur.baseDir.empty() && cur.baseDir != srcDir)
                    dirs.push_back(cur.baseDir);
                if (!refTourDir.empty() && refTourDir != cur.baseDir)
                    dirs.push_back(refTourDir);
                static const char* kMetaExts[] = {
                    ".usd", ".usda", ".usdc", ".usdz", ".gltf", ".glb", ".obj"};
                for (const std::string& dir : dirs) {
                    if (dir.empty())
                        continue;
                    for (const char* ext : kMetaExts) {
                        const std::string metaRel = stem + ext + ".meta";
                        std::optional<std::vector<uint8_t>> metaBytes;
                        if (vfs) {
                            const std::string mp = smvk::vfs::Join(dir, metaRel);
                            if (vfs->Exists(mp))
                                metaBytes = vfs->TryRead(mp);
                        } else {
                            metaBytes = ReadHostBytes(std::filesystem::path(dir) / metaRel);
                        }
                        if (metaBytes && !metaBytes->empty()) {
                            smvk::assets::AssetManifest m;
                            std::string merr;
                            smvk::assets::LoadAssetManifestText(
                                std::string(metaBytes->begin(), metaBytes->end()), m, merr);
                            return std::make_pair(std::move(m), dir);
                        }
                    }
                }
                return std::nullopt;
            };
            // A stale path can now identify a completely different prefab.
            // Only artifact sources use the standalone path fallback.
            if (tour::PrefabById(r)) {
                modelSource = guidResolver ? guidResolver->PathForGuid(r.guid) : std::string{};
                if (!IsTourSource(modelSource)) {
                    const auto message =
                        "[References] unresolved prefab GUID " + r.guid + " (skipped)";
                    std::cerr << message << "\n";
                    issue(message);
                    ++warnings;
                    continue;
                }
            } else if (!r.guid.empty() && guidResolver) {
                const std::string byGuid = guidResolver->PathForGuid(r.guid);
                if (!byGuid.empty()) {
                    if (byGuid != modelSource)
                        std::cerr << "[References] guid " << r.guid << " -> '" << byGuid
                                  << "' (recorded '" << modelSource << "')\n";
                    modelSource = byGuid;
                } else {
                    std::cerr << "[References] guid " << r.guid
                              << " unknown (asset db closed / sidecar "
                                 "missing?) — using recorded path '"
                              << modelSource << "'\n";
                }
            }
            tour::PrefabBinding prefab;
            if (r.local) {
                std::string error;
                if (IsTourSource(modelSource) ||
                    (!r.localEdits.empty() &&
                     !tour::LoadTourFromString(r.localEdits, refTour, error))) {
                    issue("[References] invalid local source '" + modelSource + "': " + error);
                    ++warnings;
                    continue;
                }
                haveRefTour = true;
                refTourDir = cur.baseDir;
                prefab.firstLocalNode = r.localRoot ? 1u : 0u;
            } else if (IsTourSource(modelSource)) {
                refTourDir = cur.baseDir;
                std::string error;
                if (!loadPrefab(modelSource,
                                refTourDir,
                                contentRoot,
                                vfs,
                                guidResolver,
                                refTour,
                                prefab,
                                error)) {
                    const auto message = "[References] " + error + " (skipped)";
                    std::cerr << message << "\n";
                    issue(message);
                    ++warnings;
                    continue;
                }
                haveRefTour = true;
            }
            if (haveRefTour && !isRoot) {
                prefab.scope = cur.scope + std::to_string(localName.size()) + ":" + localName +
                               "#" + std::to_string(ordinal) + "/";
            }
            std::string resolved; // canonical path (host or vfs)
            std::string baseDir;  // source dir for ITS references
            bool ok = false;
            // THE MESH ARTIFACT (.geometry) — the ONLY model source kind
            // (the glTF privileges are gone): a reference resolves +
            // LOADS the preprocessed blobs here; the BUILD happens below
            // where the placeholder exists (pure preprocessed loading;
            // node ids are the derivation's = the import's, so
            // replays/overrides/cooks address the same nodes). A failed
            // artifact load is a LOUD skip — NEVER a glTF fallback: the
            // glTF is IMPORT-ONLY (the MeshImporter, asset_export.h
            // ImportMeshSource); re-import the source to regenerate the
            // artifacts. The pre-10/6 ".mesh" derived asset renamed to
            // ".geometry" (the data blob's name; ".mesh" is the higher
            // placeable asset's now) — legacy ".mesh" sources still
            // resolve here.
            // Bind to the cached artifact IN PLACE. Copying a MeshAsset on each
            // cache hit copies every geometry stream, defeating the parse cache.
            smvk::assets::MeshAsset parsedAsset;
            MeshAssetCacheEntry* cachedMesh = nullptr;
            bool meshLoaded = false;
            // Leaf paths in two prefab directories need not denote the same artifact.
            const auto& ownerDir = haveRefTour ? refTourDir : cur.baseDir;
            const auto meshKey = ownerDir + '\0' + modelSource;
            const auto cachedAsset = meshAssetCache.find(meshKey);
            if (cachedAsset != meshAssetCache.end()) {
                ++geometryCacheHits;
                cachedMesh = &cachedAsset->second;
                meshLoaded = true;
                resolved = cachedMesh->resolved;
                baseDir = cachedMesh->baseDir;
                ok = true;
            } else {
                const size_t dotGeo = modelSource.rfind(".geometry");
                const size_t dotMesh = modelSource.rfind(".mesh");
                const bool isGeometry =
                    dotGeo != std::string::npos && modelSource.size() - dotGeo == 9;
                const bool isLegacyMesh = !isGeometry && dotMesh != std::string::npos &&
                                          modelSource.size() - dotMesh == 5;
                const size_t dotGltf = modelSource.rfind(".gltf");
                const size_t dotGlb = modelSource.rfind(".glb");
                const bool isGltf =
                    (dotGltf != std::string::npos && modelSource.size() - dotGltf == 5) ||
                    (dotGlb != std::string::npos && modelSource.size() - dotGlb == 4);
                const size_t dotObj = modelSource.rfind(".obj");
                const bool isObj = dotObj != std::string::npos && modelSource.size() - dotObj == 4;
                if (isGltf || isObj) {
                    // Mesh sources (glTF/GLB/OBJ) are IMPORT-ONLY: the
                    // editor's open of a source routes through the
                    // MeshImporter (derive beside the source) and records
                    // the .geometry; the build processes (this resolution,
                    // the cooker, the GiBaker) read artifacts ONLY. A tour
                    // still naming a source is pre-artifact — re-open the
                    // source in the editor (derive + re-save) or run
                    // ImportMeshSource.
                    const std::string m = "[References] mesh sources are "
                                          "import-only (the MeshImporter): '" +
                                          modelSource +
                                          "' — reference the derived .geometry (re-open "
                                          "the source in the editor / import it) (skipped)";
                    std::cerr << m << "\n";
                    issue(m);
                    ++warnings;
                    continue;
                }
                if (isGeometry || isLegacyMesh) {
                    // Resolve + read the .mesh (vfs or host).
                    std::string meshResolved;
                    std::optional<std::vector<uint8_t>> meshBytes;
                    if (vfs) {
                        std::string p =
                            smvk::NormalizeAssetUri(smvk::StringViewT(modelSource)).Str();
                        if (!vfs->Exists(p) && !ownerDir.empty())
                            p = smvk::vfs::Join(ownerDir, modelSource);
                        if (!vfs->Exists(p) && ownerDir != cur.baseDir)
                            p = smvk::vfs::Join(cur.baseDir, modelSource);
                        if (vfs->Exists(p)) {
                            meshResolved = p;
                            meshBytes = vfs->TryRead(p);
                        }
                    } else {
                        // HOST resolution (content-root first for RELATIVE
                        // sources — see the tour branch above for the why:
                        // the project tree owns "content/..." sources; the
                        // CWD-first order bound the tool's own synced
                        // content/ copy and shipped a stale, meshlet-less
                        // scene in every tour pak).
                        std::filesystem::path hp;
                        std::error_code ec;
                        if (!contentRoot.empty() &&
                            std::filesystem::path(modelSource).is_relative()) {
                            const std::filesystem::path cr =
                                std::filesystem::path(contentRoot) / modelSource;
                            if (std::filesystem::exists(cr, ec))
                                hp = cr;
                        }
                        if (hp.empty()) {
                            hp = std::filesystem::path(ownerDir) / modelSource;
                            if (!std::filesystem::exists(hp, ec) && ownerDir != cur.baseDir)
                                hp = std::filesystem::path(cur.baseDir) / modelSource;
                            // A prefab may use a content-relative model path. Resolve
                            // it from the project before falling back to the process cwd.
                            if (!std::filesystem::exists(hp, ec) && !contentRoot.empty() &&
                                std::filesystem::path(modelSource).is_relative())
                                hp = std::filesystem::path(contentRoot) / "content" / modelSource;
                            if (!std::filesystem::exists(hp, ec))
                                hp = modelSource;
                        }
                        if (std::filesystem::exists(hp, ec)) {
                            meshResolved = hp.generic_string();
                            meshBytes = ReadHostBytes(hp);
                        }
                    }
                    if (meshBytes && !meshBytes->empty()) {
                        std::string meshErr;
                        if (smvk::assets::LoadMeshAssetBytes(
                                meshBytes->data(), meshBytes->size(), parsedAsset, meshErr)) {
                            meshLoaded = true;
                            resolved = meshResolved;
                            baseDir = baseDirOf(meshResolved);
                            ok = true;
                            auto inserted = meshAssetCache.emplace(
                                meshKey,
                                MeshAssetCacheEntry{std::move(parsedAsset), {}, resolved, baseDir});
                            cachedMesh = &inserted.first->second;
                            ++geometryCacheMisses;
                        }
                    }
                    // PARTITIONED-FAMILY detection (P1): the logical .geometry
                    // is ABSENT (only <stem>_partN.geometry files exist beside
                    // a <stem>.usd.meta manifest). Detect via the manifest
                    // sidecar; the parts build into SEPARATE clusters below.
                    if (!meshLoaded && meshResolved.empty() && isGeometry && outPartPages) {
                        if (auto fam = loadFamilyManifest(modelSource)) {
                            partitionManifest = std::move(fam->first);
                            const std::string famDir = fam->second;
                            if (smvk::assets::IsPartitionedFamily(partitionManifest)) {
                                partFiles = smvk::assets::GeometryPartFiles(partitionManifest);
                                if (!partFiles.empty()) {
                                    partitioned = true;
                                    partitionDir = famDir;
                                    // The district dir stands in for the (absent)
                                    // .geometry: the cycle guard + resolved-source
                                    // record stay unique per district.
                                    resolved = partitionDir;
                                    baseDir = partitionDir;
                                    ok = true;
                                    noteResolved(partitionDir);
                                }
                            }
                        }
                    }
                    if (!meshLoaded && !partitioned) {
                        // LOUD skip — never a glTF fallback (the glTF is
                        // import-only; see the header note above): a
                        // missing/corrupt .geometry means the source was
                        // never imported (or the derivation half-wrote):
                        // re-import it (the editor's open / the asset
                        // browser / ImportMeshSource).
                        const std::string m = "[References] .geometry "
                                              "artifact '" +
                                              meshResolved +
                                              "' missing or "
                                              "unparseable — re-import the source (the "
                                              "MeshImporter) (skipped)";
                        std::cerr << m << "\n";
                        issue(m);
                        ++warnings;
                        continue;
                    }
                } else {
                    // Not a .geometry/.mesh and not a .gltf (checked
                    // above): an unknown source kind — loud skip.
                    const std::string m = "[References] unknown source '" + modelSource +
                                          "' (want the derived .geometry "
                                          "artifact) (skipped)";
                    std::cerr << m << "\n";
                    issue(m);
                    ++warnings;
                    continue;
                }
            }
            if (!ok) {
                const std::string m = "[References] cannot resolve '" + modelSource + "' (skipped)";
                std::cerr << m << "\n";
                issue(m);
                ++warnings;
                continue;
            }
            // Cycle guard: never re-enter a source already on this chain.
            // (NormalizeAssetUri is empty for absolute host paths — fall
            // back to the resolved path so the chain key stays unique.)
            const std::string norm = [&]() {
                const smvk::StringViewT n = smvk::NormalizeAssetUri(smvk::StringViewT(resolved));
                return (!n.empty()) ? n.Str() : resolved;
            }();
            if (std::find(cur.chain.begin(), cur.chain.end(), norm) != cur.chain.end()) {
                std::cerr << "[References] cycle '" << resolved << "' (skipped)\n";
                ++warnings;
                continue;
            }
            // Record the canonical model path the raw source bound to.
            // (The raw tour string shows in the panel; this is the
            // resolved sibling for path-solver/symlink users.)
            noteResolved(resolved);
            // ROOT references (the scene's own source, reference #0 in
            // the definition doc): inlined DIRECTLY under the scene
            // root — no placeholder, no namespace (Maya: the master
            // file's own contents carry no prefix). WorldPage ids match
            // a direct source import exactly, so editor and cook
            // builds are identical by construction.
            // Flat offline grids use identical source hierarchies. Preallocate
            // the scene's node streams once rather than repeatedly growing
            // independent arrays for every reference. Leave command-created
            // nodes to normal capacity growth.
            if (!preallocatedFlatScene && cluster.IsOfflineMode() && cur.depth == 0 && meshLoaded &&
                cachedMesh && doc.references.size() >= 1024) {
                preallocatedFlatScene = true;
                const bool sameSource =
                    std::all_of(doc.references.begin(), doc.references.end(), [&](const auto& ref) {
                        return ref.source == modelSource;
                    });
                if (sameSource && !cachedMesh->asset.nodes.empty()) {
                    const size_t perRef = cachedMesh->asset.nodes.size(); // + placeholder - root
                    const size_t count = doc.references.size();
                    const size_t maxSlots = size_t(::tour::kNodeSlotCountMax - 1);
                    if (count <= maxSlots / perRef) {
                        const size_t wanted = cluster.m_hierarchy.hierarchy.size() + count * perRef;
                        if (wanted < ::tour::kNodeSlotCountMax &&
                            (!cluster.m_hierarchy.nodeSlotBudget ||
                             wanted <= cluster.m_hierarchy.nodeSlotBudget))
                            cluster.m_hierarchy.ReserveNodeCapacity(wanted);
                    }
                }
            }
            // Placeholder group node under the recorded parent (level-space
            // parent resolved to owner space above). Root references
            // anchor at the scene root instead (ph stays 0 — the
            // subtree offset math below keeps working). A PARTITIONED
            // reference builds its parts into separate clusters, so its
            // placeholder + transform move to each part cluster's root.
            int ph = 0;                          // root anchor: the scene root node
            uint32_t instanceIndex = UINT32_MAX; // filled for `-instance` references
            bool skipSubtree = false;            // non-prototype placement: reuse the shared range
            std::string name =
                r.name.empty() ? std::filesystem::path(resolved).stem().string() : r.name;
            if (!isRoot) {
                if (!partitioned) {
                    ph = placeholder(name);
                    // Hierarchical (sub-hierarchy) instance: record the
                    // placement + shared range. The FIRST placement of a source
                    // is the prototype (its subtree is built below); later
                    // placements reuse that range and skip the inlined subtree.
                    if (r.instance) {
                        instanceIndex = static_cast<uint32_t>(cluster.hierarchyInstances.size());
                        const auto proto = instancePrototype.find(resolved);
                        if (proto == instancePrototype.end()) {
                            cluster.hierarchyInstances.push_back({static_cast<uint32_t>(ph) + 1u,
                                                                  0u,
                                                                  r.translate,
                                                                  r.rotate,
                                                                  r.scale});
                        } else {
                            cluster.hierarchyInstances.push_back({proto->second.first,
                                                                  proto->second.second,
                                                                  r.translate,
                                                                  r.rotate,
                                                                  r.scale});
                            skipSubtree = true;
                        }
                    }
                }
            }
            // Pool bases for .tour replay (captured before the subtree
            // lands; the subtree's own tour ids translate by these).
            const uint32_t matBaseBefore = cluster.materials.numObjects();
            // Import the referenced scene beneath the placeholder:
            // the ARTIFACT (.geometry) build — the ONLY path (the
            // glTF import fallback is gone: glTF is import-only, see
            // the resolution head). A build failure is a LOUD skip.
            bool builtFromMesh = false;
            if (!skipSubtree && meshLoaded) {
                assert(cachedMesh);
                const smvk::assets::MeshAsset& meshAsset = cachedMesh->asset;
                smvk::assets::AssetManifest& meshManifest = cachedMesh->manifest;
                // The manifest (the .material file table) sits beside
                // the sibling glTF: <stem>.gltf.meta.
                if (!cachedMesh->manifestLoaded) {
                    std::string stem = fileNameOf(resolved);
                    // Strip the data-blob extension (".geometry"; the
                    // legacy ".mesh" too) to the derivation stem.
                    const size_t mdot = stem.rfind(".geometry");
                    const size_t mdotLegacy = stem.rfind(".mesh");
                    if (mdot != std::string::npos)
                        stem = stem.substr(0, mdot);
                    else if (mdotLegacy != std::string::npos)
                        stem = stem.substr(0, mdotLegacy);
                    const std::string meshDir = baseDirOf(resolved);
                    // The manifest is the SOURCE's identity ledger
                    // (<stem>.<ext>.meta); the resolution only knows the
                    // .geometry stem, so try the known source extensions
                    // (USD first, then glTF/GLB/OBJ).
                    static const char* kMetaExts[] = {
                        ".usd", ".usda", ".usdc", ".usdz", ".gltf", ".glb", ".obj"};
                    std::optional<std::vector<uint8_t>> metaBytes;
                    for (const char* ext : kMetaExts) {
                        const std::string metaRel = stem + ext + ".meta";
                        if (vfs) {
                            const std::string mp = smvk::vfs::Join(meshDir, metaRel);
                            if (vfs->Exists(mp)) {
                                metaBytes = vfs->TryRead(mp);
                                break;
                            }
                        } else {
                            metaBytes = ReadHostBytes(std::filesystem::path(meshDir) / metaRel);
                            if (metaBytes)
                                break;
                        }
                    }
                    if (metaBytes && !metaBytes->empty()) {
                        std::string merr;
                        smvk::assets::LoadAssetManifestText(
                            std::string(metaBytes->begin(), metaBytes->end()), meshManifest, merr);
                    }
                    cachedMesh->manifestLoaded = true;
                }
                // readSibling: .material files beside the .mesh (host
                // or vfs); the texture source mirrors the importer's.
                auto readSibling =
                    [&](const std::string& file) -> std::optional<std::vector<uint8_t>> {
                    if (vfs) {
                        const std::string p = smvk::vfs::Join(smvk::vfs::BaseDir(resolved), file);
                        if (vfs->Exists(p))
                            return vfs->TryRead(p);
                        return std::nullopt;
                    }
                    return ReadHostBytes(std::filesystem::path(resolved).parent_path() / file);
                };
                // Source reader is immutable and shared across placements.
                // Avoid constructing N identical texture-source adapters.
                if (!cachedMesh->textureSource) {
                    if (vfs)
                        cachedMesh->textureSource =
                            std::make_shared<VfsTextureSource>(vfs, baseDir);
                    else
                        cachedMesh->textureSource =
                            std::make_shared<HostTextureSource>(std::filesystem::path(baseDir));
                }
                const auto& texSrc = cachedMesh->textureSource;
                // GUID lookup can replace the recorded URI with an absolute
                // filename. Recover the logical project URI after a move so
                // registry consumers (including spline layers) see the same
                // mesh identity in the live editor and the cooked scene.
                std::string meshBaseUri = modelSource;
                if (std::filesystem::path(modelSource).is_absolute() && !contentRoot.empty()) {
                    auto rel = std::filesystem::path(modelSource)
                                   .lexically_normal()
                                   .lexically_relative(
                                       std::filesystem::path(contentRoot).lexically_normal());
                    if (!rel.empty() && *rel.begin() != "..")
                        meshBaseUri = rel.generic_string();
                }
                // SPILL BUDGET: by default a NON-ROOT unsplit reference becomes its
                // OWN bounded cluster (a separate streaming page) instead of
                // merging into the main cluster. The island's districts and
                // terrain sections are distinct streaming units — the old
                // "spill only when the main cluster nears Pool::kMaxSize"
                // rule merged the first few sections into the ROOT page, so
                // they loaded/unloaded with map_ruins as one blob. Reused
                // (instanced) references add no meshes and never spill.
                const bool reuse = builtMeshCache.find(resolved) != builtMeshCache.end();
                // A shared exterior may span the whole map and must remain
                // visible outside the scene streamer's admission radius.
                // An instance range is local to the page holding its reference
                // anchor. Spilling its first occurrence would leave an empty
                // prototype in that page and invalidate every later copy.
                const bool spillToOwnPage =
                    outPartPages && !reuse && !isRoot && !r.resident && !r.instance;
                if (spillToOwnPage) {
                    // Build this UNSplit reference into its OWN bounded cluster
                    // and register it beside the main cluster (the authoring
                    // layer stays agnostic; the runtime world fold covers every
                    // cluster). The reference frame anchors the own root.
                    auto ownCluster = std::make_unique<tour::WorldPage>(nullptr);
                    ownCluster->SetOfflineMode(true);
                    ownCluster->m_hierarchy.namesStripped = cluster.m_hierarchy.namesStripped;
                    addNode(ownCluster->m_hierarchy, -1, 0);
                    ownCluster->m_hierarchy.localTransform[0] = refTransform;
                    const size_t built = BuildFromMeshAsset(*ownCluster,
                                                            streamer,
                                                            meshAsset,
                                                            meshManifest,
                                                            meshBaseUri,
                                                            0 /* ph = own root */,
                                                            texSrc,
                                                            autoKtx,
                                                            artifactCache,
                                                            readSibling,
                                                            nullptr /* no cross-cluster reuse */,
                                                            resolved);
                    if (built > 0) {
                        builtFromMesh = true;
                        createdReferenceNodes += built;
                        ::tour::RebuildStaticCache(ownCluster->m_hierarchy);
                        ::tour::recalculateGlobalTransforms(ownCluster->m_hierarchy);
                        if (outPartPages)
                            outPartPages->push_back(std::move(ownCluster));
                        if (outPartSceneNames)
                            outPartSceneNames->push_back(name);
                    }
                } else {
                    const size_t built = BuildFromMeshAsset(cluster,
                                                            streamer,
                                                            meshAsset,
                                                            meshManifest,
                                                            meshBaseUri,
                                                            ph,
                                                            texSrc,
                                                            autoKtx,
                                                            artifactCache,
                                                            readSibling,
                                                            &builtMeshCache,
                                                            resolved);
                    if (built > 0) {
                        builtFromMesh = true;
                        createdReferenceNodes += built;
                    }
                }
            } else if (partitioned) {
                // PARTITIONED-FAMILY build (P1): each part imports into its OWN
                // bounded cluster (the per-cluster mesh bound is a hard
                // invariant). The parts share the family manifest (materials)
                // and the district's texture/material sidecars; the caller
                // serializes/registers them beside the main cluster.
                const std::string relPartDir =
                    std::filesystem::path(modelSource).parent_path().generic_string();
                std::shared_ptr<SourceSceneImporter::TextureSource> texSrc;
                if (vfs)
                    texSrc = std::make_shared<VfsTextureSource>(vfs, partitionDir);
                else
                    texSrc =
                        std::make_shared<HostTextureSource>(std::filesystem::path(partitionDir));
                auto readSibling =
                    [&](const std::string& file) -> std::optional<std::vector<uint8_t>> {
                    if (vfs) {
                        const std::string p = smvk::vfs::Join(partitionDir, file);
                        if (vfs->Exists(p))
                            return vfs->TryRead(p);
                        return std::nullopt;
                    }
                    return ReadHostBytes(std::filesystem::path(partitionDir) / file);
                };
                bool anyPartBuilt = false;
                for (size_t pi = 0; pi < partFiles.size(); ++pi) {
                    const std::string& partFile = partFiles[pi];
                    std::optional<std::vector<uint8_t>> partBytes;
                    std::string partResolved;
                    if (vfs) {
                        const std::string p = smvk::vfs::Join(partitionDir, partFile);
                        if (vfs->Exists(p)) {
                            partBytes = vfs->TryRead(p);
                            partResolved = p;
                        }
                    } else {
                        std::filesystem::path hp = std::filesystem::path(partitionDir) / partFile;
                        partBytes = ReadHostBytes(hp);
                        if (partBytes)
                            partResolved = hp.generic_string();
                    }
                    if (!partBytes || partBytes->empty()) {
                        const std::string m =
                            "[References] partitioned part '" + partFile + "' missing (skipped)";
                        std::cerr << m << "\n";
                        issue(m);
                        ++warnings;
                        continue;
                    }
                    smvk::assets::MeshAsset partAsset;
                    std::string partErr;
                    if (!smvk::assets::LoadMeshAssetBytes(
                            partBytes->data(), partBytes->size(), partAsset, partErr)) {
                        const std::string m = "[References] partitioned part '" + partFile +
                                              "' unparseable: " + partErr + " (skipped)";
                        std::cerr << m << "\n";
                        issue(m);
                        ++warnings;
                        continue;
                    }
                    auto partCluster = std::make_unique<tour::WorldPage>(nullptr);
                    partCluster->SetOfflineMode(true);
                    partCluster->m_hierarchy.namesStripped = cluster.m_hierarchy.namesStripped;
                    addNode(partCluster->m_hierarchy, -1, 0); // part scene root
                    // The reference frame (identity for root references)
                    // anchors the part's whole subtree.
                    partCluster->m_hierarchy.localTransform[0] = refTransform;
                    const std::string partBaseUri =
                        (relPartDir.empty() ? partFile : relPartDir + "/" + partFile);
                    const size_t built = BuildFromMeshAsset(*partCluster,
                                                            streamer,
                                                            partAsset,
                                                            partitionManifest,
                                                            partBaseUri,
                                                            0 /* ph = part root */,
                                                            texSrc,
                                                            autoKtx,
                                                            artifactCache,
                                                            readSibling,
                                                            nullptr /* no cross-part reuse */,
                                                            partResolved);
                    if (built == 0) {
                        const std::string m = "[References] partitioned part '" + partFile +
                                              "' built 0 nodes (skipped)";
                        std::cerr << m << "\n";
                        issue(m);
                        ++warnings;
                        continue;
                    }
                    anyPartBuilt = true;
                    createdReferenceNodes += built;
                    // Finalize like the main cluster's tail pass.
                    ::tour::RebuildStaticCache(partCluster->m_hierarchy);
                    ::tour::recalculateGlobalTransforms(partCluster->m_hierarchy);
                    if (outPartPages)
                        outPartPages->push_back(std::move(partCluster));
                    if (outPartSceneNames)
                        outPartSceneNames->push_back(name + "_part" + std::to_string(pi));
                }
                builtFromMesh = anyPartBuilt;
            }
            if (!builtFromMesh && !skipSubtree) {
                // The ONLY path is the artifact build (above): a zero node
                // count means the .geometry parsed but built nothing
                // (degenerate geometry / empty pool / heap full) — LOUD,
                // never a glTF fallback (the glTF import here is GONE: the
                // MeshImporter owns glTF parsing, asset_export.cpp).
                const std::string m = "[References] .geometry artifact '" + resolved +
                                      "' built 0 nodes — degenerate/empty "
                                      "(re-import the source, the MeshImporter) (skipped)";
                std::cerr << m << "\n";
                issue(m);
                ++warnings;
                continue;
            }
            // Id offsets for .tour replay: the import above is
            // deterministic (same traversal as the referenced scene's own
            // import), so its cluster ids land at base + id; materials
            // append in first-use order the same way. The replay's
            // name verification warns if the bake ever drifts.
            // A reference -root page reserves slot zero for the synthetic
            // root. A source -p document addresses the first imported node as 0.
            const uint32_t pageBase = uint32_t(ph) + 1 - prefab.firstLocalNode;
            const uint32_t matBase = matBaseBefore;
            if (haveRefTour && !r.local && layout && !cur.depth && !partitioned && !skipSubtree) {
                prefab.localEdits = tour::LocalSourceEdits(refTour);
                prefab.firstNode = uint32_t(ph) + 1;
                prefab.nodeEnd = cursor().nodes;
                layout->prefabs[index] = prefab;
            }
            if (haveRefTour && (!refTour.commands.empty() || !refTour.overrides.empty())) {
                tour::Doc sub;
                sub.commands.reserve(refTour.commands.size());
                for (const auto& c : refTour.commands) {
                    tour::Command t = c;
                    // A scene-local identity must never resolve to the first
                    // instance in another subtree. Creation ordinals are
                    // relative to this replay and are not page addresses.
                    if (!t.uuid.empty())
                        t.uuid = tour::PrefabNodeUuid(prefab.scope, t.uuid);
                    if (t.parentRef.size() == 32 &&
                        t.parentRef.find_first_not_of("0123456789abcdefABCDEF") ==
                            std::string::npos)
                        t.parentRef = tour::PrefabNodeUuid(prefab.scope, t.parentRef);
                    if (!(t.node & tour::kCreateRefFamilyMask))
                        t.node += pageBase;
                    if (t.verb == tour::Verb::Parent && !(t.node2 & tour::kCreateRefFamilyMask))
                        t.node2 += pageBase;
                    // NOTE: CreateLight.node2 is the shadow bit, not a
                    // node — only .node (the parent) shifts.
                    if (t.verb == tour::Verb::AssignMaterial || t.verb == tour::Verb::SetMatAttr)
                        t.material += matBase;
                    // Layer references are also material pool indices. Preserve
                    // -1 (base layer) and w (the layer count).
                    if (t.verb == tour::Verb::SetMatAttr && t.text == "layers")
                        for (int k = 0; k < 3; ++k)
                            if (t.vec4[k] >= 0)
                                t.vec4[k] += float(matBase);
                    sub.commands.push_back(std::move(t));
                }
                sub.overrides.reserve(refTour.overrides.size());
                for (const auto& o : refTour.overrides) {
                    tour::OverrideRule rule = o;
                    if (rule.attr == tour::OverrideAttr::Material)
                        rule.material += matBase;
                    sub.overrides.push_back(std::move(rule));
                }
                // Non-strict replay: a failing command is reported and
                // skipped, never aborting the rest (a partially-broken
                // reference keeps its geometry + every valid edit).
                std::vector<std::string> replayWarns;
                std::string replayErr;
                if (!tour::ApplyTourToCluster(cluster, sub, &replayWarns, &replayErr, false)) {
                    const std::string m = "[References] tour replay failed for '" + resolved +
                                          "': " + replayErr + " (geometry kept)";
                    std::cerr << m << "\n";
                    issue(m);
                    ++warnings;
                }
                for (const std::string& w : replayWarns) {
                    const std::string m = "[References] '" + resolved + "': " + w;
                    std::cerr << m << "\n";
                    issue(m);
                    ++warnings;
                }
            }
            // Reference namespace (Maya): every node below the placeholder
            // takes '<chain><refName>:' so the master's overrides can target
            // a single reference with one name regex ('ns:.*'). The ROOT
            // namespace is the master tour itself (its own nodes carry no
            // prefix — root references skip this pass entirely). Nested
            // references queue with the extended chain, so their nodes read
            // 'outer:inner:name'. Runs AFTER the source tour's replay: its
            // verify-names and its own wide overrides matched the
            // un-prefixed names.
            if (!isRoot && !partitioned && !cluster.m_hierarchy.namesStripped) {
                const std::string ns =
                    cur.nsPrefix + (r.nameSpace.empty() ? name : r.nameSpace) + ":";
                std::vector<uint32_t> stack;
                for (int ch = cluster.m_hierarchy.hierarchy[size_t(ph)].firstChild; ch >= 0;
                     ch = cluster.m_hierarchy.hierarchy[size_t(ch)].nextSibling)
                    stack.push_back(uint32_t(ch));
                while (!stack.empty()) {
                    const uint32_t v = stack.back();
                    stack.pop_back();
                    const std::string nm = ::tour::getNodeName(cluster.m_hierarchy, int(v));
                    if (!nm.empty())
                        ::tour::setNodeName(cluster.m_hierarchy, int(v), ns + nm, /*dedupe=*/false);
                    for (int ch = cluster.m_hierarchy.hierarchy[v].firstChild; ch >= 0;
                         ch = cluster.m_hierarchy.hierarchy[size_t(ch)].nextSibling)
                        stack.push_back(uint32_t(ch));
                }
                // NOTE: the disabled flag NEVER touches the import here —
                // the runtime world build excludes hidden nodes from its
                // draw list at resolve time, so an import-side hide would
                // permanently drop the reference's meshes (invisible AND
                // un-restorable on re-enable). The EDITOR applies the
                // disabled-hide on the resolved world instead (its passes
                // filter visibility per frame, so toggling is instant).
            }
            if (instanceIndex != UINT32_MAX) {
                if (skipSubtree) {
                    // Non-prototype placement: the shared range + count were
                    // copied from the prototype (see the record above); the
                    // inlined subtree was skipped.
                } else {
                    // Prototype: fill the shared sub-hierarchy's node count now
                    // that the subtree has landed, and publish it so later
                    // placements of this source reuse the range.
                    const uint32_t nodeCountNow =
                        static_cast<uint32_t>(cluster.m_hierarchy.hierarchy.size());
                    const uint32_t count = nodeCountNow > static_cast<uint32_t>(ph) + 1u
                                               ? nodeCountNow - static_cast<uint32_t>(ph) - 1u
                                               : 0u;
                    cluster.hierarchyInstances[instanceIndex].hierarchyCount = count;
                    instancePrototype[resolved] = {static_cast<uint32_t>(ph) + 1u, count};
                }
            }
            ++applied;
            if (layout)
                layout->record(key, resolved, first, cursor());
            ++successfulReferences;
            // Nesting: follow further references with the subtree's
            // offset. .tour sources carry their own doc; .gltf sources
            // use the sibling <stem>.tour (existing behavior — its
            // commands stay ignored, only its references are followed).
            // ROOT references skip the sibling lookup: their sibling
            // tour IS the master doc being applied (self-cycle).
            // A non-prototype placement (skipSubtree) has no inlined subtree
            // and its source's nested references were already followed by the
            // prototype, so it must not re-queue them.
            if (!skipSubtree) {
                const tour::Doc* nestedDoc = nullptr;
                tour::Doc siblingTour;
                if (haveRefTour) {
                    nestedDoc = &refTour;
                } else if (!isRoot && !partitioned) {
                    const std::string tourPath =
                        ReferenceTourPathFor(std::filesystem::path(resolved));
                    std::string tourText;
                    if (ReadTourTextAt(tourPath, vfs, tourText)) {
                        std::string err;
                        if (tour::LoadTourFromString(tourText, siblingTour, err) &&
                            !siblingTour.references.empty()) {
                            nestedDoc = &siblingTour;
                        } else if (!err.empty()) {
                            std::cerr << "[References] sibling tour parse failed '" << tourPath
                                      << "': " << err << "\n";
                        }
                    }
                }
                if (nestedDoc && !nestedDoc->references.empty()) {
                    Level next{};
                    next.doc = *nestedDoc;
                    next.baseDir = haveRefTour ? refTourDir : baseDir;
                    next.chain = cur.chain;
                    next.chain.push_back(norm);
                    // Root references never extend the namespace chain (the
                    // master's own contents stay unprefixed at every depth).
                    next.nsPrefix =
                        isRoot ? cur.nsPrefix
                               : cur.nsPrefix + (r.nameSpace.empty() ? name : r.nameSpace) + ":";
                    next.key = key;
                    next.depth = cur.depth + 1;
                    next.nodeBase = pageBase;
                    next.scope = prefab.scope.empty() ? cur.scope : prefab.scope;
                    queue.push_back(std::move(next));
                }
            }
        }
    }
    if (layout)
        layout->finish(cursor());
    if (applied != 0 || (layout && layout->partial())) {
        if (successfulReferences > 1)
            std::cout << "[References] bound " << successfulReferences << " reference(s), "
                      << meshAssetCache.size() << " distinct geometry artifact(s), "
                      << createdReferenceNodes << " imported nodes, geometry cache "
                      << geometryCacheHits << " hit(s)/" << geometryCacheMisses << " load(s)\n";
        ::tour::RebuildStaticCache(cluster.m_hierarchy);
        ::tour::markAsChanged(cluster.m_hierarchy, 0);
        ::tour::recalculateGlobalTransforms(cluster.m_hierarchy);
        if (cluster.ctx_)
            cluster.ctx_->FlushUploads();
    }
    return applied;
}
