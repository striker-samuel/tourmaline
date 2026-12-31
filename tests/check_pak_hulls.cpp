// SPDX-License-Identifier: MIT
#include <Engine/Asset/pak.h>
#include <Engine/Renderer/ray_hulls.h>
#include <Engine/WorldPartition/env_tile_pak.h>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace {
using namespace tour::ray_hulls;
constexpr const char* mesh = "floor.geometry#mesh.0/prim.0";

std::vector<uint8_t> fixture(bool unresolved) {
    const Plan area{2, 0, -1, 0, 0};
    Bake bake;
    bake.Add({-10, 16, 0, unresolved ? 3.f : 2.f, 7, 7, 0, false}, &area);
    std::vector<uint8_t> bytes;
    const std::array<std::string, 1> names{unresolved ? "absent.geometry" : mesh};
    if (!bake.Build(area.lod, area.openings, area.x, area.z) || !Encode(bake, area, names, bytes))
        throw std::runtime_error("Cannot encode hull fixture");
    return bytes;
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 3)
        return 64;
    const std::string mode(argv[1]);
    if (mode == "make") {
        for (bool missing : {false, true}) {
            auto bytes = fixture(missing);
            std::ofstream out(std::filesystem::path(argv[2]) / (missing ? "b.hull" : "a.hull"),
                              std::ios::binary);
            out.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            out.close();
            if (!out)
                return 1;
        }
        return 0;
    }
    std::string error;
    auto reader = tour::PakReader::OpenFile(argv[2], error);
    if (!reader)
        throw std::runtime_error(error);
    size_t count = 0;
    for (const auto& entry : reader->Entries())
        if (entry.path.ends_with(".rayhulls"))
            ++count;
    auto check = [&](const std::string& stem, bool missing) {
        const auto path = "gi/" + stem + ".rayhulls";
        auto* entry = reader->Find(tour::PakAssetKind::Texture, path);
        tour::PakTexturePayload payload;
        Asset asset;
        if (!entry || !tour::ParseTexturePayload(reader->Payload(*entry), payload) ||
            payload.uri != path || !Decode(payload.ktxBytes, asset) ||
            !std::ranges::equal(payload.ktxBytes, fixture(missing)) || asset.vertices.empty() ||
            asset.indices.empty() || asset.ranges.size() != 1 ||
            asset.ranges.front().uri != (missing ? "absent.geometry" : mesh))
            throw std::runtime_error("Unexpected runtime hull page " + path);
    };
    if (mode == "single") {
        check("one", false);
        return count != 1;
    }
    if (mode == "worlds") {
        check(tour::SceneBakeStem("Forest"), false);
        check(tour::SceneBakeStem("Grove"), true);
        return count != 2;
    }
    return mode != "none" || count != 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
