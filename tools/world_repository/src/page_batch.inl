// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Authoring only. Runtime map pages use the cooked SMPA manifest directly.
PageManifest PlanPageReads(const Level& level,
                           std::span<const Scope> requested,
                           int64_t snapshot,
                           std::vector<PageEntry> entries,
                           uint32_t budget) {
    valid(level);
    require(!entries.empty() && entries.size() <= MaxScopes && entries.size() == requested.size() &&
                snapshot >= 0 && budget && budget <= MaxChangeBytes,
            "Invalid page manifest");
    PageManifest result{level, snapshot, std::move(entries), {}};
    std::set<Scope> seen;
    for (uint32_t i = 0; i < result.entries.size(); ++i) {
        const auto& row = result.entries[i];
        const auto& v = row.version;
        valid(v.scope);
        require(seen.insert(v.scope).second, "Duplicate fetch scope");
        require(v.scope == requested[i] && v.generation >= 0 && v.changedAt >= v.generation &&
                    v.changedAt <= snapshot &&
                    (v.generation != 0 || (!v.changedAt && v.digest.empty())) &&
                    row.bytes <= MaxPageBytes &&
                    (v.digest.empty()
                         ? row.bytes == 0
                         : row.bytes > 0 && v.digest.size() == 64 &&
                               v.digest.find_first_not_of("0123456789abcdef") == std::string::npos),
                "Inconsistent manifest entry");
        require(row.bytes <= budget, "Individual page exceeds range budget");
        if (result.ranges.empty() || row.bytes > budget - result.ranges.back().bytes)
            result.ranges.push_back({i, 0, 0});
        auto& range = result.ranges.back();
        ++range.count;
        range.bytes += row.bytes;
    }
    return result;
}

PageManifest Ledger::manifest(const std::vector<Scope>& pages, int64_t snapshot) const {
    require(!pages.empty() && pages.size() <= MaxScopes, "Invalid manifest size");
    Tx tx(db->conn);
    db->check(snapshot);
    // No object reads for indexed sizes. Unindexed objects can still be
    // sized exactly. Any bad size is rejected again when the range arrives.
    Query q(db->conn, R"sql(
        SELECT generation,revision,coalesce(v.digest,''),
        coalesce((SELECT bytes FROM object_sizes WHERE digest=v.digest),
                 (SELECT length(cast(payload AS blob)) FROM objects WHERE digest=v.digest),0)
        FROM versions v WHERE x=? AND z=? AND revision<=? ORDER BY revision DESC LIMIT 1
        )sql");
    std::vector<PageEntry> entries;
    entries.reserve(pages.size());
    for (auto s : pages) {
        valid(s);
        auto& e = entries.emplace_back();
        e.version.scope = s;
        bindAll(q, s.x, s.z, snapshot);
        if (q.executeStep()) {
            const auto bytes = q.getColumn(3).getInt64();
            require(bytes >= 0 && bytes <= int64_t(MaxPageBytes), "Invalid object size");
            e.bytes = uint32_t(bytes);
            e.version.generation = q.getColumn(0).getInt64();
            e.version.changedAt = q.getColumn(1).getInt64();
            e.version.digest = q.getColumn(2).getString();
        }
        q.reset();
    }
    tx.commit();
    return PlanPageReads(identity(), pages, snapshot, std::move(entries));
}

namespace {
std::vector<Record> decodeRecords(const Level& id, std::vector<PageBytes> encoded) {
    std::vector<Record> records;
    records.reserve(encoded.size());
    for (auto& row : encoded) {
        auto& item = records.emplace_back();
        item.version = std::move(row.version);
        if (!item.version.digest.empty())
            item.nodes = DecodePage(id, item.version.scope, row.body);
    }
    return records;
}
} // namespace

std::vector<Record> Repository::readBatch(const std::vector<Scope>& pages, int64_t snapshot) const {
    return decodeRecords(identity(), readBytes(pages, snapshot));
}
static std::vector<PageBytes> readRangeBytes(const Repository& source,
                                             const PageManifest& plan,
                                             size_t rangeIndex) {
    require(plan.level == source.identity() && rangeIndex < plan.ranges.size(),
            "Invalid manifest or range");
    const auto& r = plan.ranges[rangeIndex];
    require(r.count && r.first < plan.entries.size() && r.count <= plan.entries.size() - r.first &&
                r.count <= MaxScopes && r.bytes <= MaxChangeBytes,
            "Invalid read range");
    std::vector<Scope> pages;
    pages.reserve(r.count);
    for (uint32_t i = 0; i < r.count; ++i)
        pages.push_back(plan.entries[r.first + i].version.scope);
    auto rows = source.readBytes(pages, plan.at);
    require(rows.size() == r.count, "Incomplete range");
    size_t total = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
        auto& expected = plan.entries[r.first + i];
        require(rows[i].version == expected.version && rows[i].body.size() == expected.bytes,
                "Range disagrees with manifest");
        total += rows[i].body.size();
    }
    require(total == r.bytes, "Inconsistent range size");
    return rows;
}
std::vector<Record> Repository::readRange(const PageManifest& plan, size_t rangeIndex) const {
    return decodeRecords(identity(), readRangeBytes(*this, plan, rangeIndex));
}

namespace {
// Workspaces install an entire pinned request in one local transaction.
// Keep the common case in memory. Spill multiple verified byte ranges to
// a private temporary SQLite file, with no ledger or workspace lock held
// during transport. A failed transfer discards the stage on destruction.
class StagedPages {
    const Repository& source;
    uint32_t budget;
    size_t resident{};
    std::vector<PageBytes> memory;
    std::vector<PageEntry> entries;
    std::unique_ptr<SQLite::Database> spill;

    void store(std::vector<PageBytes> batch, bool multiple = false) {
        size_t bytes = 0;
        for (auto& page : batch)
            bytes += page.body.size();
        require(bytes <= budget, "Fetch exceeds range budget");
        if (!multiple && !spill && resident + bytes <= budget) {
            resident += bytes;
            if (memory.empty())
                memory = std::move(batch);
            else
                for (auto& page : batch)
                    memory.push_back(std::move(page));
            return;
        }
        if (!spill) {
            spill = std::make_unique<SQLite::Database>(
                "", SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
            spill->exec("CREATE TABLE staged(seq INTEGER PRIMARY KEY,body TEXT NOT NULL)");
        }
        Tx tx(*spill);
        Query insert(*spill, "INSERT INTO staged VALUES(?,?)");
        auto write = [&](std::vector<PageBytes>& rows) {
            for (auto& page : rows) {
                bindAll(insert, int(entries.size()), page.body);
                insert.exec();
                insert.reset();
                entries.push_back({std::move(page.version), uint32_t(page.body.size())});
            }
        };
        write(memory);
        memory.clear();
        write(batch);
        tx.commit();
    }

  public:
    explicit StagedPages(const Repository& repo, uint32_t rangeBytes)
        : source(repo), budget(rangeBytes) {
        require(budget && budget <= MaxChangeBytes, "Invalid range budget");
    }
    StagedPages(const Repository& repo,
                const std::vector<Scope>& keys,
                int64_t at,
                uint32_t rangeBytes = MaxChangeBytes)
        : StagedPages(repo, rangeBytes) {
        append(keys, at);
    }

    // Different parts of a shelf can have different pinned base revisions.
    // They share one memory budget and one temporary file.
    size_t append(const std::vector<Scope>& keys, int64_t at) {
        const auto first = size();
        require(!keys.empty() && keys.size() <= MaxScopes - first, "Invalid fetch size");
        if (keys.size() <= budget / MaxPageBytes)
            store(source.readBytes(keys, at));
        else {
            auto plan = source.manifest(keys, at);
            require(plan.level == source.identity() && plan.at == at, "Wrong snapshot manifest");
            if (budget != MaxChangeBytes)
                plan = PlanPageReads(source.identity(), keys, at, std::move(plan.entries), budget);
            for (size_t n = 0; n < plan.ranges.size(); ++n)
                store(readRangeBytes(source, plan, n), plan.ranges.size() > 1);
        }
        require(size() == first + keys.size(), "Incomplete snapshot");
        return first;
    }

    size_t size() const {
        return spill ? entries.size() : memory.size();
    }

    PageBytes takeBytes(size_t index) {
        if (!spill)
            return std::move(memory.at(index));
        auto& e = entries.at(index);
        Query q(*spill, "SELECT body FROM staged WHERE seq=?");
        q.bind(1, int(index));
        require(q.executeStep(), "Missing staged page");
        auto data = q.getColumn(0).getString();
        require(data.size() == e.bytes &&
                    (data.empty() ? e.version.digest.empty() : hash(data) == e.version.digest),
                "Damaged staged page");
        return {e.version, std::move(data)};
    }
    Record take(size_t index) {
        auto bytes = takeBytes(index);
        Record row{std::move(bytes.version), {}};
        if (!row.version.digest.empty())
            row.nodes = DecodePage(source.identity(), row.version.scope, bytes.body);
        else
            require(bytes.body.empty(), "Unexpected data for empty page");
        return row;
    }
};
} // namespace
