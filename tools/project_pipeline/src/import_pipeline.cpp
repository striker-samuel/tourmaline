// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// The canonical project import (see import_pipeline.h). Flow:
//   validate -> copy the source + deps into a STAGING dir under
//   .tourmaline/ -> derive (ImportMeshSource — the single glTF-aware
//   importer, with the request's settings) -> VALIDATE the staged family
//   (round-trip + the requested preprocessing actually happened) ->
//   Install the inventoried family with rollback, then update the registry.

#include <project_pipeline/import_pipeline.h>

#include <Engine/Utils/file_update.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <set>
#include <system_error>

#include <Engine/Asset/mesh_preparation_policy.h>
#include <Engine/Asset/touranim.h>
#include <source_import/asset_export.h>
#include <source_import/gltf.h>
#include <source_import/source_formats.h>

#include "registry_detail.h"

namespace smvk::project {

namespace {

// The mesh-source gate (one shared place — see source_formats.h).
bool IsModelSource(const std::filesystem::path& p) {
    return smvk::assets::IsMeshSourceFile(p);
}

// A stage is private to one attempt. A failed import must never sweep
// another running import's files, or leave debris in the next inventory.
struct ImportStage {
    std::filesystem::path root;
    bool Create(const std::filesystem::path& parent, std::string& err) {
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::create_directories(parent, ec);
        const auto id = std::chrono::steady_clock::now().time_since_epoch().count();
        for (int i = 0; !ec && i < 16; ++i) {
            const auto dir = parent / (std::to_string(id) + "-" + std::to_string(i));
            if (fs::create_directory(dir, ec)) {
                root = dir;
                return true;
            }
        }
        err = "Cannot create import stage under " + parent.generic_string() + ": " + ec.message();
        return false;
    }
    ~ImportStage() {
        std::error_code ec;
        if (!root.empty())
            std::filesystem::remove_all(root, ec);
    }
};

bool RelativeFile(const std::filesystem::path& file) {
    return !file.empty() && !file.has_root_path() && file.has_filename() &&
           std::none_of(
               file.begin(), file.end(), [](const auto& c) { return c == ".." || c == "."; });
}

// Ownership is a positive list. An arbitrary .material or .anim beside the
// model belongs to the artist unless its exact name is in the old ledger.
std::set<std::filesystem::path> DerivedFiles(const smvk::assets::AssetManifest& ledger) {
    std::set<std::filesystem::path> files;
    for (const auto& entry : ledger.entries) {
        const std::filesystem::path file(entry.file);
        if (!RelativeFile(file) || file.has_parent_path())
            continue;
        files.insert(file);
        if (entry.kind != smvk::assets::AssetKind::Material || entry.guid.size() != 32 ||
            entry.guid.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
            continue;
        for (const char* group : {"baseColor", "normal", "emissive", "scalar"}) {
            const auto base = entry.guid + "." + group + ".packed.";
            files.insert(base + "png");
            files.insert(base + "texture");
        }
    }
    return files;
}

bool CopyFileTo(const std::filesystem::path& from,
                const std::filesystem::path& to,
                std::string& err) {
    std::error_code ec;
    std::filesystem::create_directories(to.parent_path(), ec);
    std::filesystem::copy_file(from, to, std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        err = "copy failed '" + from.generic_string() + "' -> '" + to.generic_string() +
              "': " + ec.message();
        return false;
    }
    return true;
}

} // namespace

// The authored recipe specifies every output channel, including color,
// opacity, normal and emissive. Canonical output channels keep the
// shader's baseColor/normal/emissive sample paths unchanged and use the
// existing channel-select word for the scalar map.
bool ComposeMaterialFromRecipe(const MaterialPackingRule& rule,
                               smvk::assets::MaterialAsset& material,
                               const std::filesystem::path& outputDir,
                               std::string& err) {
    if (rule.channels.empty())
        return true;
    using smvk::assets::MaterialAsset;
    using smvk::assets::PackedImageChannel;
    const MaterialAsset original = material;

    struct Group {
        const char* name;
        std::array<const char*, 4> targets;
        int count;
        bool srgb;
    };
    const Group groups[] = {
        {"baseColor", {"baseColor.r", "baseColor.g", "baseColor.b", "baseColor.a"}, 4, true},
        {"normal", {"normal.r", "normal.g", "normal.b", ""}, 3, false},
        {"emissive", {"emissive.r", "emissive.g", "emissive.b", ""}, 3, true},
        {"scalar", {"ao", "cavity", "roughness", "metallic"}, 4, false}};
    const auto slot = [&](const std::string& name) -> const MaterialAsset::TexRef* {
        if (name == "baseColor")
            return &original.baseColor;
        if (name == "normal")
            return &original.normalTex;
        if (name == "emissive")
            return &original.emissiveTex;
        if (name == "occlusion")
            return &original.occlusion;
        if (name == "cavity")
            return &original.cavity;
        if (name == "metallicRoughness")
            return &original.metallicRoughness;
        return nullptr;
    };
    for (size_t groupIndex = 0; groupIndex < 4; ++groupIndex) {
        const Group& group = groups[groupIndex];
        bool changed = false;
        for (int i = 0; i < group.count; ++i)
            for (const auto& ruleChannel : rule.channels)
                changed |= ruleChannel.target == group.targets[i];
        if (!changed)
            continue;
        std::array<PackedImageChannel, 4> inputs{};
        for (int i = 0; i < 4; ++i) {
            inputs[i].constant = group.name == std::string("normal")
                                     ? uint8_t(i == 0 || i == 1 ? 128 : 255)
                                     : uint8_t(255);
        }
        // Native glTF defaults for scalar texture lanes: occlusion R,
        // cavity absent=1, roughness G, metallic B.
        const MaterialAsset::TexRef* defaults[4] = {&original.occlusion,
                                                    &original.cavity,
                                                    &original.metallicRoughness,
                                                    &original.metallicRoughness};
        if (std::string(group.name) == "scalar") {
            for (int i = 0; i < 4; ++i) {
                inputs[i].path = defaults[i]->path.empty() ? std::filesystem::path{}
                                                           : outputDir / defaults[i]->path;
                inputs[i].component = i == 2 ? 1 : i == 3 ? 2 : 0;
            }
        } else {
            const auto* tex = slot(group.name);
            for (int i = 0; i < group.count; ++i) {
                inputs[i].path =
                    tex->path.empty() ? std::filesystem::path{} : outputDir / tex->path;
                inputs[i].component = i;
            }
        }
        for (const auto& channel : rule.channels) {
            for (int i = 0; i < group.count; ++i) {
                if (channel.target != group.targets[i])
                    continue;
                if (channel.source == "one" || channel.source == "zero") {
                    inputs[i].path.clear();
                    inputs[i].constant = channel.source == "one" ? 255 : 0;
                } else {
                    const auto* tex = slot(channel.source);
                    if (!tex || tex->path.empty()) {
                        err = "material '" + material.name + "' has no source texture for " +
                              channel.target + ": " + channel.source;
                        return false;
                    }
                    inputs[i].path = outputDir / tex->path;
                    const auto index = std::string("rgba").find(channel.channel);
                    inputs[i].component = static_cast<int>(index);
                }
            }
        }
        const std::filesystem::path file = material.name.empty()
                                               ? std::filesystem::path("material")
                                               : std::filesystem::path(material.guid);
        const std::filesystem::path result =
            outputDir / (file.string() + "." + group.name + ".packed.png");
        if (!smvk::assets::ComposeMaterialImage(result, inputs, err)) {
            err = "material '" + material.name + "' output " + group.name + ": " + err;
            return false;
        }
        MaterialAsset::TexRef output;
        output.path = result.filename().generic_string();
        output.srgb = group.srgb;
        const std::string& encoding = rule.encodings[groupIndex];
        if (!encoding.empty()) {
            // KtxEncodeFormat lives at GLOBAL scope in source_import/gltf.h
            // (a tool-header enum, not part of smvk::assets) - the PR's
            // smvk::assets:: spelling was the CI red on every platform.
            ::KtxEncodeFormat format{};
            if (!::KtxEncodeFormatFromName(encoding, format)) {
                err = "invalid encoding for generated " + std::string(group.name);
                return false;
            }
            smvk::assets::TextureAsset settings;
            settings.guid = smvk::assets::DerivedEntryGuid(
                material.guid, smvk::assets::AssetKind::Material, int(groupIndex));
            settings.name = file.string() + "." + group.name;
            settings.source = result.filename().generic_string();
            settings.colorspace = group.srgb ? 0 : 1;
            settings.format = int(format);
            const auto texturePath =
                outputDir / (file.string() + "." + group.name + ".packed.texture");
            if (!smvk::assets::SaveTextureAsset(texturePath, settings, err))
                return false;
            output.path = texturePath.filename().generic_string();
        }

        if (std::string(group.name) == "scalar") {
            material.occlusion = output;
            material.cavity = output;
            material.metallicRoughness = output;
            // Canonical packed RGBA = AO, cavity, roughness, metallic.
            material.channelSelectors = (1 << 2) | (2 << 4) | (3 << 6);
        } else if (std::string(group.name) == "baseColor") {
            material.baseColor = output;
        } else if (std::string(group.name) == "normal") {
            material.normalTex = output;
        } else {
            material.emissiveTex = output;
        }
    }
    material.packingSource = "compose";
    material.packingSignature = rule.Signature();
    return true;
}

bool ApplyMaterialPackingRule(const MaterialPackingRule& rule,
                              smvk::assets::MaterialAsset& material) {
    if (rule.source.empty())
        return false;
    const auto source =
        rule.source == "metallicRoughness" ? material.metallicRoughness : material.occlusion;
    if (source.path.empty())
        return false;
    material.metallicRoughness = source;
    material.occlusion = source;
    material.cavity = source;
    material.packingSource = rule.source;
    material.channelSelectors = rule.PackedWord();
    return true;
}

bool MaterialPackingRuleMatches(const MaterialPackingRule& rule,
                                const smvk::assets::MaterialAsset& material) {
    if (!rule.channels.empty())
        return material.packingSource == "compose" && material.packingSignature == rule.Signature();
    if (rule.source.empty())
        return material.packingSource.empty() && material.channelSelectors == -1;
    if (!material.packingSource.empty())
        return material.packingSource == rule.source &&
               material.channelSelectors == rule.PackedWord();
    const bool available = rule.source == "metallicRoughness"
                               ? !material.metallicRoughness.path.empty()
                               : !material.occlusion.path.empty();
    return !available && material.channelSelectors == -1;
}

bool ImportProjectAsset(const ImportRequest& request, ImportResult& out, std::string& err) {
    err.clear();
    out = ImportResult{};
    if (!request.project.Valid()) {
        err = "invalid project (open/init first)";
        return false;
    }
    if (request.source.empty() || !IsModelSource(request.source)) {
        err = "the source must be a .gltf/.glb/.obj: " + request.source.generic_string();
        return false;
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path src = fs::absolute(request.source, ec);
    if (ec || !fs::is_regular_file(src, ec)) {
        err = "source not found: " + request.source.generic_string();
        return false;
    }
    MaterialPackingRule effectivePacking = request.materialPacking;
    if (!request.materialPackingExplicit && request.materialPacking.source.empty() &&
        request.materialPacking.channels.empty() &&
        std::all_of(request.materialPacking.encodings.begin(),
                    request.materialPacking.encodings.end(),
                    [](const std::string& value) { return value.empty(); })) {
        std::filesystem::path found;
        for (const auto& item : fs::directory_iterator(fs::path(request.project.root), ec)) {
            if (ec) {
                err = "cannot scan project recipes: " + ec.message();
                return false;
            }
            if (!item.is_regular_file(ec) || item.path().extension() != ".tourrecipe")
                continue;
            if (!found.empty()) {
                err = "multiple root .tourrecipe files; select the recipe explicitly for material "
                      "import";
                return false;
            }
            found = item.path();
        }
        if (ec) {
            err = "cannot enumerate project recipes: " + ec.message();
            return false;
        }
        if (!found.empty()) {
            ProjectRecipe parsed;
            RecipeDiagnostic diagnostic;
            if (!ParseProjectRecipe(found.string(), parsed, diagnostic)) {
                err = diagnostic.Format(found.string());
                return false;
            }
            effectivePacking = parsed.materialPacking;
        }
    }
    const std::string stem = src.stem().string();
    if (!RelativeFile(stem)) {
        err = "Invalid model family name: " + stem;
        return false;
    }
    const fs::path destDir = fs::path(request.project.ImportsDir()) / stem;
    const fs::path projectSource = destDir / src.filename();

    // Writers for one family must carry the same identity and cue history.
    // The registry has its own short read/modify/write critical section.
    static std::array<std::mutex, 64> familyLocks;
    auto familyKey = destDir.lexically_normal().generic_string();
#ifdef _WIN32
    for (auto& ch : familyKey)
        if (ch >= 'A' && ch <= 'Z')
            ch = char(ch - 'A' + 'a');
#endif
    const auto slot = std::hash<std::string>{}(familyKey) % familyLocks.size();
    std::lock_guard familyGuard(familyLocks[slot]);

    // ---- idempotence: unchanged content + unchanged settings = a no-op --
    // (The project copy is the import source of record; when it exists
    // and its family is current under THIS request's settings, there is
    // nothing to write. The external source may have changed — that only
    // matters when it differs from the project copy, checked below.)
    if (!request.force && fs::is_regular_file(projectSource, ec)) {
        if (!smvk::assets::MeshArtifactStale(projectSource, request.settings) && [&]() {
                smvk::assets::AssetManifest current;
                std::string error;
                if (!smvk::assets::LoadAssetManifest(projectSource, current, error))
                    return false;
                // The published copy can still match its manifest after the
                // DCC changed the incoming model or a referenced buffer.
                if (src.lexically_normal() != projectSource.lexically_normal()) {
                    tinygltf::Model incoming;
                    std::vector<std::string> deps;
                    if (current.sourceDigest.empty() ||
                        !LoadModelFromSourceFile(incoming, src.string().c_str(), &deps) ||
                        smvk::assets::SourceContentDigest(src, incoming, deps) !=
                            current.sourceDigest)
                        return false;
                }
                for (const auto& entry : current.entries) {
                    if (entry.kind != smvk::assets::AssetKind::Material)
                        continue;
                    smvk::assets::MaterialAsset material;
                    if (!smvk::assets::LoadMaterialAsset(
                            projectSource.parent_path() / entry.file, material, error) ||
                        !MaterialPackingRuleMatches(effectivePacking, material))
                        return false;
                }
                return true;
            }()) {
            out.projectSource = projectSource;
            out.geometry = fs::path(projectSource).replace_extension(".geometry");
            smvk::assets::AssetManifest m;
            std::string merr;
            if (smvk::assets::LoadAssetManifest(projectSource, m, merr))
                out.guid = m.guid;
            out.derived = false;
            return true; // current — nothing written
        }
    }

    ImportStage stage;
    if (!stage.Create(fs::path(request.project.DerivedDataDir()) / "stage", err))
        return false;
    const auto& stageRoot = stage.root;
    std::set<fs::path> inputs{src.filename()};
    const fs::path stageSource = stageRoot / src.filename();
    if (!CopyFileTo(src, stageSource, err))
        return false;
    // The dependency closure (the single glTF-aware enumeration — this
    // module parses through the importer's own tinygltf path).
    for (const std::string& dep : smvk::assets::GltfExternalDependencies(src)) {
        const auto relative = fs::path(dep).lexically_normal();
        if (!RelativeFile(relative)) {
            err = "Source dependency outside the model folder: " + dep;
            return false;
        }
        inputs.insert(relative);
        const auto depFrom = src.parent_path() / relative;
        if (!fs::is_regular_file(depFrom, ec)) {
            err = "source dependency missing: '" + dep + "' (beside " + src.generic_string() + ")";
            return false;
        }
        if (!CopyFileTo(depFrom, stageRoot / relative, err))
            return false;
    }

    // ---- resolve the family identity BEFORE importing (the explicit
    // .meta resolution the derivation consumes): the PUBLISHED
    // manifest beside the project copy is the identity ledger — its
    // family guid + its subasset rows carry across the content edit
    // (the staged derive cannot see it: the stage dir is fresh).
    smvk::assets::AssetManifest prevLedger;
    bool haveLedger = false;
    {
        smvk::assets::AssetManifest m;
        std::string merr;
        if (smvk::assets::LoadAssetManifest(projectSource, m, merr)) {
            prevLedger = std::move(m);
            haveLedger = true;
        }
    }

    // ---- derive (the ONE importer; the request's settings) -----------
    smvk::assets::AssetManifest manifest;
    smvk::assets::DeriveStats stats;
    if (!smvk::assets::ImportMeshSource(stageSource,
                                        haveLedger ? prevLedger.guid : "",
                                        haveLedger ? &prevLedger : nullptr,
                                        request.settings,
                                        manifest,
                                        &stats,
                                        &err)) {
        err = "import failed: " + err;
        return false;
    }

    // Each derived .anim contains one clip. Carry authored cues by stable
    // subasset identity before publication, even when source order changed.
    if (haveLedger) {
        for (const auto& entry : manifest.entries) {
            if (entry.kind != smvk::assets::AssetKind::Anim || entry.guid.empty())
                continue;
            auto prior = std::find_if(
                prevLedger.entries.begin(), prevLedger.entries.end(), [&](const auto& old) {
                    return old.kind == entry.kind && old.guid == entry.guid;
                });
            // Older exporters recorded a moved-from (empty) clip name.
            if (prior == prevLedger.entries.end())
                prior = std::find_if(
                    prevLedger.entries.begin(), prevLedger.entries.end(), [&](const auto& old) {
                        return old.kind == entry.kind && old.name.empty() && old.file == entry.file;
                    });
            if (prior == prevLedger.entries.end() || prior->file.empty() ||
                fs::path(prior->file).has_parent_path())
                continue;
            const auto published = destDir / prior->file;
            if (!fs::exists(published, ec) && !ec)
                continue;
            tour::AnimDoc previous, next;
            const auto staged = stageRoot / entry.file;
            std::vector<std::string> warnings;
            if (!tour::LoadTourAnim(published.string(), previous, err, &warnings) ||
                previous.clips.size() != 1) {
                err = "Cannot recover animation tags from " + published.string();
                return false;
            }
            // The runtime tolerates bad authoring. Reimport would discard
            // skipped tags permanently, so fail before publishing anything.
            for (const auto& warning : warnings) {
                if (warning.starts_with("invalid cue") ||
                    warning.find(": cue outside") != std::string::npos) {
                    err = "Correct invalid cue in " + published.string() +
                          " before reimport: " + warning;
                    return false;
                }
            }
            const auto& cues = previous.clips.front().cues;
            if (cues.empty())
                continue;
            if (!tour::LoadTourAnim(staged.string(), next, err) || next.clips.size() != 1)
                return false;
            for (const auto& cue : cues) {
                if (!cue.Valid(next.clips.front().duration)) {
                    err = "Move tag '" + cue.tag + "' inside the shorter clip before reimporting " +
                          published.string();
                    return false;
                }
            }
            std::ofstream out(staged, std::ios::app | std::ios::binary);
            out << '\n';
            tour::WriteAnimationCues(out, cues);
            out.close();
            if (!out) {
                err = "Cannot preserve animation tags in " + staged.string();
                return false;
            }
        }
    }

    // Resolve the .tourrecipe's texture-packing rule during import.
    // Store channels and texture bindings with the derived material, not
    // in .tour scenes. Cooker and editor then consume identical metadata.
    for (const auto& entry : manifest.entries) {
        if (entry.kind != smvk::assets::AssetKind::Material)
            continue;
        const fs::path materialPath = stageRoot / entry.file;
        smvk::assets::MaterialAsset mat;
        if (!smvk::assets::LoadMaterialAsset(materialPath, mat, err))
            return false;
        if (effectivePacking.channels.empty()) {
            ApplyMaterialPackingRule(effectivePacking, mat);
        } else if (!ComposeMaterialFromRecipe(effectivePacking, mat, stageRoot, err)) {
            return false;
        }
        if (!smvk::assets::SaveMaterialAsset(materialPath, mat, err))
            return false;
    }

    // ---- validate the staged family BEFORE publishing ---------------------
    // (a) Round-trip: the written .geometry parses back.
    const fs::path stageGeometry = fs::path(stageSource).replace_extension(".geometry");
    smvk::assets::MeshAsset asset;
    std::string verr;
    if (!smvk::assets::LoadMeshAsset(stageGeometry, asset, verr)) {
        err = "validation failed — the staged .geometry does not parse: " + verr;
        return false;
    }
    // (b) The requested preprocessing ACTUALLY happened: a requested
    // meshlet/LOD pass that produced nothing is an error, never a silent
    // success (the runtime would fall back to direct draws and the
    // renderer's mesh-shader path would silently vanish). Tiny meshes
    // legitimately produce no siblings (lodMinTriangles/minReduction) —
    // the LOD rule fires only when CHAINABLE geometry (enough triangles
    // to simplify) produced no chain at all.
    uint32_t blobsWithMeshlets = 0, lodLevels = 0, chainableBlobs = 0;
    std::vector<glm::mat4> globals(asset.nodes.size(), glm::mat4(1.0f));
    for (size_t i = 0; i < asset.nodes.size(); ++i) {
        glm::mat4 world(1.0f);
        std::vector<size_t> chain;
        int32_t node = int32_t(i);
        while (node >= 0 && size_t(node) < asset.nodes.size() &&
               chain.size() < asset.nodes.size()) {
            chain.push_back(size_t(node));
            node = asset.nodes[size_t(node)].parent;
        }
        for (auto it = chain.rbegin(); it != chain.rend(); ++it)
            if (*it < asset.locals.size())
                world *= asset.locals[*it];
        globals[i] = world;
    }
    std::vector<uint8_t> eligible(asset.geometry.size(), 0);
    for (const auto& instance : asset.instances) {
        if (instance.geometry >= asset.geometry.size() || instance.node >= globals.size())
            continue;
        const auto& g = asset.geometry[instance.geometry];
        if (smvk::EligibleForSpatialDerivatives(
                g.aabbMin, g.aabbMax, g.indices.size(), globals[instance.node], !g.skin.empty()))
            eligible[instance.geometry] = 1;
    }
    for (size_t gi = 0; gi < asset.geometry.size(); ++gi) {
        const auto& g = asset.geometry[gi];
        if (!g.meshlets.empty())
            ++blobsWithMeshlets;
        // SKINNED blobs are deliberately single-level (the simplifier
        // cannot carry the per-vertex skin stream - see the importer's
        // LOD gate): they never count as chainable here, or the
        // "requested but derived nothing" rule below would fire on a
        // fully-skinned family that correctly skipped its siblings.
        if (g.indices.size() / 3 > 100 && eligible[gi])
            ++chainableBlobs;
    }
    for (const auto& chain : asset.lodChains)
        lodLevels += uint32_t(chain.size());
    if (request.settings.meshlets && !asset.geometry.empty() && blobsWithMeshlets == 0) {
        err = "validation failed — meshlets were requested but no cooked"
              " set derived (the importer's meshlet pass produced nothing)";
        return false;
    }
    if (request.settings.lods && chainableBlobs > 0 && lodLevels == 0) {
        err = "validation failed — an LOD chain was requested but no"
              " sibling level derived despite chainable geometry (the"
              " simplifier produced nothing)";
        return false;
    }
    // (c) Manifest present + parseable beside the staged source.
    {
        smvk::assets::AssetManifest check;
        std::string cerr;
        if (!smvk::assets::LoadAssetManifest(stageSource, check, cerr)) {
            err = "validation failed — the staged manifest is missing or"
                  " unparseable: " +
                  cerr;
            return false;
        }
    }

    // Reserve the entire family before touching the namespace. Include
    // nested source dependencies, but retire only derived outputs.
    std::set<fs::path> owned = DerivedFiles(prevLedger);
    const auto meta = fs::path(src.filename().string() + ".meta");
    std::set<fs::path> sources;
    if (haveLedger) {
        sources.insert(src.filename());
        sources.insert(meta);
        for (const auto& path : smvk::assets::GltfExternalDependencies(projectSource))
            sources.insert(fs::path(path).lexically_normal());
    }
    std::set<fs::path> staged;
    fs::recursive_directory_iterator it(stageRoot, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        const auto status = it->symlink_status(ec);
        if (ec)
            break;
        if (fs::is_directory(status))
            continue;
        const auto rel = it->path().lexically_relative(stageRoot);
        if (!fs::is_regular_file(status) || !RelativeFile(rel)) {
            err = "Unexpected file in import stage: " + it->path().generic_string();
            return false;
        }
        staged.insert(rel);
    }
    if (ec) {
        err = "Cannot enumerate import stage: " + ec.message();
        return false;
    }

    // Reject links in the destination chain. A producer can supply paths
    // with subdirectories but cannot publish outside the model folder.
    const auto ensureFolder = [&](const fs::path& dir) {
        fs::create_directory(dir, ec);
        if (!ec && fs::is_directory(fs::symlink_status(dir, ec)) && !ec)
            return true;
        err = "Invalid import destination: " + dir.generic_string();
        return false;
    };
    fs::create_directories(destDir.parent_path(), ec);
    if (ec || !ensureFolder(destDir)) {
        if (ec)
            err = "Cannot create import destination: " + ec.message();
        return false;
    }
    for (const auto& rel : staged) {
        fs::path dir = destDir;
        for (const auto& part : rel.parent_path()) {
            dir /= part;
            if (!ensureFolder(dir))
                return false;
        }
        if (owned.erase(rel) || sources.contains(rel) ||
            (inputs.contains(rel) && fs::equivalent(src.parent_path() / rel, destDir / rel, ec)))
            continue;
        if (fs::exists(destDir / rel, ec) || ec) {
            err = "Cannot publish over an unowned file: " + rel.generic_string();
            return false;
        }
    }

    ImportResult next;
    next.projectSource = projectSource;
    next.geometry = fs::path(projectSource).replace_extension(".geometry");
    next.guid = manifest.guid;
    next.geometryBlobs = stats.geometryBlobs;
    next.lodLevels = lodLevels;
    next.meshletSets = blobsWithMeshlets;
    next.derived = true;
    const auto rel = request.project.RelativeTo(projectSource.generic_string());
    if (rel.empty()) {
        err = "The staged source is not project-relative: " + projectSource.generic_string();
        return false;
    }

    // The registry uses a closed sibling and atomic replacement. It is
    // the final fallible operation. Keep every earlier backup until then.
    tour::io::FileUpdate update(err);
    for (const auto& name : staged)
        if (!update.Install(stageRoot / name, destDir / name))
            return false;
    for (const auto& name : owned) {
        // Most generated material channel combinations were never written.
        if (!fs::exists(destDir / name, ec) && !ec)
            continue;
        if (!update.Remove(destDir / name))
            return false;
    }
    if (!registry::UpdateRow(request.project,
                             next,
                             rel,
                             src.generic_string(),
                             smvk::assets::ImportFingerprintFor(request.settings))) {
        err = "Import registry update failed: " + request.project.RegistryPath();
        return false;
    }
    update.Commit();
    out = std::move(next);
    return true;
}

std::string SeedProjectScene(const Project& project,
                             const std::string& externalTour,
                             const std::string& importedStem,
                             std::string& err) {
    err.clear();
    if (!project.Valid()) {
        err = "invalid project";
        return {};
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path src = fs::path(externalTour);
    if (!fs::is_regular_file(src, ec)) {
        err = "scene tour not found: " + externalTour;
        return {};
    }
    const fs::path destDir = fs::path(project.root) / "content" / "scenes";
    const fs::path dest = destDir / src.filename();
    if (fs::is_regular_file(dest, ec)) {
        // Authored scenes are never regenerated: an existing project
        // scene wins (the caller opens/builds it as-is).
        return project.RelativeTo(dest.generic_string());
    }
    // Read + re-point the root reference #0 at the project's imported
    // .geometry (content/models/<stem>/<stem>.geometry). The reference
    // must end up PROJECT-RELATIVE (an absolute path breaks the mesh-URI
    // machinery the pak serializer reads).
    const fs::path projectGeometry =
        fs::path(project.ImportsDir()) / importedStem / (importedStem + ".geometry");
    const std::string projectRef = project.RelativeTo(projectGeometry.generic_string());
    std::ifstream in(src, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    std::istringstream lines(text.str());
    std::ostringstream out;
    std::string line;
    bool repointed = false;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        // reference ... -source "<path>" ... (the root reference #0 is
        // the first `reference` line).
        if (!repointed && line.compare(0, 10, "reference ") == 0) {
            const size_t at = line.find("-source \"");
            if (at != std::string::npos) {
                const size_t end = line.find('"', at + 9);
                if (end != std::string::npos) {
                    // Same-stem .geometry reference -> the project copy;
                    // a different target keeps its recorded form (it must
                    // already be project-relative or the build reports
                    // it).
                    const std::string path = line.substr(at + 9, end - (at + 9));
                    const std::string file = fs::path(path).filename().generic_string();
                    if (file == importedStem + ".geometry")
                        line = line.substr(0, at + 9) + projectRef + line.substr(end);
                    repointed = true;
                }
            }
        }
        out << line << "\n";
    }
    fs::create_directories(destDir, ec);
    std::ofstream of(dest, std::ios::binary | std::ios::trunc);
    if (!of) {
        err = "cannot write '" + dest.generic_string() + "'";
        return {};
    }
    of << out.str();
    if (!of.good()) {
        err = "failed writing '" + dest.generic_string() + "'";
        return {};
    }
    return project.RelativeTo(dest.generic_string());
}

} // namespace smvk::project
