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
    std::vector<PageBytes> inlinePages;
    std::unique_ptr<SQLite::Database> spill;
    PageManifest plan;

  public:
    StagedPages(const Repository& source,
                const std::vector<Scope>& keys,
                int64_t at,
                uint32_t budget = MaxChangeBytes) {
        require(budget && budget <= MaxChangeBytes, "Invalid range budget");
        plan.level = source.identity();
        if (keys.size() <= budget / MaxPageBytes) {
            inlinePages = source.readBytes(keys, at);
        } else {
            plan = source.manifest(keys, at);
            if (budget != MaxChangeBytes)
                plan = PlanPageReads(source.identity(), keys, at, std::move(plan.entries), budget);
            if (plan.ranges.size() == 1)
                inlinePages = readRangeBytes(source, plan, 0);
            else {
                spill = std::make_unique<SQLite::Database>(
                    "", SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
                spill->exec("CREATE TABLE staged(seq INTEGER PRIMARY KEY,body TEXT NOT NULL)");
                for (size_t n = 0; n < plan.ranges.size(); ++n) {
                    const auto bodies = readRangeBytes(source, plan, n);
                    Tx tx(*spill);
                    auto seq = plan.ranges[n].first;
                    Query insert(*spill, "INSERT INTO staged VALUES(?,?)");
                    for (auto& page : bodies) {
                        bindAll(insert, int(seq++), page.body);
                        insert.exec();
                        insert.reset();
                    }
                    tx.commit();
                }
            }
        }
        require((spill ? plan.entries.size() : inlinePages.size()) == keys.size(),
                "Incomplete snapshot");
    }

    PageBytes takeBytes(size_t index) {
        if (!spill)
            return std::move(inlinePages.at(index));
        auto& e = plan.entries.at(index);
        Query q(*spill, "SELECT body FROM staged WHERE seq=?");
        q.bind(1, int(index));
        require(q.executeStep(), "Missing staged page");
        auto data = q.getColumn(0).getString();
        require(data.size() == e.bytes && (data.empty() || hash(data) == e.version.digest),
                "Damaged staged page");
        return {e.version, std::move(data)};
    }
    Record take(size_t index) {
        auto bytes = takeBytes(index);
        Record row{std::move(bytes.version), {}};
        if (!row.version.digest.empty())
            row.nodes = DecodePage(plan.level, row.version.scope, bytes.body);
        else
            require(bytes.body.empty(), "Unexpected data for empty page");
        return row;
    }
};
} // namespace
