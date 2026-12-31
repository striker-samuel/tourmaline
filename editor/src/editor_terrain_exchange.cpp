// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_terrain_exchange.h"
#include "editor_asset_dcc.h"
#include <fstream>
#include <nlohmann/json.hpp>
#include <stdexcept>

namespace editor {
namespace {
namespace fs = std::filesystem;
std::string utf8(const fs::path& path) {
    const auto text = path.generic_u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}
nlohmann::json execute(const TerrainExchange& job,
                       const fs::path& stage,
                       std::vector<std::string> args) {
    // Review and patch must use the same height conversion.
    if (job.photoshop && args.front() == "import")
        args.push_back("--photoshop");
    const auto file = stage / "result.json";
    args.insert(args.end(), {"--report", utf8(file)});
    std::string error;
    const bool ok = RunDccPython(utf8(job.script), args, error);
    std::ifstream input(file);
    if (!input || input.peek() == std::ifstream::traits_type::eof())
        throw std::runtime_error(
            error + " Check Python, NumPy and Pillow. Set TOURMALINE_PYTHON to the interpreter.");
    const auto result = nlohmann::json::parse(input);
    if (!ok || result.contains("error"))
        throw std::runtime_error(result.value("error", error));
    return result;
}
} // namespace

TerrainExchangeReport TerrainExchange::run(const fs::path& source,
                                           const fs::path& stage,
                                           bool exporting) const {
    // Every import must be either a dry run or a reviewed patch. The CLI
    // also has an in-place operation which the editor must never invoke.
    TerrainExchangeReport out;
    if (exporting) {
        std::vector<std::string> args{"export", utf8(source), utf8(folder)};
        if (metres)
            args.push_back("--metres");
        if (flipZ)
            args.push_back("--flip-z");
        if (!masks)
            args.insert(args.end(), {"--layers", "height"});
        const auto result = execute(*this, stage, std::move(args));
        out.heightWidth = result.at("height").at("width").get<unsigned>();
        if (masks)
            out.maskWidth = result.at("blend").at("width").get<unsigned>();
    } else {
        const auto result =
            execute(*this, stage, {"import", utf8(source), utf8(folder), "--dry-run"});
        out.review = result.at("review").get<std::string>();
        out.tiles = result.at("tiles").size();
        const auto& counts = result.at("changed_pixels");
        constexpr std::array layers{"height", "blend", "attribute_g", "attribute_b", "coverage"};
        for (size_t i = 0; i < layers.size(); ++i)
            out.samples[i] = counts.value(layers[i], uint64_t{});
    }
    return out;
}

void TerrainExchange::patch(const fs::path& destination,
                            const fs::path& stage,
                            const TerrainExchangeReport& accepted) const {
    if (!accepted.tiles || accepted.review.empty() || destination.parent_path() != stage)
        throw std::runtime_error("Review the terrain changes first");
    const auto patchDir = stage / "patch";
    const auto result = execute(*this,
                                stage,
                                {"import",
                                 utf8(destination),
                                 utf8(folder),
                                 "--patch-out",
                                 utf8(patchDir),
                                 "--review",
                                 accepted.review});
    if (result.at("review") != accepted.review || result.at("tiles").size() != accepted.tiles)
        throw std::runtime_error("Terrain review changed");
    size_t written = 0;
    for (const auto& item : fs::directory_iterator(patchDir)) {
        const auto name = item.path().filename();
        const auto target = destination / name;
        const auto text = name.generic_string();
        if ((!text.starts_with("h_") && !text.starts_with("m_")) || name.extension() != ".png" ||
            !fs::is_regular_file(item.symlink_status()) ||
            !fs::is_regular_file(fs::symlink_status(target)))
            throw std::runtime_error("Unexpected tile in terrain patch");
        fs::copy_file(item.path(), target, fs::copy_options::overwrite_existing);
        ++written;
    }
    if (written != accepted.tiles)
        throw std::runtime_error("Incomplete terrain patch");
}
} // namespace editor
