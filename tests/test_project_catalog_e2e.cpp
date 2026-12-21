// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// The fixture compiles these after a real ids -> build -> ids cycle. No
// expected rows are reconstructed from the deployed registry.
#include "project.h"
#include "project_c.h"
#include "project_plans.h"
#include "ProjectRuntime.h"
#include <Engine/Asset/pak_pager.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;

int main(int argc, char** argv) {
    if (argc != 2)
        return 1;
    const fs::path root(argv[1]);
    std::string err;
    auto session = app::ProjectRuntime::Load((root / "release/catalog.tapp").string(), err);
    if (!session) {
        std::cerr << err << '\n';
        return 1;
    }
    auto& runtime = *session;
    static_assert(project::Assets.size() == 11);
    static_assert(project::plans::PlansPakCount == 2);
    static_assert(project::plans::game.pakIndex == 1); // common before world
    static_assert(project::CatalogFingerprint == TOUR_PROJECT_CATALOG_FINGERPRINT);
    if (runtime.Registry().RecordCount() != project::Assets.size() ||
        tour_project_catalog.asset_count != project::Assets.size() ||
        !app::AttachCompiledCatalog(runtime,
                                    project::Assets.data(),
                                    project::Assets.size(),
                                    project::CatalogFingerprint,
                                    err) ||
        !runtime.AttachCompiledPlans(
            project::plans::PlansPakCount, project::plans::PlansLayoutHash, err)) {
        std::cerr << "Generated catalog or layout rejected: " << err << '\n';
        return 1;
    }

    std::set<project::AssetKind> kinds;
    for (size_t i = 0; i < project::Assets.size(); ++i) {
        using Kind = project::AssetKind;
        const auto& key = project::Assets[i];
        const auto& c = tour_project_catalog.assets[i];
        const auto* row = runtime.Asset(key.id);
        const auto index = key.kind == Kind::NavMesh ? 0u : 1u;
        if (!row || row->pak != runtime.ManifestPakName(index) || c.id != key.id ||
            c.kind != static_cast<uint8_t>(key.kind) || c.path != key.path ||
            !kinds.insert(key.kind).second) {
            std::cerr << "Catalog or owner mismatch for " << key.path << '\n';
            return 1;
        }
        auto pager = runtime.OpenPakPager(row->pak, err);
        if (!pager) {
            std::cerr << err << '\n';
            return 1;
        }
        const auto& reader = pager->Reader();
        if (key.kind == Kind::Scene) {
            if (key.id != project::EntryScene || row->sceneName.empty() ||
                row->sceneName != runtime.Manifest().entryScene ||
                row->pak != runtime.Manifest().entryPak ||
                reader.BlobsOfKind(tour::PakAssetKind::Scene).size() != 1) {
                std::cerr << "Entry scene mismatch for " << key.path << '\n';
                return 1;
            }
        } else if (key.kind == Kind::Mesh) {
            const auto& ref = project::plans::game;
            const auto* base = reader.FindBySlot(ref.baseSlot);
            std::vector<tour::PakMeshPlanMember> members;
            if (!base || base->kind != tour::PakAssetKind::Mesh || key.path != ref.familyPath ||
                !reader.MeshPlanFamily(ref.familyPath, members, err) ||
                std::none_of(
                    members.begin(),
                    members.end(),
                    [&](const auto& m) { return m.lodIndex == 0 && m.tocPath == base->path; }) ||
                reader.Payload(*base).empty()) {
                std::cerr << "Invalid compiled mesh slot: " << err << '\n';
                return 1;
            }
        } else {
            auto bytes = runtime.ReadAsset(key.id, err);
            if (!bytes || bytes->empty() || runtime.ReadAssetByPath(c.kind, c.path, err) != bytes) {
                std::cerr << "Read failed for " << key.path << ": " << err << '\n';
                return 1;
            }
            if (key.kind == Kind::Gi) {
                const auto volume = runtime.ReadAssetPath("content/extra/day.givolume", err);
                std::ifstream input(root / "content/extra/day.givolume", std::ios::binary);
                const std::vector<uint8_t> expected(std::istreambuf_iterator<char>{input}, {});
                if (!volume || volume->empty() || *volume != expected) {
                    std::cerr << "Missing GI volume for " << key.path << ": " << err << '\n';
                    return 1;
                }
            }
            // Only the PNG is transcoded. GI text must be unwrapped from
            // its Texture container just as it is for the runtime loader.
            if (key.kind == Kind::Texture) {
                constexpr uint8_t ktx2[] = {
                    0xab, 'K', 'T', 'X', ' ', '2', '0', 0xbb, 13, 10, 26, 10};
                if (bytes->size() < sizeof(ktx2) ||
                    !std::equal(std::begin(ktx2), std::end(ktx2), bytes->begin())) {
                    std::cerr << "Expected KTX2 texture for " << key.path << '\n';
                    return 1;
                }
            } else {
                std::ifstream source(root / c.path, std::ios::binary);
                const std::vector<uint8_t> expected(std::istreambuf_iterator<char>{source}, {});
                if (*bytes != expected) {
                    std::cerr << "Payload mismatch for " << key.path << '\n';
                    return 1;
                }
            }
        }
        std::cout << "PASS " << key.path << " in " << row->pak << '\n';
    }
    return 0;
}
