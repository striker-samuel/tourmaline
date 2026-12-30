// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/Asset/scene_database.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>

int main(int argc, char** argv) {
    namespace fs = std::filesystem;
    if (argc != 3) {
        std::cerr << "usage: tourscene input.tour output.scene (or reverse)\n";
        return 64;
    }
    const std::string source = argv[1], target = argv[2];
    const bool pack = fs::path(source).extension() == ".tour" && tour::IsSceneDatabase(target);
    if (!pack && !(tour::IsSceneDatabase(source) && fs::path(target).extension() == ".tour")) {
        std::cerr << "expected one .tour and one .scene path\n";
        return 64;
    }
    std::string text, error;
    if (pack) {
        std::ifstream input(source, std::ios::binary | std::ios::ate);
        const std::streamoff length = input.tellg();
        if (length < 0 || uintmax_t(length) > text.max_size()) {
            std::cerr << "cannot size " << source << '\n';
            return 1;
        }
        text.resize(size_t(length));
        if (!input.seekg(0).read(text.data(), length) ||
            input.peek() != std::char_traits<char>::eof() || input.bad()) {
            std::cerr << "cannot read " << source << '\n';
            return 1;
        }
    } else if (!tour::ReadSceneDatabase(source, text, error)) {
        std::cerr << error << '\n';
        return 1;
    }

    // Exclusive create protects both directions against accidental overwrite.
    auto* out = std::fopen(target.c_str(), "wbx");
    if (!out) {
        std::cerr << "cannot create new output " << target << '\n';
        return 1;
    }
    bool ok = pack || std::fwrite(text.data(), 1, text.size(), out) == text.size();
    ok = std::fclose(out) == 0 && ok;
    if (pack && ok) {
        std::string check;
        ok = tour::WriteSceneDatabase(target, text, error) &&
             tour::ReadSceneDatabase(target, check, error) && check == text;
    }
    if (!ok) {
        std::error_code ec;
        fs::remove(target, ec);
        std::cerr << "conversion failed for " << target << " " << error << '\n';
        return 1;
    }
    return 0;
}
