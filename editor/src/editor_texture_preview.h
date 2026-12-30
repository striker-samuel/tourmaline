// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Asset/texture_tileset.h>
#include <ktx.h>

namespace editor {
// Worker only. libktx sees one bounded mip, never the entire high-resolution chain.
inline std::vector<uint8_t> ReadTexturePreview(std::filesystem::path source,
                                               std::filesystem::file_time_type sourceTime,
                                               int& w,
                                               int& h) {
    constexpr unsigned maxSide = 128;
    source.replace_extension(".ktx2");
    auto set = tour::TextureTileset::Find(source, sourceTime);
    std::vector<uint8_t> mip;
    if (!set || !set->ReadMip(source.filename().string(), maxSide, mip)) {
        std::error_code ec;
        const auto time = std::filesystem::last_write_time(source, ec);
        if (ec || time < sourceTime || !tour::TextureTileset::ReadLooseMip(source, maxSide, mip))
            return {};
    }
    ktxTexture2* raw = nullptr;
    if (ktxTexture2_CreateFromMemory(
            mip.data(), mip.size(), KTX_TEXTURE_CREATE_LOAD_IMAGE_DATA_BIT, &raw) != KTX_SUCCESS)
        return {};
    const std::unique_ptr<ktxTexture2, decltype(&ktxTexture2_Destroy)> image(raw,
                                                                             ktxTexture2_Destroy);
    if (!raw->pData || raw->numLevels != 1 ||
        raw->dataSize != size_t(raw->baseWidth) * raw->baseHeight * 4)
        return {};
    w = int(raw->baseWidth);
    h = int(raw->baseHeight);
    return {raw->pData, raw->pData + raw->dataSize};
}
} // namespace editor
