// SPDX-License-Identifier: MIT
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "terrain_grid_io.h"
#include <iostream>

namespace {
template <class T> T number(std::string_view text) {
    T value{};
    auto end = text.data() + text.size();
    auto result = std::from_chars(text.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end)
        throw std::runtime_error("Invalid grid option");
    return value;
}
} // namespace

int main(int argc, char** argv) try {
    namespace fs = std::filesystem;
    using namespace tour::terrain_grid;
    if (argc != 3 && argc != 7) {
        std::cerr << "TerrainResample SOURCE NEW_DIR [HEIGHT_WIDTH MASK_WIDTH METRES "
                     "adaptive|nearest|bilinear]\n";
        return 64;
    }
    const fs::path output = fs::absolute(argv[2]).lexically_normal();
    if (fs::exists(output))
        throw std::runtime_error("Output already exists");
    auto grid = Snapshot(argv[1]);
    if (argc == 7) {
        auto& dst = grid.target;
        dst.metres = number<float>(argv[5]);
        dst.filter = Resample(std::find(filterNames.begin(), filterNames.end(), argv[6]) -
                              filterNames.begin());
        if (!dst.setWidth(number<unsigned>(argv[3])) ||
            !dst.setMaskWidth(number<unsigned>(argv[4])) || !dst.valid())
            throw std::runtime_error("Invalid grid dimensions or filter");
    }
    auto stage = output;
    stage += ".staging";
    if (!fs::create_directory(stage))
        throw std::runtime_error("Cannot reserve staging directory");
    try {
        grid.write(stage / "grid");
        fs::rename(stage / "grid", output);
    } catch (...) {
        std::error_code ec;
        fs::remove_all(stage, ec);
        throw;
    }
    fs::remove(stage);
    return 0;
} catch (const std::exception& e) {
    std::cerr << "TerrainResample: " << e.what() << '\n';
    return 1;
}
