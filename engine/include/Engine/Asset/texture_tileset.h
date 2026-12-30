// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Asset/pak.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace tour {
// The directory is the only resident data. A file handle belongs to a single
// request, so editor decode jobs never share a mutable stream cursor.
class TextureTileset {
    static_assert(std::endian::native == std::endian::little);
    struct Record {
        uint64_t offset{};
        uint32_t size{}, crc{};
        std::vector<uint32_t> levels;
    };
    std::filesystem::path path;
    std::unordered_map<std::string, Record> records;
    template <class T> static T at(const uint8_t* p) {
        T value;
        std::memcpy(&value, p, sizeof value);
        return value;
    }
    static bool read(std::ifstream& f, uint64_t offset, void* dest, size_t count) {
        return bool(
            f.seekg(std::streamoff(offset)).read(static_cast<char*>(dest), std::streamsize(count)));
    }

  public:
    static std::filesystem::path ForFolder(const std::filesystem::path& folder) {
        auto filename = folder.filename();
        filename += ".tileset";
        return folder / filename;
    }
    bool Open(const std::filesystem::path& file) {
        std::ifstream f(file, std::ios::binary | std::ios::ate);
        const auto length = f.tellg();
        uint8_t h[32];
        if (length < 32 || !read(f, 0, h, sizeof h) || std::memcmp(h, "TMTILE01", 8) != 0)
            return false;
        const auto count = at<uint32_t>(h + 8), bytes = at<uint32_t>(h + 12);
        const auto start = at<uint64_t>(h + 24);
        if (!count || count > 65536 || bytes > 16 * 1024 * 1024 || start < 32 ||
            start > uint64_t(length) || bytes != uint64_t(length) - start ||
            at<uint32_t>(h + 20) != 0)
            return false;
        std::vector<uint8_t> table(bytes);
        if (!read(f, start, table.data(), bytes) ||
            PakCrc32(table.data(), bytes) != at<uint32_t>(h + 16))
            return false;
        decltype(records) index;
        size_t cursor = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (bytes - cursor < 20)
                return false;
            const auto* p = table.data() + cursor;
            auto n = at<uint16_t>(p), levels = at<uint16_t>(p + 2);
            Record row;
            row.size = at<uint32_t>(p + 4);
            row.offset = at<uint64_t>(p + 8);
            row.crc = at<uint32_t>(p + 16);
            cursor += 20;
            if (!n || n > 1024 || !levels || levels > 15 || n + 4u * levels > bytes - cursor ||
                row.size < 80 + 24u * levels || row.size > (512u << 20) || row.offset < 32 ||
                row.offset % 16 || row.offset > start || row.size > start - row.offset)
                return false;
            std::string name(reinterpret_cast<const char*>(p + 20), n);
            if (name.find_first_of("/\\:") != std::string::npos ||
                name.find('\0') != std::string::npos)
                return false;
            cursor += n;
            row.levels.resize(levels);
            std::memcpy(row.levels.data(), table.data() + cursor, levels * 4);
            cursor += levels * 4;
            if (!index.emplace(std::move(name), std::move(row)).second)
                return false;
        }
        if (cursor != bytes)
            return false;
        path = file;
        records = std::move(index);
        return true;
    }
    size_t Count() const {
        return records.size();
    }
    // Bound the cache to one immutable directory. Parallel importer jobs
    // share only the index and open independent payload streams.
    static std::shared_ptr<const TextureTileset> Find(const std::filesystem::path& tile,
                                                      std::filesystem::file_time_type sourceTime) {
        const auto pack = ForFolder(tile.parent_path());
        std::error_code ec;
        const auto mt = std::filesystem::last_write_time(pack, ec);
        if (ec || mt < sourceTime)
            return {};
        const auto loose = std::filesystem::last_write_time(tile, ec);
        if (!ec && (loose > mt || loose < sourceTime))
            return {};
        static std::mutex guard;
        static std::filesystem::file_time_type stamp;
        static std::shared_ptr<const TextureTileset> cached;
        std::lock_guard lock(guard);
        if (!cached || cached->path != pack || stamp != mt) {
            auto next = std::make_shared<TextureTileset>();
            if (!next->Open(pack))
                return {};
            cached = std::move(next);
            stamp = mt;
        }
        return cached;
    }

    // Full imports preserve all KTX metadata and compressed mip bytes exactly.
    bool Read(const std::string& name, std::vector<uint8_t>& output) const {
        auto it = records.find(name);
        if (it == records.end())
            return false;
        const auto& row = it->second;
        std::ifstream f(path, std::ios::binary);
        std::vector<uint8_t> data(row.size);
        if (!read(f, row.offset, data.data(), data.size()) ||
            PakCrc32(data.data(), data.size()) != row.crc)
            return false;
        output.swap(data);
        return true;
    }

    // Stream one indexed mip into a single-level KTX2. A preview never
    // needs level zero, nor the key/value metadata or other layers.
    bool ReadMip(const std::string& name, unsigned maxSide, std::vector<uint8_t>& output) const {
        auto it = records.find(name);
        if (it == records.end() || !maxSide || maxSide > 16384)
            return false;
        std::ifstream f(path, std::ios::binary);
        return readLevel(f, it->second, maxSide, output);
    }

    static bool ReadLooseMip(const std::filesystem::path& file,
                             unsigned maxSide,
                             std::vector<uint8_t>& output) {
        std::ifstream f(file, std::ios::binary | std::ios::ate);
        const auto length = f.tellg();
        if (!maxSide || maxSide > 16384 || length < 104 || length > (512u << 20))
            return false;
        Record row;
        row.size = uint32_t(length);
        return readLevel(f, row, maxSide, output);
    }

  private:
    static bool readLevel(std::ifstream& f,
                          const Record& row,
                          unsigned maxSide,
                          std::vector<uint8_t>& output) {
        std::array<uint8_t, 80 + 15 * 24> header{};
        auto* h = header.data();
        if (!read(f, row.offset, h, 80))
            return false;
        const auto count = at<uint32_t>(h + 40);
        if (!count || count > 15 || (!row.levels.empty() && count != row.levels.size()) ||
            80 + count * 24 > row.size || !read(f, row.offset + 80, h + 80, count * 24) ||
            std::memcmp(h, "\xabKTX 20\xbb\r\n\x1a\n", 12) != 0)
            return false;
        const auto format = at<uint32_t>(h + 12), scheme = at<uint32_t>(h + 44);
        uint32_t w = at<uint32_t>(h + 20), height = at<uint32_t>(h + 24);
        if ((format != 37 && format != 43) || at<uint32_t>(h + 16) != 1 || !w || !height ||
            w > 16384 || height > 16384 || at<uint32_t>(h + 28) || at<uint32_t>(h + 32) ||
            at<uint32_t>(h + 36) != 1 || count > std::bit_width(std::max(w, height)) ||
            (scheme && scheme != 2))
            return false;
        unsigned level = 0;
        while (level + 1 < count && std::max(w, height) > maxSide) {
            ++level;
            w = std::max(1u, w / 2);
            height = std::max(1u, height / 2);
        }
        if (std::max(w, height) > maxSide)
            return false;
        const auto dfd = at<uint32_t>(h + 48), size = at<uint32_t>(h + 52);
        auto* li = h + 80 + 24 * level;
        const auto offset = at<uint64_t>(li), stored = at<uint64_t>(li + 8),
                   raw = at<uint64_t>(li + 16);
        if (dfd < 80 + 24 * count || dfd > row.size || size < 4 || size > 4096 ||
            size > row.size - dfd || offset < dfd + size || offset > row.size || !stored ||
            stored > row.size - offset || raw != 4ull * w * height || stored > raw * 2 + 1024 ||
            (!scheme && stored != raw))
            return false;
        const uint64_t dst = scheme ? 104 + size : (104 + size + 3u) & ~3u;
        std::vector<uint8_t> out(size_t(dst + stored));
        std::memcpy(out.data(), h, 56);
        auto write = [&](size_t pos, auto value) {
            std::memcpy(out.data() + pos, &value, sizeof value);
        };
        write(20, w);
        write(24, height);
        write(40, uint32_t(1));
        write(48, uint32_t(104));
        write(80, dst);
        write(88, stored);
        write(96, raw);
        if (!read(f, row.offset + dfd, out.data() + 104, size) ||
            !read(f, row.offset + offset, out.data() + dst, size_t(stored)) ||
            (!row.levels.empty() &&
             PakCrc32(out.data() + dst, size_t(stored)) != row.levels[level]))
            return false;
        output.swap(out);
        return true;
    }
};
} // namespace tour
