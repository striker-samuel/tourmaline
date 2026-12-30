// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Asset/texture_tileset.h>
#include <chrono>
#include <iostream>
#include <ktx.h>
#include <stdexcept>

namespace {
namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;
void require(bool ok, const std::string& msg) {
    if (!ok)
        throw std::runtime_error(msg);
}
template <class T> void add(Bytes& b, T v) {
    const auto* p = reinterpret_cast<const uint8_t*>(&v);
    b.insert(b.end(), p, p + sizeof v);
}
Bytes load(const fs::path& file) {
    std::ifstream f(file, std::ios::binary);
    Bytes bytes(fs::file_size(file));
    require(bool(f.read(reinterpret_cast<char*>(bytes.data()), bytes.size())), "read");
    return bytes;
}
auto image(const Bytes& data) {
    ktxTexture2* p = nullptr;
    auto err = ktxTexture2_CreateFromMemory(
        data.data(), data.size(), KTX_TEXTURE_CREATE_LOAD_IMAGE_DATA_BIT, &p);
    require(err == KTX_SUCCESS, ktxErrorString(err));
    return std::unique_ptr<ktxTexture2, decltype(&ktxTexture2_Destroy)>(p, ktxTexture2_Destroy);
}

void fixture() {
    // Two Zstd levels. Reject corrupt content at use and a corrupt index on open.
    ktxTextureCreateInfo ci{};
    ci.vkFormat = 37;
    ci.baseWidth = ci.baseHeight = 4;
    ci.numLevels = ci.numDimensions = 2;
    ci.baseDepth = ci.numFaces = ci.numLayers = 1;
    ktxTexture2* tex = nullptr;
    require(ktxTexture2_Create(&ci, KTX_TEXTURE_CREATE_ALLOC_STORAGE, &tex) == KTX_SUCCESS,
            "create");
    std::memset(tex->pData, 82, tex->dataSize);
    require(ktxTexture2_DeflateZstd(tex, 3) == KTX_SUCCESS, "compress");
    ktx_size_t bytes = 0;
    uint8_t* data = nullptr;
    require(ktxTexture2_WriteToMemory(tex, &data, &bytes) == KTX_SUCCESS, "write");
    ktxTexture2_Destroy(tex);
    Bytes row;
    add(row, uint16_t(6));
    add(row, uint16_t(2));
    add(row, uint32_t(bytes));
    add(row, uint64_t(32));
    add(row, tour::PakCrc32(data, bytes));
    const std::string key = "x.ktx2";
    row.insert(row.end(), key.begin(), key.end());
    for (int i = 0; i < 2; ++i) {
        uint64_t offset, length;
        std::memcpy(&offset, data + 80 + i * 24, 8);
        std::memcpy(&length, data + 88 + i * 24, 8);
        add(row, tour::PakCrc32(data + offset, size_t(length)));
    }
    Bytes file = {'T', 'M', 'T', 'I', 'L', 'E', '0', '1'};
    add(file, 1u);
    add(file, uint32_t(row.size()));
    add(file, tour::PakCrc32(row.data(), row.size()));
    add(file, 0u);
    add(file, uint64_t(32 + bytes));
    file.insert(file.end(), data, data + bytes);
    std::free(data);
    file.insert(file.end(), row.begin(), row.end());
    auto path =
        fs::temp_directory_path() /
        ("tileset-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
         ".tileset");
    const auto save = [&] {
        std::ofstream(path, std::ios::binary)
            .write(reinterpret_cast<const char*>(file.data()), file.size());
    };
    save();
    tour::TextureTileset set;
    Bytes out;
    require(set.Open(path) && set.Count() == 1 && set.Read(key, out) && out.size() == bytes,
            "full");
    require(set.ReadMip(key, 2, out) && image(out)->baseWidth == 2, "read one mip");
    auto loose = path;
    loose.replace_extension(".ktx2");
    std::ofstream(loose, std::ios::binary)
        .write(reinterpret_cast<const char*>(file.data() + 32), bytes);
    Bytes single;
    require(tour::TextureTileset::ReadLooseMip(loose, 2, single) && single == out,
            "loose and packed match");
    fs::remove(loose);
    require(!set.ReadMip(key, 1, out) && !set.Read("missing", out), "missing");
    file[31 + bytes] ^= 1;
    save();
    require(!set.Read(key, out) && !set.ReadMip(key, 4, out) && set.ReadMip(key, 2, out),
            "independent levels");
    file.back() ^= 1;
    save();
    require(!set.Open(path), "toc checksum");
    fs::remove(path);
}

void checkFolder(const fs::path& dir) {
    tour::TextureTileset set;
    require(set.Open(tour::TextureTileset::ForFolder(dir)), "index");
    size_t bytes = 0, previews = 0, total = 0;
    for (const auto& item : fs::directory_iterator(dir)) {
        if (item.path().extension() != ".ktx2")
            continue;
        auto name = item.path().filename().string();
        Bytes full, small;
        require(set.Read(name, full) && full == load(item.path()), name + " full");
        auto src = image(full);
        unsigned level = 0;
        while ((std::max(src->baseWidth, src->baseHeight) >> level) > 128)
            ++level;
        require(set.ReadMip(name, 128, small), name + " mip");
        auto dst = image(small);
        size_t offset = 0;
        require(ktxTexture2_GetImageOffset(src.get(), level, 0, 0, &offset) == KTX_SUCCESS &&
                    dst->vkFormat == src->vkFormat &&
                    dst->dataSize == ktxTexture_GetImageSize(ktxTexture(src.get()), level) &&
                    !std::memcmp(src->pData + offset, dst->pData, dst->dataSize),
                name + " pixels");
        bytes += full.size();
        previews += small.size();
        ++total;
    }
    require(total == set.Count(), "entries");
    std::cout << total << " KTX2, " << bytes << " full bytes, " << previews << " preview bytes\n";
}
} // namespace
int main(int argc, char** argv) {
    try {
        fixture();
        if (argc == 2)
            checkFolder(argv[1]);
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
