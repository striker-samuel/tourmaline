// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Asset/compression.h>
#include <Engine/Placement/placement_audio_runtime.h>
#include <algorithm>
#include <bit>
#include <cstring>
#include <tuple>

namespace tour {
namespace {
constexpr uint32_t MaxInput = 96u << 20;
constexpr uint32_t MaxPacked = 16u << 20;
constexpr uint32_t MaxTiles = 256;
constexpr uint32_t AudioFormatTag = 0x31415054; // TPA1

// Same field order for both directions. No addresses, vector headers,
// bool padding or implementation-specific glm layouts on disk.
struct Writer {
    std::vector<uint8_t> bytes;
    bool ok = true;
    void word(uint32_t value) {
        if (bytes.size() > MaxInput - 4) {
            ok = false;
            return;
        }
        const auto i = bytes.size();
        bytes.resize(i + 4);
        std::memcpy(bytes.data() + i, &value, 4);
    }
    void value(float x) {
        word(std::bit_cast<uint32_t>(x));
        ok &= std::isfinite(x);
    }
    void value(uint32_t x) {
        word(x);
    }
    void value(glm::vec2 v) {
        value(v.x);
        value(v.y);
    }
    void value(glm::vec3 v) {
        value(v.x);
        value(v.y);
        value(v.z);
    }
    template <class T> void array(const std::vector<T>& data) {
        if (data.size() > MaxInput / sizeof(T)) {
            ok = false;
            return;
        }
        word(uint32_t(data.size()));
        for (auto v : data) {
            if (!ok)
                return;
            value(v);
        }
    }
};

struct Reader {
    std::span<const uint8_t> bytes;
    bool ok = true;
    uint32_t word() {
        if (bytes.size() < 4) {
            ok = false;
            return 0;
        }
        uint32_t w;
        std::memcpy(&w, bytes.data(), 4);
        bytes = bytes.subspan(4);
        return w;
    }
    void value(float& x) {
        x = std::bit_cast<float>(word());
        ok &= std::isfinite(x);
    }
    void value(uint32_t& x) {
        x = word();
    }
    void value(glm::vec2& v) {
        value(v.x);
        value(v.y);
    }
    void value(glm::vec3& v) {
        value(v.x);
        value(v.y);
        value(v.z);
    }
    template <class T> void array(std::vector<T>& data) {
        const size_t n = word();
        constexpr size_t stride = std::is_same_v<T, glm::vec3>   ? 12
                                  : std::is_same_v<T, glm::vec2> ? 8
                                                                 : 4;
        if (!ok || n > bytes.size() / stride) {
            ok = false;
            return;
        }
        data.resize(n);
        for (auto& v : data)
            value(v);
    }
};

template <class IO, class T> void maskFields(IO& io, T& m) {
    io.value(m.width);
    io.value(m.height);
    io.value(m.channels);
    io.value(m.origin);
    io.value(m.spacing);
    io.array(m.weights);
}
template <class IO, class T> void gridFields(IO& io, T& g) {
    io.value(g.origin);
    io.value(g.extent);
    io.value(g.cellsX);
    io.value(g.cellsZ);
}
template <class IO, class T> void terrainFields(IO& io, T& h) {
    io.value(h.width);
    io.value(h.height);
    io.value(h.origin);
    io.value(h.spacing);
    io.array(h.heights);
}
template <class IO, class T> void configFields(IO& io, T& c) {
    io.value(c.candidatesPerTile);
    io.value(c.minSpacing);
    io.value(c.minScale);
    io.value(c.maxScale);
    io.value(c.densityScale);
    io.value(c.slopeThresholdDeg);
}
template <class IO, class T> void instructionFields(IO& io, T& f) {
    io.value(f.a);
    io.value(f.b);
    for (auto& p : f.params)
        io.value(p);
}

bool validCounts(uint32_t tiles, uint32_t candidates) {
    return tiles && tiles <= MaxTiles && candidates && candidates <= 65536 &&
           candidates * tiles <= (1u << 20);
}
bool validRange(glm::vec2 spacing) {
    return spacing.x > 0 && spacing.y > 0;
}

bool resolve(Reader& in, std::vector<glm::vec3>& positions) {
    if (in.word() != AudioFormatTag)
        return false;
    const auto node = in.word();
    const auto prototype = in.word();
    const auto limit = in.word();
    float density, offset;
    in.value(density);
    in.value(offset);
    if (!in.ok || limit == 0 || limit > 512 || density < 0 || density > 1)
        return false;
    PlacementSystem::LayerBinding layer;
    auto& p = layer.program;
    p.graphSeed = in.word();
    p.graphSeed |= uint64_t(in.word()) << 32;
    p.nodeId = in.word();
    p.acceptIndex = in.word();
    const auto instructions = in.word();
    if (instructions > 4096 || p.acceptIndex >= instructions)
        return false;
    for (uint32_t i = 0; i < instructions; ++i) {
        FieldInstr f;
        f.op = FieldOp(in.word());
        instructionFields(in, f);
        if (!in.ok || f.op > FieldOp::EcotopeMask ||
            ((f.op >= FieldOp::Add && f.op <= FieldOp::Invert) && f.a >= i) ||
            ((f.op >= FieldOp::Add && f.op <= FieldOp::Max) && f.b >= i))
            return false;
        p.instrs.push_back(f);
    }
    configFields(in, layer.config);
    layer.config.slopeToRock = in.word() != 0;
    const uint32_t protos = in.word();
    if (!in.ok || protos > 4096 || (prototype != UINT32_MAX && prototype >= protos))
        return false;
    for (uint32_t i = 0; i < protos; ++i) {
        Prototype proto;
        in.value(proto.weight);
        in.value(proto.collisionRadius);
        if (!in.ok || proto.weight < 0)
            return false;
        layer.prototypes.add(std::move(proto));
    }
    layer.domainKind = DomainKind(in.word());
    const uint32_t count = in.word();
    const auto n = layer.config.candidatesPerTile;
    if (!validCounts(count, n) || (count > 1 && layer.domainKind != DomainKind::Heightfield) ||
        uint64_t(count) * n * instructions > (1ull << 28))
        return false;
    const float spacing = layer.config.minSpacing;
    layer.config.minSpacing = 0;
    std::vector<RenderInstance> all;
    std::vector<StableID> ids;
    for (uint32_t t = 0; t < count; ++t) {
        const TileID tile{int32_t(in.word()), int32_t(in.word()), int32_t(in.word())};
        GridDomain grid;
        HeightfieldData field;
        HeightfieldDomain domain;
        PlacementMeshData mesh;
        PlacementPointCloudData points;
        EcotopeMaskData mask;
        layer.ecotope = nullptr;
        if (in.word()) {
            maskFields(in, mask);
            if (!in.ok || !mask.valid() || mask.channels > 256 || !validRange(mask.spacing) ||
                uint64_t(mask.width) * mask.height > MaxInput / 4)
                return false;
            layer.ecotope = &mask;
        }
        switch (layer.domainKind) {
        case DomainKind::Grid:
            gridFields(in, grid);
            if (!grid.cellsX || !grid.cellsZ || !validRange(grid.extent))
                return false;
            layer.grid = &grid;
            break;
        case DomainKind::PointCloud:
            points.tile = tile;
            in.array(points.positions);
            in.array(points.normals);
            if (!points.valid() || points.positions.size() != n)
                return false;
            layer.pointCloud = &points;
            break;
        case DomainKind::MeshSurface:
            in.array(mesh.positions);
            in.array(mesh.normals);
            in.array(mesh.uvs);
            in.array(mesh.indices);
            if (!in.ok || !mesh.triangleCount() || mesh.indices.size() % 3 ||
                (!mesh.normals.empty() && mesh.normals.size() != mesh.positions.size()) ||
                (!mesh.uvs.empty() && mesh.uvs.size() != mesh.positions.size()))
                return false;
            for (auto index : mesh.indices)
                if (index >= mesh.positions.size())
                    return false;
            BuildMeshAliasTable(mesh);
            layer.mesh = &mesh;
            break;
        case DomainKind::Heightfield:
            in.value(domain.extentMin);
            in.value(domain.extentMax);
            terrainFields(in, field);
            if (!field.valid() || !validRange(field.spacing) ||
                !validRange(domain.extentMax - domain.extentMin))
                return false;
            domain.field = &field;
            layer.heightfield = &domain;
            break;
        default:
            return false;
        }
        if (!in.ok)
            return false;
        std::vector<StableID> local;
        auto rows = EvaluateTile(layer, tile, &local);
        for (auto& row : rows)
            row.customB += t * n;
        all.insert(all.end(), rows.begin(), rows.end());
        ids.insert(ids.end(), local.begin(), local.end());
    }
    if (!in.ok || !in.bytes.empty())
        return false;
    if (spacing > 0 && all.size() > 1)
        ApplyMinDistance(all, ids, spacing, {});
    using Candidate = std::tuple<uint32_t, float, float, float>;
    std::vector<Candidate> heap;
    heap.reserve(limit);
    for (const auto& point : all) {
        if (prototype != UINT32_MAX && prototype != point.prototypeId)
            continue;
        const auto v = point.position + glm::vec3(0, offset, 0);
        if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z))
            return false;
        auto rank = HashMix32(node, point.stableLow);
        rank = HashMix32(rank, point.customB);
        rank = HashMix32(rank, std::bit_cast<uint32_t>(v.x));
        rank = HashMix32(rank, std::bit_cast<uint32_t>(v.z));
        if (double(rank) >= double(density) * 4294967296.0)
            continue;
        Candidate candidate{rank, v.x, v.y, v.z};
        if (heap.size() == limit) {
            if (candidate >= heap.front())
                continue;
            std::pop_heap(heap.begin(), heap.end());
            heap.pop_back();
        }
        heap.push_back(candidate);
        std::push_heap(heap.begin(), heap.end());
    }
    std::sort_heap(heap.begin(), heap.end());
    for (const auto& [rank, x, y, z] : heap)
        positions.emplace_back(x, y, z);
    return true;
}
} // namespace

bool CompilePlacementAudio(uint64_t graph,
                           const PlacementSystem::LayerBinding& layer,
                           std::span<const AudioTileInput> tiles,
                           std::span<const PlacementAudioOutput> outputs,
                           std::vector<PlacedSound>& scene) {
    const auto& p = layer.program;
    if (!graph || !p.valid() || p.instrs.size() > 4096 || layer.spline || outputs.empty() ||
        tiles.empty() || tiles.size() > MaxTiles ||
        !validCounts(uint32_t(tiles.size()), layer.config.candidatesPerTile) ||
        uint64_t(tiles.size()) * layer.config.candidatesPerTile * p.instrs.size() > (1ull << 28) ||
        layer.prototypes.size() > 4096 || scene.size() + outputs.size() > MaxPlacedSounds)
        return false;
    Writer buffer;
    buffer.word(AudioFormatTag);
    for (int i = 0; i < 5; ++i)
        buffer.word(0);
    buffer.word(uint32_t(p.graphSeed));
    buffer.word(uint32_t(p.graphSeed >> 32));
    buffer.word(p.nodeId);
    buffer.word(p.acceptIndex);
    buffer.word(uint32_t(p.instrs.size()));
    for (const auto& f : p.instrs) {
        buffer.word(uint32_t(f.op));
        instructionFields(buffer, f);
    }
    configFields(buffer, layer.config);
    buffer.word(layer.config.slopeToRock);
    buffer.word(uint32_t(layer.prototypes.size()));
    for (const auto& proto : layer.prototypes.all()) {
        buffer.value(proto.weight);
        buffer.value(proto.collisionRadius);
    }
    buffer.word(uint32_t(layer.domainKind));
    buffer.word(uint32_t(tiles.size()));
    for (auto& t : tiles) {
        buffer.word(t.tile.x);
        buffer.word(t.tile.y);
        buffer.word(t.tile.z);
        const auto* mask = t.mask ? t.mask : layer.ecotope;
        buffer.word(mask != nullptr);
        if (mask)
            maskFields(buffer, *mask);
        switch (layer.domainKind) {
        case DomainKind::Grid:
            if (!layer.grid)
                return false;
            gridFields(buffer, *layer.grid);
            break;
        case DomainKind::PointCloud:
            if (!layer.pointCloud || !layer.pointCloud->valid() ||
                layer.pointCloud->pointCount() != layer.config.candidatesPerTile)
                return false;
            buffer.array(layer.pointCloud->positions);
            buffer.array(layer.pointCloud->normals);
            break;
        case DomainKind::MeshSurface:
            if (!layer.mesh || !layer.mesh->triangleCount())
                return false;
            buffer.array(layer.mesh->positions);
            buffer.array(layer.mesh->normals);
            buffer.array(layer.mesh->uvs);
            buffer.array(layer.mesh->indices);
            break;
        case DomainKind::Heightfield: {
            const auto* h = t.terrain.field ? &t.terrain : layer.heightfield;
            if (!h || !h->field || !h->field->valid())
                return false;
            buffer.value(h->extentMin);
            buffer.value(h->extentMax);
            terrainFields(buffer, *h->field);
            break;
        }
        default:
            return false;
        }
        if (!buffer.ok)
            return false;
    }
    std::vector<PlacedSound> pending;
    for (const auto& out : outputs) {
        PlacedSound sound{graph, out.bed, out.sound, {}, out.gain, out.inner, out.outer};
        if (!ValidPlacedSound(sound) || out.limit < 1 || out.limit > 512 || out.prototype < -1 ||
            (out.prototype >= 0 && size_t(out.prototype) >= layer.prototypes.size()) ||
            !std::isfinite(out.offset) || !(out.density >= 0 && out.density <= 1))
            return false;
        const uint32_t fields[] = {out.node,
                                   uint32_t(out.prototype),
                                   uint32_t(out.limit),
                                   std::bit_cast<uint32_t>(out.density),
                                   std::bit_cast<uint32_t>(out.offset)};
        std::memcpy(buffer.bytes.data() + 4, fields, sizeof(fields));
        std::vector<uint8_t> compressed;
        if (!smvk::Lz4Compress(buffer.bytes, compressed) || compressed.size() > MaxPacked - 4)
            return false;
        const uint32_t size = uint32_t(buffer.bytes.size());
        std::string packed(reinterpret_cast<const char*>(&size), 4);
        packed.append(reinterpret_cast<const char*>(compressed.data()), compressed.size());
        sound.program = UnpackPlacementAudio(packed);
        pending.push_back(std::move(sound));
    }
    for (auto& s : pending)
        scene.push_back(std::move(s));
    return true;
}

std::string UnpackPlacementAudio(std::string_view packed) {
    constexpr char digits[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(packed.size() * 2);
    for (uint8_t b : packed) {
        hex.push_back(digits[b >> 4]);
        hex.push_back(digits[b & 15]);
    }
    return hex;
}
bool PackPlacementAudio(std::string_view hex, std::string& packed) {
    if (hex.size() <= 8 || hex.size() % 2 || hex.size() > MaxPacked * 2)
        return false;
    auto digit = [](char c) {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
    };
    packed.clear();
    packed.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        const int hi = digit(hex[i]), lo = digit(hex[i + 1]);
        if (hi < 0 || lo < 0)
            return false;
        packed.push_back(char((hi << 4) | lo));
    }
    return true;
}

bool ResolvePlacementAudio(std::string_view packed, std::vector<glm::vec3>& positions) {
    if (packed.size() <= 4 || packed.size() > MaxPacked)
        return false;
    uint32_t size;
    std::memcpy(&size, packed.data(), 4);
    if (!size || size > MaxInput)
        return false;
    std::vector<uint8_t> data;
    if (!smvk::Lz4Decompress(
            {reinterpret_cast<const uint8_t*>(packed.data() + 4), packed.size() - 4}, size, data))
        return false;
    Reader in{data};
    std::vector<glm::vec3> result;
    if (!resolve(in, result))
        return false;
    positions.swap(result);
    return true;
}
} // namespace tour
