// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Asset/tour.h>
#include <Engine/Utils/staged_output.h>
#include <artifact_cache/assetdb.h>
#include <fstream>
#include <source_import/asset_export.h>
#include <sstream>

namespace editor::layers {
// Editor composition is stored with the base .material. The cooker still
// receives ordinary materialAsset imports and a resolved layers attribute.
struct Recipe {
    int count = 0;
    std::array<std::string, 3> guids{"-", "-", "-"};
    std::string header() const {
        return "# layers-v1 " + std::to_string(count) + " " + guids[0] + " " + guids[1] + " " +
               guids[2] + "\n";
    }
    bool read(const std::filesystem::path& path) {
        *this = {};
        std::ifstream in(path);
        std::string line;
        if (!std::getline(in, line))
            return false;
        if (!line.starts_with("# layers-"))
            return true;
        if (!line.starts_with("# layers-v1 "))
            return false;
        std::istringstream s(line.substr(12));
        if (!(s >> count) || count < 1 || count > 4)
            return false;
        for (auto& guid : guids)
            if (!(s >> guid) || (guid != "-" && !smvk::cache::IsValidAssetGuid(guid)))
                return false;
        return (s >> std::ws).eof();
    }
};
inline bool validName(const std::string& n) {
    return !n.empty() && n.size() <= 48 &&
           n.find_first_not_of(
               "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") ==
               std::string::npos;
}
inline bool save(smvk::cache::AssetDatabase& db,
                 const std::string& root,
                 const std::string& name,
                 smvk::assets::MaterialAsset& base,
                 const Recipe& recipe,
                 std::string& path,
                 std::string& err) {
    namespace fs = std::filesystem;
    if (!validName(name) || root.empty() || !db.IsOpen()) {
        err = "Use a project and a short name with letters, digits, - or _";
        return false;
    }
    fs::path dir = fs::path(root) / "content" / "materials";
    std::error_code ec;
    fs::create_directories(dir, ec);
    auto rel = fs::relative(dir, root, ec);
    if (ec || rel.empty() || rel.is_absolute() || *rel.begin() == "..") {
        err = "Invalid output folder";
        return false;
    }
    path = (dir / (name + ".layered.material")).generic_string();
    if (fs::exists(path, ec) || fs::exists(path + ".meta", ec)) {
        err = "That material already exists";
        return false;
    }
    base.name = name;
    base.guid = tour::GenerateUuid();
    auto temp = dir / (base.guid + ".tmp");
    if (!smvk::assets::SaveMaterialAsset(temp, base, err))
        return false;
    std::string text = recipe.header();
    {
        std::ifstream in(temp, std::ios::binary);
        text.append(std::istreambuf_iterator<char>(in), {});
    }
    fs::remove(temp, ec);
    smvk::assets::MaterialAsset check;
    if (!smvk::assets::LoadMaterialAssetText(text, check, err) || check.guid != base.guid)
        return false;
    tour::io::StagedOutput out(path);
    if (!out.Write(text.data(), text.size()) || !out.Publish(false)) {
        err = "Could not install the new asset";
        return false;
    }
    return smvk::cache::WriteAssetMeta(path, base.guid, "material", err) &&
           db.AdoptFile(path, base.guid, "material", err);
}
} // namespace editor::layers
