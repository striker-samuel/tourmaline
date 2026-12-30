// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <istream>
#include <iterator>
#include <set>
#include <vector>

namespace editor::pose {
// Local process pair on the same host. This is a transient native-endian
// gesture stream and has no bearing on the scene serialization format.
struct Header {
    uint64_t identity;
    uint64_t sequence;
    uint32_t version;
    uint32_t count;
};
struct Row {
    uint32_t node;
    float matrix[16];
};
static_assert(sizeof(Header) == 24 && sizeof(Row) == 68);
constexpr uint32_t MaxRoots = 16384;
constexpr uint32_t Version = 1;

inline bool Valid(const Row& r) {
    return std::all_of(std::begin(r.matrix),
                       std::end(r.matrix),
                       [](float v) { return std::isfinite(v); }) &&
           r.matrix[3] == 0 && r.matrix[7] == 0 && r.matrix[11] == 0 && r.matrix[15] == 1;
}

// Do not expose a prefix of a malformed gesture to the live hierarchy.
template <class Live>
bool Read(std::istream& in,
          uint64_t identity,
          uint64_t sequence,
          Live live,
          std::vector<Row>& out) {
    Header header{};
    if (!in.read(reinterpret_cast<char*>(&header), sizeof(header)) || header.identity != identity ||
        header.version != Version || header.sequence != sequence || header.count > MaxRoots ||
        (sequence == 0) != (header.count == 0))
        return false;
    std::set<uint32_t> nodes;
    std::vector<Row> rows(header.count);
    for (auto& row : rows) {
        if (!in.read(reinterpret_cast<char*>(&row), sizeof(row)) || !live(row.node) ||
            !nodes.insert(row.node).second || !Valid(row))
            return false;
    }
    if (in.peek() != std::char_traits<char>::eof() || in.bad())
        return false;
    out.swap(rows);
    return true;
}
} // namespace editor::pose
