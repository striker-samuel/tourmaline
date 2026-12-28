// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Renderer/mesh.h>
#include <array>
#include <bit>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace tour::vertex_colors {
// This is authoring metadata only. The cooker packs the resulting MeshVertex
// into the normal shading stream. Vertex order is importer dependent, so never
// replay a mask by vertex count alone. Colours are deliberately not identity.
using VertexKey = std::array<uint32_t, 8>;
inline VertexKey key(const MeshVertex& v) {
    return {std::bit_cast<uint32_t>(v.pos.x),
            std::bit_cast<uint32_t>(v.pos.y),
            std::bit_cast<uint32_t>(v.pos.z),
            std::bit_cast<uint32_t>(v.texCoord.x),
            std::bit_cast<uint32_t>(v.texCoord.y),
            std::bit_cast<uint32_t>(v.normal.x),
            std::bit_cast<uint32_t>(v.normal.y),
            std::bit_cast<uint32_t>(v.normal.z)};
}
struct VertexHash {
    size_t operator()(const VertexKey& k) const {
        uint64_t hash = 14695981039346656037ull;
        for (auto x : k)
            hash = (hash ^ x) * 1099511628211ull;
        return size_t(hash);
    }
};
inline uint64_t topology(const MeshData& mesh) {
    uint64_t hash = 14695981039346656037ull;
    auto add = [&](uint32_t x) { hash = (hash ^ x) * 1099511628211ull; };
    add(uint32_t(mesh.vertices.size()));
    for (const auto& v : mesh.vertices)
        for (auto x : key(v))
            add(x);
    for (auto i : mesh.indices)
        add(i);
    return hash;
}
inline uint32_t pack(glm::vec4 value) {
    return smvk::vertexpack::PackColorUnorm8(value);
}
inline std::string encode(const MeshData& mesh, std::span<const uint32_t> replacement = {}) {
    if (!replacement.empty() && replacement.size() != mesh.vertices.size())
        return {};
    std::string out;
    out.reserve(16 + mesh.vertices.size() * 8);
    auto append = [&](uint64_t value, int digits) {
        for (int i = digits - 1; i >= 0; --i)
            out.push_back("0123456789abcdef"[(value >> (i * 4)) & 15]);
    };
    append(topology(mesh), 16);
    for (size_t i = 0; i < mesh.vertices.size(); ++i)
        append(replacement.empty() ? pack(mesh.vertices[i].color) : replacement[i], 8);
    return out;
}
inline bool valid(std::string_view text) {
    return text.size() >= 24 && text.size() % 8 == 0 &&
           text.find_first_not_of("0123456789abcdef") == text.npos;
}
inline uint64_t word(std::string_view hex) {
    uint64_t n = 0;
    for (char c : hex)
        n = (n << 4) | uint64_t(c <= '9' ? c - '0' : c - 'a' + 10);
    return n;
}
inline bool matches(const MeshData& mesh, std::string_view text) {
    return mesh.skin.empty() && text.size() == 16 + 8 * mesh.vertices.size() && valid(text) &&
           word(text.substr(0, 16)) == topology(mesh);
}
inline bool apply(MeshData& mesh, std::string_view text) {
    if (!matches(mesh, text))
        return false;
    text.remove_prefix(16);
    for (auto& v : mesh.vertices) {
        v.color = glm::unpackUnorm4x8(uint32_t(word(text.substr(0, 8))));
        text.remove_prefix(8);
    }
    return true;
}
} // namespace tour::vertex_colors
