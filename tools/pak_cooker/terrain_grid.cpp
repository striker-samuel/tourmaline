// SPDX-License-Identifier: MIT
#include "terrain_grid_io.h"

namespace tour::terrain_grid {
// Separable filters with integer weights. Derive indices on the whole
// field so bilinear taps on tile edges read the neighbouring source PNG.
// For reductions integrate the exact overlap with each source cell.
struct GridFilter {
    struct Tap {
        unsigned index, weight;
    };
    std::vector<Tap> taps;
    unsigned sum = 0;

    GridFilter(int64_t cell, int64_t from, int64_t to, Resample filter) {
        auto add = [&](int64_t i, int64_t weight) {
            if (weight) {
                taps.push_back({unsigned(std::clamp<int64_t>(i, 0, from - 1)), unsigned(weight)});
                sum += unsigned(weight);
            }
        };
        if (filter == Resample::Nearest) {
            add((2 * cell + 1) * from / (2 * to), 1);
        } else if (to >= from || filter == Resample::Bilinear) {
            const int64_t center = (2 * cell + 1) * from - to;
            const int64_t first = center < 0 ? -1 : center / (2 * to);
            const int64_t remainder = center - first * (2 * to);
            add(first, 2 * to - remainder);
            add(first + 1, remainder);
        } else {
            const int64_t lo = cell * from, hi = lo + from;
            for (int64_t i = lo / to; i * to < hi; ++i)
                add(i, std::min((i + 1) * to, hi) - std::max(i * to, lo));
        }
    }
};

inline void writeGridTile(const fs::path& path, int width, const std::vector<Pixel>& tile) {
    auto write = [](void* context, void* data, int n) {
        static_cast<std::ofstream*>(context)->write(static_cast<char*>(data), n);
    };
    std::ofstream out(path, std::ios::binary);
    const auto encoded =
        stbi_write_png_to_func(write, &out, width, width, 4, tile.data(), width * 4);
    out.close();
    if (!encoded || !out || decode(path, width) != tile)
        throw std::runtime_error("Cannot verify " + path.filename().string());
}

inline std::string resizeMeta(const std::vector<uint8_t>& bytes,
                       const SourceGrid& target,
                       smvk::terrain::TerrainMeta& m) {
    std::string input(bytes.begin(), bytes.end()), result, error;
    if (!smvk::terrain::ParseTerrainMetaText(input, m, error))
        throw std::runtime_error(error);
    const auto offset = (m.worldSize - target.metres) * .5f;
    const auto value = [&](std::string_view key) -> std::optional<float> {
        if (key == "worldSize")
            return target.metres;
        if (key == "originX")
            return m.originX + offset;
        if (key == "originZ")
            return m.originZ + offset;
        if (key == "hTileSize")
            return target.metres / target.tiles;
        if (key == "gBlock")
            return target.metres / target.blocks;
        return {};
    };
    for (size_t start = 0; start < input.size();) {
        auto end = input.find('\n', start);
        end = end == std::string::npos ? input.size() : end + 1;
        const auto line = std::string_view(input).substr(start, end - start);
        auto key = line.substr(0, line.find('='));
        const auto first = key.find_first_not_of(" \t");
        if (first != std::string_view::npos)
            key = key.substr(first, key.find_last_not_of(" \t") - first + 1);
        if (auto v = value(key)) {
            char text[48]{};
            const auto size = std::to_chars(text, text + sizeof(text), *v);
            if (size.ec != std::errc{})
                throw std::runtime_error("Invalid grid dimensions");
            result += key;
            result += '=';
            result.append(text, size.ptr);
            if (line.ends_with("\r\n"))
                result += "\r\n";
            else if (line.ends_with("\n"))
                result += '\n';
        } else
            result += line;
        start = end;
    }
    smvk::terrain::TerrainMeta check;
    if (!smvk::terrain::ParseTerrainMetaText(result, check, error) ||
        smvk::terrain::TilesPerAxis(check) != target.tiles ||
        smvk::terrain::BlocksPerAxis(check) != target.blocks || check.worldSize != target.metres)
        throw std::runtime_error("Invalid output terrain metadata: " + error);
    return result;
}

// Palette IDs are categorical. Remap complete four-way mixes by source
// texel, never average IDs. Decode only the runs that touch this output.
inline void resizePaint(const std::vector<uint8_t>& bytes,
                 unsigned from,
                 unsigned to,
                 const fs::path& output) {
    if (bytes.empty())
        return;
    EcotopeTable::RunIndex index;
    const auto table = EcotopeTable::Decode(bytes, from, side, &index);
    const auto nearest = [&](unsigned x) { return (2 * x + 1) * from / (2 * to); };
    auto data = table.Encode(to, side, [&](unsigned id) {
        EcotopeTable::Tile result;
        const unsigned x0 = id % to * side, z0 = id / to * side;
        // A tile is scanned in row order within each source tile. Every
        // source run is visited at most once per overlapping output tile.
        for (unsigned tz = nearest(z0) / side; tz <= nearest(z0 + side - 1) / side; ++tz)
            for (unsigned tx = nearest(x0) / side; tx <= nearest(x0 + side - 1) / side; ++tx) {
                auto runs = index[tz * from + tx];
                if (runs.empty())
                    continue;
                if (result.empty())
                    result.resize(side * side);
                unsigned end = 0;
                EcotopeMix mix{};
                for (unsigned z = 0; z < side; ++z) {
                    unsigned v = nearest(z0 + z);
                    if (v / side != tz)
                        continue;
                    // Repeated rows on enlargement must not rewind the run cursor.
                    if (z && nearest(z0 + z - 1) == v) {
                        for (unsigned x = 0; x < side; ++x)
                            if (nearest(x0 + x) / side == tx)
                                result[z * side + x] = result[(z - 1) * side + x];
                        continue;
                    }
                    for (unsigned x = 0; x < side; ++x) {
                        const unsigned u = nearest(x0 + x);
                        if (u / side != tx)
                            continue;
                        const unsigned pos = (v % side) * side + (u % side);
                        while (pos >= end) {
                            if (runs.size() < 12)
                                throw std::runtime_error("Truncated ecotope run");
                            end += unsigned(runs[0]) | (unsigned(runs[1]) << 8) |
                                   (unsigned(runs[2]) << 16) | (unsigned(runs[3]) << 24);
                            std::copy_n(runs.begin() + 4, 4, mix.index.begin());
                            std::copy_n(runs.begin() + 8, 4, mix.weight.begin());
                            runs = runs.subspan(12);
                        }
                        result[z * side + x] = mix;
                    }
                }
            }
        return result;
    });
    if (data.size() > size_t(2) * 1024 * 1024 * 1024)
        throw std::runtime_error("Resized ecotope paint exceeds the editor file limit");
    std::ofstream out(output / EcotopeTable::File, std::ios::binary);
    out.write(reinterpret_cast<const char*>(data.data()), data.size());
    out.close();
    if (!out || !matchesFile(output / EcotopeTable::File, data))
        throw std::runtime_error("Could not verify resized ecotope paint");
}

void GridCopy::write(const fs::path& output) const {
    namespace t = smvk::terrain;
    if (!original.valid() || !target.valid() || (editStep != 1 && editStep != 2 && editStep != 4) ||
        heightStamps.size() != original.tiles * original.tiles)
        throw std::runtime_error("Invalid height grid");
    // Reserve a new staging directory. Never replace a source file.
    if (!fs::create_directory(output))
        throw std::runtime_error("The grid output folder already exists");
    const auto sourceFile = [&](const fs::path& name) {
        const auto path = root / name;
        if (!fs::is_regular_file(fs::symlink_status(path)))
            throw std::runtime_error("Expected a regular terrain file: " + name.string());
        return path;
    };
    const auto text = readFile(sourceFile("terrain.meta"));
    if (fingerprint(text) != metaStamp)
        throw std::runtime_error("The terrain settings changed outside the editor");
    t::TerrainMeta meta;
    const auto updated = resizeMeta(text, target, meta);
    const auto blocks = t::BlocksPerAxis(meta);
    if (t::TilesPerAxis(meta) != original.tiles || blocks != original.blocks ||
        meta.worldSize != original.metres || maskStamps.size() != size_t(blocks) * blocks)
        throw std::runtime_error("The source grid changed");
    if (target.tiles == original.tiles && editStep == 1 && sculpt.empty()) {
        // Keep the exact PNG and metadata bytes against which an external
        // terrain edit was reviewed. No resampling buffers on this path.
        loadGrid(original.tiles, heightReaders, [&](unsigned i, unsigned x, unsigned z) {
            const auto name = t::HTileName(x, z) + ".png";
            fs::copy_file(sourceFile(name), output / name);
            if (fingerprint(readFile(output / name)) != heightStamps[i])
                throw std::runtime_error("A height tile changed outside the editor");
        });
    } else {
        const unsigned from = original.width() / editStep, to = target.width(),
                       sideIn = hSide / editStep;
        std::vector<Pixel> samples(size_t(from) * from);
        loadGrid(original.tiles, heightReaders, [&](unsigned i, unsigned tx, unsigned tz) {
            uint64_t stamp;
            auto pixels = decode(sourceFile(t::HTileName(tx, tz) + ".png"), hSide, &stamp);
            if (stamp != heightStamps[i])
                throw std::runtime_error("A height tile changed outside the editor");
            if (editStep > 1) {
                // Reconstruct exactly the grid the older scene was sculpted on
                // before applying overrides. A new cook preset must not affect it.
                tour::worldchannels::ResolutionProfile reduced;
                reduced.world = tour::worldchannels::Resolution(editStep);
                const auto bytes =
                    terraincook::CookHeights({reinterpret_cast<const uint8_t*>(pixels.data()),
                                              pixels.size() * sizeof(Pixel)},
                                             hSide,
                                             reduced);
                std::memcpy(pixels.data(), bytes.data(), bytes.size());
            }
            for (unsigned z = 0; z < sideIn; ++z)
                std::copy_n(
                    &pixels[z * sideIn], sideIn, &samples[(tz * sideIn + z) * from + tx * sideIn]);
        });
        for (const auto& [index, value] : sculpt) {
            auto& sample = samples.at(index);
            sample.r = uint8_t(value >> 8);
            sample.g = uint8_t(value);
        }
        const auto nearest = [from, to](unsigned i) { return (2 * i + 1) * from / (2 * to); };
        std::vector<GridFilter> axis;
        axis.reserve(to);
        for (unsigned i = 0; i < to; ++i)
            axis.emplace_back(i, from, to, target.filter);
        loadGrid(target.tiles, heightReaders, [&](unsigned, unsigned tx, unsigned tz) {
            std::vector<Pixel> tile(size_t(hSide) * hSide);
            for (int z = 0; z < hSide; ++z) {
                const auto& row = axis[tz * hSide + z];
                for (int x = 0; x < hSide; ++x) {
                    const auto& col = axis[tx * hSide + x];
                    uint64_t total = 0;
                    for (unsigned j = 0; j < row.taps.size(); ++j) {
                        const auto [v, wz] = row.taps[j];
                        for (unsigned k = 0; k < col.taps.size(); ++k) {
                            const auto [u, wx] = col.taps[k];
                            const auto p = samples[v * from + u];
                            total += uint64_t(p.r * 256u + p.g) * wz * wx;
                        }
                    }
                    const auto area = col.sum * row.sum;
                    const auto height = (total + area / 2) / area;
                    // Keep the reserved B/A lanes from the nearest source sample.
                    const auto p =
                        samples[nearest(tz * hSide + z) * from + nearest(tx * hSide + x)];
                    tile[z * hSide + x] = Pixel(uint8_t(height >> 8), uint8_t(height), p.b, p.a);
                }
            }
            const auto path = output / (t::HTileName(tx, tz) + ".png");
            writeGridTile(path, hSide, tile);
        });
    }
    const auto paintBytes = EcotopeTable::Read(root);
    if (fingerprint(paintBytes) != paintStamp)
        throw std::runtime_error("The ecotope table changed outside the editor");
    if (blocks == target.blocks) {
        loadGrid(blocks, maskReaders, [&](unsigned i, unsigned x, unsigned z) {
            const auto file = t::STileName(x, z) + ".png";
            fs::copy_file(sourceFile(file), output / file);
            if (fingerprint(readFile(output / file)) != maskStamps[i])
                throw std::runtime_error("A mask changed outside the editor");
        });
        if (!paintBytes.empty()) {
            fs::copy_file(sourceFile(EcotopeTable::File), output / EcotopeTable::File);
            if (!matchesFile(output / EcotopeTable::File, paintBytes))
                throw std::runtime_error("The ecotope table changed outside the editor");
        }
    } else {
        const auto first = sourceFile(t::STileName(0, 0) + ".png");
        const auto commonBytes = readFile(first);
        const auto common = decodeBytes(first, side, commonBytes);
        std::vector<std::vector<Pixel>> unique(size_t(blocks) * blocks);
        std::vector<const Pixel*> planes(unique.size(), common.data());
        loadGrid(blocks, maskReaders, [&](unsigned i, unsigned x, unsigned z) {
            const auto file = sourceFile(t::STileName(x, z) + ".png");
            auto bytes = readFile(file);
            if (fingerprint(bytes) != maskStamps[i])
                throw std::runtime_error("A mask changed outside the editor");
            if (bytes != commonBytes) {
                unique[i] = decodeBytes(file, side, bytes);
                planes[i] = unique[i].data();
            }
        });
        std::vector<GridFilter> axis;
        axis.reserve(target.maskWidth());
        for (unsigned x = 0; x < target.maskWidth(); ++x)
            axis.emplace_back(x, blocks * side, target.maskWidth(), target.filter);
        loadGrid(target.blocks, maskReaders, [&](unsigned, unsigned tx, unsigned tz) {
            std::vector<Pixel> tile(size_t(side) * side);
            for (unsigned z = 0; z < side; ++z) {
                const auto& row = axis[tz * side + z];
                for (unsigned x = 0; x < side; ++x) {
                    const auto& col = axis[tx * side + x];
                    const uint64_t area = uint64_t(row.sum) * col.sum;
                    std::array<uint64_t, 4> sum{};
                    for (const auto [v, wz] : row.taps)
                        for (const auto [u, wx] : col.taps) {
                            const auto p =
                                planes[v / side * blocks + u / side][v % side * side + u % side];
                            for (unsigned c = 0; c < 4; ++c)
                                sum[c] += uint64_t(p[c]) * wz * wx;
                        }
                    for (unsigned c = 0; c < 4; ++c)
                        tile[z * side + x][c] = uint8_t((sum[c] + area / 2) / area);
                }
            }
            writeGridTile(output / (t::STileName(tx, tz) + ".png"), side, tile);
        });
        resizePaint(paintBytes, blocks, target.blocks, output);
    }
    // These are the terrain cook inputs. The graphs referenced by
    // world.effects keep their registry IDs and are shared with the source.
    for (const auto* name : {"ecotopes.placement",
                             "spline.placement",
                             terraincook::RoadLayers::File,
                             "world.effects",
                             "surfaces.bin",
                             "rivers.bin"}) {
        if (fs::exists(root / name))
            fs::copy_file(sourceFile(name), output / name);
    }
    if (fs::exists(output / terraincook::RoadLayers::File)) {
        const auto layers = terraincook::RoadLayers::Read(
            root, meta, EcotopeTable::DecodeRows(paintBytes, blocks, side).rows.size());
        for (const auto& shape : layers.Shapes())
            fs::copy_file(sourceFile(shape), output / shape, fs::copy_options::skip_existing);
    }
    std::ofstream out(output / "terrain.meta", std::ios::binary);
    if (target.tiles == original.tiles && target.blocks == original.blocks &&
        target.metres == original.metres)
        out.write(reinterpret_cast<const char*>(text.data()), std::streamsize(text.size()));
    else
        out.write(updated.data(), std::streamsize(updated.size()));
    out.close();
    if (!out)
        throw std::runtime_error("Cannot write terrain metadata");
}

} // namespace tour::terrain_grid
