// SPDX-License-Identifier: MIT
#include "editor_pose_journal.h"
#include <iostream>
#include <limits>
#include <sstream>
#include <string>

int main() {
    using namespace editor::pose;
    auto bytes = [](const auto& v) {
        return std::string(reinterpret_cast<const char*>(&v), sizeof(v));
    };
    Row a{1, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -31, 5, 7, 1}};
    Row b = a;
    b.node = 2;
    Header initial{47, 0, Version, 0}, group{47, 1, Version, 2};
    std::vector<Row> out;
    auto read = [&](const std::string& data, unsigned seq = 1) {
        std::istringstream input(data);
        return Read(input, 47, seq, [](uint32_t n) { return n < 3; }, out);
    };
    if (!read(bytes(initial), 0) || !out.empty())
        return 1;
    auto pair = bytes(group) + bytes(a) + bytes(b);
    if (!read(pair) || out.size() != 2 || out[1].matrix[12] != -31)
        return 2;
    for (size_t last = 0; last < pair.size(); last++)
        if (read(pair.substr(0, last)))
            return 3;
    if (read(pair + "x") || read(pair, 2) || read(bytes(group) + bytes(a) + bytes(a)))
        return 4;
    for (Header h : {Header{41, 1, Version, 2},
                     Header{47, 1, Version + 1, 2},
                     Header{47, 1, Version, MaxRoots + 1},
                     Header{47, 1, Version, 0},
                     Header{47, 0, Version, 2}}) {
        if (read(bytes(h) + (h.count ? bytes(a) + bytes(b) : ""), unsigned(h.sequence)))
            return 5;
    }
    b.node = 3;
    if (read(bytes(group) + bytes(a) + bytes(b)))
        return 6;
    b.node = 2;
    b.matrix[3] = 1;
    if (read(bytes(group) + bytes(a) + bytes(b)))
        return 7;
    b.matrix[3] = 0;
    b.matrix[5] = std::numeric_limits<float>::quiet_NaN();
    if (read(bytes(group) + bytes(a) + bytes(b)))
        return 8;
    if (out.size() != 2 || out[0].node != 1 || out[1].node != 2 || out[1].matrix[5] != 1)
        return 9;
    std::cout << "PASS spectator journal validation and atomicity\n";
}
