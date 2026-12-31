// SPDX-License-Identifier: MIT
#pragma once
#include "ThumbnailGenerator.h"
#include <artifact_cache/assetdb.h>
#include <source_import/asset_export.h>
#include <Engine/Asset/tour.h>
#include <stb_image_write.h>

namespace app::preview {
// A preview is derived data. Only an existing in-project material can own
// the automatic target. Check the registry in both directions and the
// current source, including when a file has moved since opening the panel.
inline std::string Sidecar(smvk::cache::AssetDatabase& db,
                    const std::string& root,
                    const std::string& guid) {
    namespace fs = std::filesystem;
    std::string source, actual;
    if (guid.empty() || root.empty() || !db.IsOpen() || !db.PathForGuid(guid, source) ||
        !db.GuidForPath(source, actual) || actual != guid)
        return {};
    std::error_code ec;
    const auto rel = fs::relative(source, root, ec);
    if (ec || rel.empty() || rel.is_absolute() || *rel.begin() == ".." ||
        rel.extension() != ".material" || fs::is_symlink(source, ec) || ec ||
        !fs::is_regular_file(source, ec) || ec || fs::file_size(source, ec) > 1024 * 1024 || ec)
        return {};
    smvk::assets::MaterialAsset material;
    std::string error;
    if (!smvk::assets::LoadMaterialAsset(source, material, error) || material.guid != guid)
        return {};
    const auto path = source + ".png";
    const auto status = fs::symlink_status(path, ec);
    if (status.type() != fs::file_type::not_found && (ec || !fs::is_regular_file(status)))
        return {};
    return path;
}

// Do not truncate a previous thumbnail on a short write. The stage lives
// in the destination directory, so publication is one same-volume rename.
inline bool WriteThumbnail(const std::filesystem::path& path, const std::vector<uint8_t>& pixels) {
    namespace fs = std::filesystem;
    constexpr int size = app::ThumbnailGenerator::Size;
    if (pixels.size() != size * size * 4)
        return false;
    const auto temp = path.parent_path() / (tour::GenerateUuid() + ".tmp");
#ifdef _WIN32
    auto* out = _wfopen(temp.c_str(), L"wbx");
#else
    auto* out = std::fopen(temp.c_str(), "wbx");
#endif
    if (!out)
        return false;
    const auto write = [](void* data, void* bytes, int length) {
        std::fwrite(bytes, 1, size_t(length), static_cast<FILE*>(data));
    };
    const bool encoded =
        stbi_write_png_to_func(write, out, size, size, 4, pixels.data(), size * 4) &&
        !std::ferror(out);
    std::error_code ec;
    if (!std::fclose(out) && encoded) {
        fs::rename(temp, path, ec);
        if (!ec)
            return true;
    }
    fs::remove(temp, ec);
    return false;
}
} // namespace app::preview
