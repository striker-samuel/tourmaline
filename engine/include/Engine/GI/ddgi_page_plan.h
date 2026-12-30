// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Rendergraph/ddgi_bake_pages.h>
#include <istream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>

namespace tour::gi {

// Offline input only. Read the entire request before mutating the queue.
// Rows use the same signed grid coordinates as the cooked page names.
inline std::set<smvk::ddgi::BakePageKey> ReadDdgiPagePlan(std::istream& input) {
    std::set<smvk::ddgi::BakePageKey> result;
    std::string line;
    unsigned number = 0;
    while (std::getline(input, line)) {
        ++number;
        std::istringstream row(line.substr(0, line.find('#')));
        row >> std::ws;
        if (row.eof())
            continue;
        smvk::ddgi::BakePageKey key{};
        int cascade = -1;
        std::string extra;
        if (!(row >> key.x >> key.y >> key.z >> cascade) || cascade < 0 ||
            size_t(cascade) >= smvk::ddgi::kBakeScale.size() || (row >> extra))
            throw std::runtime_error("Expected x y z cascade (0 to 3) on DDGI plan line " +
                                     std::to_string(number));
        key.cascade = uint32_t(cascade);
        result.insert(key);
        if (result.size() > smvk::ddgi::kDdgiMaxBakedPages)
            throw std::runtime_error("DDGI plan exceeds the resident page limit");
    }
    if (!input.eof() || input.bad() || result.empty())
        throw std::runtime_error("Missing, empty or unreadable DDGI page plan");
    return result;
}
} // namespace tour::gi
