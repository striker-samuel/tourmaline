// SPDX-License-Identifier: MIT
// Check an overlay without importing sources, opening a window or starting a renderer.
#include <Engine/Asset/tour.h>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

int main() {
    const std::string input{std::istreambuf_iterator<char>(std::cin), {}};
    tour::Doc doc;
    std::string error;
    std::vector<std::string> warnings;
    if (std::cin.bad() || !tour::LoadTourFromString(input, doc, error, &warnings)) {
        std::cerr << "Invalid tour: " << error << '\n';
        return 1;
    }
    for (const auto& warning : warnings)
        std::cerr << warning << '\n';
    return warnings.empty() ? 0 : 1;
}
