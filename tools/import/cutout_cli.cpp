// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <source_import/gltf.h>

#include <charconv>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
void Usage() {
    std::cout << "CutoutMips input.png output.ktx2 [--cutoff 0.5] [--grid 1x1]\n"
                 "  [--min-cell 4] [--samples 4096] [--format rgba8|bc3|bc7 | --alpha-mask SIDE] "
                 "[--force]\n"
                 "Input is sRGB colour with linear alpha. Grid counts columns x rows.\n"
                 "Stop below --min-cell texels on either cell axis. Zero disables correction.\n"
                 "--samples is the longest side of the bilinear sampling grid (1..8192).\n"
                 "--alpha-mask writes a linear R8 mip chain whose longest side fits SIDE.\n"
                 "Standard output is CSV coverage before block compression.\n";
}

template <class T> T Number(std::string_view text) {
    T value{};
    auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || end != text.data() + text.size())
        throw std::invalid_argument("Invalid number: " + std::string(text));
    return value;
}
} // namespace

int main(int argc, char** argv) try {
    namespace fs = std::filesystem;
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        Usage();
        return 0;
    }
    if (argc < 3) {
        Usage();
        return 64;
    }
    const fs::path src = argv[1], dst = argv[2];
    tour::CutoutMipSettings cfg;
    auto format = KtxEncodeFormat::Rgba8;
    bool force = false, explicitFormat = false;
    for (int i = 3; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg == "--force") {
            force = true;
            continue;
        }
        if (++i == argc)
            throw std::invalid_argument("Missing value for " + std::string(arg));
        std::string_view v = argv[i];
        if (arg == "--cutoff")
            cfg.cutoff = Number<float>(v);
        else if (arg == "--min-cell")
            cfg.minCellSize = Number<uint32_t>(v);
        else if (arg == "--samples")
            cfg.sampleSize = Number<uint32_t>(v);
        else if (arg == "--grid") {
            auto pos = v.find('x');
            if (pos == v.npos)
                throw std::invalid_argument("Expected --grid columnsxrows");
            cfg.columns = Number<uint32_t>(v.substr(0, pos));
            cfg.rows = Number<uint32_t>(v.substr(pos + 1));
        } else if (arg == "--alpha-mask") {
            cfg.alphaMaskMaxSide = Number<uint32_t>(v);
            if (!cfg.alphaMaskMaxSide)
                throw std::invalid_argument("Expected a positive alpha mask side");
        } else if (arg == "--format") {
            explicitFormat = true;
            if (!KtxEncodeFormatFromName(std::string(v), format) ||
                (format != KtxEncodeFormat::Rgba8 && format != KtxEncodeFormat::Bc3 &&
                 format != KtxEncodeFormat::Bc7))
                throw std::invalid_argument("Expected --format rgba8, bc3 or bc7");
        } else
            throw std::invalid_argument("Unknown option: " + std::string(arg));
    }
    if (explicitFormat && cfg.alphaMaskMaxSide)
        throw std::invalid_argument("Choose either --format or --alpha-mask");
    if (dst.extension() != ".ktx2")
        throw std::invalid_argument("Output extension must be .ktx2");
    if (fs::exists(dst) && (!force || fs::equivalent(src, dst)))
        throw std::runtime_error("Output exists. Choose another file or use --force");
    std::ifstream input(src, std::ios::binary | std::ios::ate);
    const auto size = input.tellg();
    if (size <= 0 || size > 512 * 1024 * 1024)
        throw std::runtime_error("Cannot open input or file exceeds 512 MiB");
    std::vector<uint8_t> bytes(static_cast<size_t>(size)), result;
    if (!input.seekg(0).read(reinterpret_cast<char*>(bytes.data()), size))
        throw std::runtime_error("Cannot read input");
    TextureSourceInfo info{};
    if (!ProbeTextureSource(bytes.data(), bytes.size(), info) || info.isKtx2 ||
        (info.components != 2 && info.components != 4))
        throw std::runtime_error("Input must be a source image with an alpha channel");
    std::vector<tour::CutoutMipSample> report;
    cfg.report = &report;
    std::string err;
    if (!TranscodeImageToKtx2(
            bytes.data(), bytes.size(), true, src.string(), result, err, format, 0, &cfg))
        throw std::runtime_error(err);
    std::ofstream out(dst, std::ios::binary);
    out.write(reinterpret_cast<const char*>(result.data()), result.size());
    out.close();
    if (!out)
        throw std::runtime_error("Cannot write " + dst.string());
    std::cout << "level,column,row,width,height,target,before,after,scale\n";
    for (const auto& r : report)
        std::cout << r.level << ',' << r.column << ',' << r.row << ',' << r.width << ',' << r.height
                  << ',' << r.target << ',' << r.before << ',' << r.after << ',' << r.scale << '\n';
    return 0;
} catch (const std::invalid_argument& e) {
    std::cerr << "CutoutMips: " << e.what() << '\n';
    return 64;
} catch (const std::exception& e) {
    std::cerr << "CutoutMips: " << e.what() << '\n';
    return 1;
}
