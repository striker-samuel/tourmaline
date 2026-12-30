// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// import.exe - THE raw-source -> engine-format converter (the asset
// creation). POSITIONAL grammar:
//
//   import.exe <input> [--meshlets on|off] [--lods on|off]
//       [--lod-ratios 0.75,0.5,0.3,0.15] [--lod-error 0.01]
//       [--shader-lods on|off] [--force] [--help]
//
// Dispatch by extension (ONE raw-import place — the editor's open/drop
// runs the same calls):
//   .glb/.gltf/.obj/.usd (USD optional)
//               parse + derive in ONE call (the MeshImporter:
//               source_import's ImportMeshSource — glTF/GLB through
//               tinygltf, OBJ through the tinyobjloader adapter, both
//               behind LoadModelFromSourceFile): the Tourmaline
//               artifact family lands next to the source -
//     <stem>.geometry            the scene blob (hierarchy + SoA streams)
//     <stem>.mat<idx>_<name>.material (one per source material)
//     <stem>.anim<idx>_<name>.anim   (one per animation; glTF only)
//     <stem>.<srcext>.meta       the manifest (stable GUIDs)
//     + for .glb/data-uri sources: embedded images EXTRACTED beside
//       the source as <stem>_<srcext>_img<N>.<ext> sidecar files
//   .png/.jpg/.jpeg/.tga/.bmp/.ktx2
//               single-image import (ImportTextureSource, the editor's
//               CreateTextureAsset parity): <stem>.texture beside the
//               source (import settings + source ref; deterministic
//               content guid). Never overwrites an existing .texture
//               (settings live there) — --force recreates (settings reset).
// Identity is DETERMINISTIC (SourceAssetGuid / content digests): a
// from-zero re-import reproduces byte-identical artifacts.
//
// The DERIVE settings mirror the editor's env pins
// (TOURMALINE_EDITOR_MESHLETS/LODS/SHADERLODS - see DeriveConfig).
// Default: derive-if-stale (MeshArtifactStale: missing artifacts or a
// changed source SET re-derives — .gltf + .bin + referenced images,
// not just the .gltf; a fresh import is a no-op when current).
// --force always re-derives.
//
// The SECOND half of the content pipeline is cook.exe (tools/cook):
// it consumes the ALREADY-PROCESSED artifacts + a VFS root and runs
// the artifact transforms (LOD/meshlet cook) + the transport bakes
// (cubemaps, lightmaps, convex volumes), writing back beside the
// sources. pak.exe (tools/pak_cooker) assembles the .pak from those
// (pure serialization + embed + verify). Raw sources NEVER cook -
// this is the clean split: ONE raw-import place (this tool / the
// editor's MeshImporter), ONE artifact-consumer place.

#include <Engine/Asset/shape_asset.h>
#include <Engine/Utils/staged_output.h>
#include <fstream>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "raster_impostor.h"
#include <source_import/asset_export.h>
#include <source_import/source_formats.h>

namespace {

bool ParseOnOff(const std::string& v) {
    return v == "on" || v == "1" || v == "true";
}

bool ParseFraction(std::string_view token, float& value) {
    if (token.empty())
        return false;
    const auto end = token.data() + token.size();
    const auto result = std::from_chars(token.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end && value >= 0.f && value <= 1.f;
}

bool ParseRatios(std::string_view csv, std::vector<float>& ratios) {
    ratios.clear();
    float previous = 1.f;
    for (;;) {
        const auto comma = csv.find(',');
        float ratio;
        if (!ParseFraction(csv.substr(0, comma), ratio) || ratio <= 0.f || ratio >= previous)
            return false;
        ratios.push_back(ratio);
        if (comma == std::string_view::npos)
            return true;
        previous = ratio;
        csv.remove_prefix(comma + 1);
    }
}

int ExportShape(const std::filesystem::path& input, const std::filesystem::path& output) {
    std::ifstream in(input, std::ios::binary);
    std::string text, obj, error;
    if (!in || input.extension() != ".shape" || output.extension() != ".obj") {
        std::cerr << "Expected a readable .shape file and an .obj destination\n";
        return 1;
    }
    text.assign(std::istreambuf_iterator<char>(in), {});
    tour::ShapeAsset shape;
    if (in.bad() || !tour::ParseShapeAsset(text, shape, error) ||
        !tour::ShapeToObj(shape, obj, error)) {
        std::cerr << input << ": " << error << '\n';
        return 1;
    }
    tour::io::StagedOutput staged(output);
    if (!staged.WriteAndPublish(obj.data(), obj.size(), error)) {
        std::cerr << error << '\n';
        return 1;
    }
    return 0;
}

void Usage() {
    std::cout << "import.exe --export-obj <input.shape> <output.obj>\n"
              << "import.exe <input> [--meshlets on|off] [--lods on|off]\n"
              << "    [--lod-ratios 0.75,0.5,0.3,0.15] [--lod-error 0.01]\n"
              << "    [--meshlet-split-factor 2.0] [--meshlet-min-tris 24]\n"
              << "    [--shader-lods on|off] [--impostor on|off]\n"
              << "    [--raster-impostor octahedral|off] [--raster-impostor-res 96]\n"
              << "    [--raster-impostor-count N] (first N meshes, defaults to all)\n"
              << "    --impostor controls the independent ray-tracing proxy.\n"
              << "    [--box-proxy on|off] [--impostor-res 64] [--force]\n"
              << "  (the raw-source -> engine-format converter:\n"
              << "   .glb/.gltf/.obj derives the .geometry + .material/.anim\n"
              << "   + .meta artifact family next to the source - the SAME\n"
              << "   import the editor's open/drop runs; deterministic GUIDs,\n"
              << "   byte-identical from-zero re-imports.\n"
              << "   .png/.jpg/.jpeg/.tga/.bmp/.ktx2 writes <stem>.texture\n"
              << "   beside the source (editor parity; never overwrites -\n"
              << "   --force recreates and resets its settings).\n"
              << "   Default derive-if-stale; --force always re-derives. Bake\n"
              << "   the artifacts with cook.exe, assemble with pak.exe.)\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "--export-obj") {
        if (argc != 4) {
            Usage();
            return 64;
        }
        return ExportShape(argv[2], argv[3]);
    }
    std::string input;
    bool force = false;
    bool raster = false;
    unsigned rasterResolution = 96, rasterCount = 0;
    smvk::assets::DeriveConfig config{};
    bool seenFlag = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto need = [&](std::string& dst) {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << a << std::endl;
                return false;
            }
            dst = argv[++i];
            return true;
        };
        auto number = [&](const std::string& value, auto& out) {
            const char* end = value.data() + value.size();
            const auto result = std::from_chars(value.data(), end, out);
            if (result.ec == std::errc{} && result.ptr == end && std::isfinite(out))
                return true;
            std::cerr << "Invalid number for " << a << ": " << value << std::endl;
            return false;
        };
        const bool isFlag = a.size() >= 2 && a[0] == '-' && a[1] == '-';
        if (!isFlag) {
            if (seenFlag || !input.empty()) {
                std::cerr << "Multiple inputs / artifact after flags: '" << a
                          << "' (import.exe takes ONE input - the settings"
                             " are flags)"
                          << std::endl;
                return 1;
            }
            input = a;
            continue;
        }
        seenFlag = true;
        if (a == "--meshlets") {
            std::string v;
            if (!need(v))
                return 1;
            config.meshlets = ParseOnOff(v);
        } else if (a == "--meshlet-split-factor") {
            std::string v;
            if (!need(v))
                return 1;
            if (!number(v, config.meshletSplitFactor))
                return 1;
        } else if (a == "--meshlet-min-tris") {
            std::string v;
            if (!need(v))
                return 1;
            if (!number(v, config.meshletMinTris))
                return 1;
        } else if (a == "--lods") {
            std::string v;
            if (!need(v))
                return 1;
            config.lods = ParseOnOff(v);
        } else if (a == "--lod-ratios") {
            std::string v;
            if (!need(v) || !ParseRatios(v, config.lodRatios)) {
                std::cerr << "Expected strictly decreasing LOD ratios between 0 and 1\n";
                return 1;
            }
        } else if (a == "--lod-error") {
            std::string v;
            if (!need(v) || !ParseFraction(v, config.lodTargetError)) {
                std::cerr << "Expected a relative LOD error in [0,1]\n";
                return 1;
            }
        } else if (a == "--shader-lods") {
            std::string v;
            if (!need(v))
                return 1;
            config.shaderLods = ParseOnOff(v);
        } else if (a == "--raster-impostor") {
            std::string v;
            if (!need(v) || (v != "octahedral" && v != "off")) {
                Usage();
                return 1;
            }
            raster = v == "octahedral";
        } else if (a == "--raster-impostor-res" || a == "--raster-impostor-count") {
            std::string v;
            if (!need(v))
                return 1;
            const bool res = a == "--raster-impostor-res";
            auto& target = res ? rasterResolution : rasterCount;
            const auto parsed = std::from_chars(v.data(), v.data() + v.size(), target);
            if (parsed.ec != std::errc{} || parsed.ptr != v.data() + v.size() ||
                (res ? target < 32 || target > 256 : target < 1 || target > 16)) {
                std::cerr << "Expected 32..256 pixels or 1..16 prototypes\n";
                return 1;
            }
        } else if (a == "--impostor") {
            std::string v;
            if (!need(v))
                return 1;
            config.impostorProxy = ParseOnOff(v);
        } else if (a == "--box-proxy") {
            std::string v;
            if (!need(v))
                return 1;
            config.boxProxyLod = ParseOnOff(v);
        } else if (a == "--impostor-res") {
            std::string v;
            if (!need(v))
                return 1;
            if (!number(v, config.impostorResolution))
                return 1;
        } else if (a == "--force") {
            force = true;
        } else if (a == "--help" || a == "-h") {
            Usage();
            return 0;
        } else {
            std::cerr << "Unknown arg: " << a << std::endl;
            Usage();
            return 1;
        }
    }
    if (input.empty()) {
        std::cerr << "Required: import.exe <input> (.glb/.gltf/.obj or"
                     " .png/.jpg/.jpeg/.tga/.bmp/.ktx2)"
                  << std::endl;
        Usage();
        return 1;
    }

    // GPU Scene encodes at most sixteen levels, including the original
    // mesh and any additional shadow-only box.
    if (config.lods && config.lodRatios.size() + 1u + unsigned(config.boxProxyLod) > 16u) {
        std::cerr << "LOD chain exceeds 16 levels including the source and box proxy\n";
        return 1;
    }

    const std::filesystem::path inPath(input);
    if (!std::filesystem::exists(inPath)) {
        std::cerr << "Input not found: " << input << std::endl;
        return 1;
    }
    std::string ext = inPath.extension().string();
    for (char& c : ext)
        c = char(std::tolower((unsigned char)c));
    const bool isModel = smvk::assets::IsMeshSourceExtension(ext);
    const bool isImage = (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".tga" ||
                          ext == ".bmp" || ext == ".ktx2");
    if (!isModel && !isImage) {
        std::cerr << "Unsupported input '" << ext
                  << "' (want"
                     " .glb/.gltf/.obj or .png/.jpg/.jpeg/.tga/.bmp/.ktx2): "
                  << input << std::endl;
        return 1;
    }

    // Single-image import (editor CreateTextureAsset parity): an
    // existing .texture is never stale (settings live there; source
    // repaints flow through the loose read at cook) — --force recreates.
    if (isImage && raster) {
        std::cerr << "Raster impostors require a mesh source\n";
        return 1;
    }
    if (isImage) {
        const std::filesystem::path texGuess =
            inPath.parent_path() / (inPath.stem().string() + ".texture");
        std::error_code tec;
        if (!force && std::filesystem::is_regular_file(texGuess, tec)) {
            std::cout << "Texture asset current: '" << texGuess.generic_string()
                      << "' exists (settings live there - delete it to"
                         " re-create, or --force to reset them)\n";
            return 0;
        }
        std::string texPath;
        std::string terr;
        if (!smvk::assets::ImportTextureSource(inPath, force, texPath, &terr)) {
            std::cerr << "Import failed: " << (terr.empty() ? "unknown" : terr) << std::endl;
            return 1;
        }
        std::cout << "Imported texture: " << input << "\n"
                  << "  asset=" << texPath << "\n"
                  << (force ? "  (--force: settings reset to the defaults)\n" : "")
                  << "  reference it from materials as a .texture source\n";
        return 0;
    }

    // A DELIBERATE import always re-derives (the tool call IS the
    // intent — the derive-if-stale no-op made "fresh import" test runs
    // silently skip and left stale chain-carrying artifacts in place,
    // which every later cook then idempotence-skipped). The staleness
    // gate lives with the EDITOR's open/drop flow (MeshArtifactStale
    // via ImportMeshSource); the CLI overwrites, period. --force stays
    // accepted as a no-op (scripts keep working).
    (void)force;
    smvk::assets::AssetManifest manifest;
    smvk::assets::DeriveStats stats;
    std::string err;
    // gltfGuid "" + ledger nullptr = the from-zero/ledger flow: the
    // derivation consumes a .gltf.meta beside the source when one
    // exists (identity carries across re-imports) and otherwise mints
    // the deterministic from-zero identity (SourceAssetGuid).
    if (!smvk::assets::ImportMeshSource(inPath, "", nullptr, config, manifest, &stats, &err)) {
        std::cerr << "Import failed: " << (err.empty() ? "unknown" : err) << std::endl;
        return 1;
    }
    if (raster) {
        try {
            BakeRasterImpostors(inPath, rasterResolution, rasterCount);
        } catch (const std::exception& e) {
            std::cerr << "Raster impostor bake failed: " << e.what() << "\n";
            return 1;
        }
    }
    std::cout << "Imported: " << input << "\n"
              << "  materials=" << stats.materials << " anims=" << stats.anims
              << " geometryBlobs=" << stats.geometryBlobs << " instances=" << stats.instances
              << " lights=" << stats.lights << " cameras=" << stats.cameras
              << " nodes=" << (stats.instances + stats.lights + stats.cameras) << "\n"
              << "  impostorProxies=" << stats.impostorProxies << "\n"
              << "  (deterministic GUIDs: " << stats.newGuids
              << " new; a from-zero re-import is byte-identical)\n"
              << "  cook with: pak.exe <vfs_path> <stem>.geometry [--options]\n";
    return 0;
}
