// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// The blocked receipt and local variants are durable before any incoming
// page request. A failed transfer can be retried against the same snapshot.
// Preserve the original working copy even if it changes between attempts.
namespace {
struct ReviewIndex {
    Comparison info;
    Json inlineRows;
};
ReviewIndex reviewIndex(SQLite::Database& conn, const std::string& attempt) {
    Query q(conn, "SELECT review FROM changes WHERE attempt=?");
    q.bind(1, attempt);
    require(q.executeStep(), "No such local commit");
    if (q.isColumnNull(0))
        return {};
    auto bytes = q.getColumn(0).getString();
    auto index = Json::parse(bytes);
    if (index.is_array()) {
        // Workspaces may already contain an unresolved inline comparison.
        return {{index.size(), bytes.size(), false}, std::move(index)};
    }
    auto info = index.get<Comparison>();
    require(info.pages > 0 && info.pages <= MaxScopes, "Invalid comparison index");
    return {info, {}};
}
void pinReview(SQLite::Database& conn, const std::string& attempt, Comparison& info, Conflict row) {
    if (!info.pages)
        conn.exec(R"sql(
CREATE TABLE IF NOT EXISTS review_pages(
 attempt TEXT NOT NULL REFERENCES changes(attempt),
 seq INTEGER NOT NULL,x INTEGER NOT NULL,z INTEGER NOT NULL,
 local TEXT NOT NULL,digest TEXT NOT NULL,incoming TEXT,
 PRIMARY KEY(attempt,seq), UNIQUE(attempt,x,z));
)sql");
    const auto s = row.base.version.scope;
    auto body = json(row);
    run(conn,
        "INSERT INTO review_pages(attempt,seq,x,z,local,digest) VALUES(?,?,?,?,?,?)",
        attempt,
        int(info.pages),
        s.x,
        s.z,
        body,
        hash(body));
    info.bytes += body.size();
    info.incomplete = true;
    ++info.pages;
}
void finishReview(SQLite::Database& conn,
                  const Repository& dest,
                  const std::string& attempt,
                  const Receipt& receipt) {
    std::vector<Scope> pages;
    for (const auto& version : receipt.versions)
        pages.push_back(version.scope);
    StagedPages stage(dest, pages, receipt.revision);
    Tx tx(conn, WriteLock);
    auto info = reviewIndex(conn, attempt).info;
    if (!info.incomplete)
        return; // A retry already finished this immutable receipt.
    require(info.pages == pages.size(), "Incomplete review index");
    Query insert(conn,
                 "UPDATE review_pages SET incoming=? WHERE attempt=? AND seq=? AND x=? AND z=? AND "
                 "incoming IS NULL");
    for (size_t i = 0; i < pages.size(); ++i) {
        auto row = stage.takeBytes(i);
        require(row.version == receipt.versions[i] &&
                    (row.body.empty() ? row.version.digest.empty()
                                      : hash(row.body) == row.version.digest),
                "Comparison differs from receipt");
        bindAll(insert, row.body, attempt, int(i), pages[i].x, pages[i].z);
        require(insert.exec() == 1, "Missing review page");
        insert.reset();
        info.bytes += row.body.size();
    }
    info.incomplete = false;
    run(conn, "UPDATE changes SET review=? WHERE attempt=?", json(info), attempt);
    tx.commit();
}

template <class Visit>
void readReview(SQLite::Database& conn,
                const Level& level,
                const std::string& attempt,
                const ReviewIndex& index,
                std::optional<Scope> filter,
                Visit visit) {
    require(!index.info.incomplete,
            "Comparison incomplete. Retry the original submit to fetch missing pages.");
    if (!index.info.pages)
        return;
    if (index.inlineRows.is_array()) {
        for (auto& row : index.inlineRows) {
            auto value = row.get<Conflict>();
            if (!filter || value.base.version.scope == *filter)
                visit(std::move(value));
        }
        return;
    }
    Query q(
        conn,
        filter
            ? "SELECT x,z,local,digest,incoming FROM review_pages WHERE attempt=? AND x=? AND z=?"
            : "SELECT x,z,local,digest,incoming FROM review_pages WHERE attempt=? ORDER BY seq");
    if (filter)
        bindAll(q, attempt, filter->x, filter->z);
    else
        q.bind(1, attempt);
    size_t count = 0;
    while (q.executeStep()) {
        auto s = Scope{q.getColumn(0).getInt64(), q.getColumn(1).getInt64()};
        auto raw = q.getColumn(2).getString();
        require(!q.isColumnNull(4) && hash(raw) == q.getColumn(3).getString(),
                "Damaged comparison");
        auto row = Json::parse(raw).get<Conflict>();
        const auto& v = row.incoming.version;
        auto body = q.getColumn(4).getString();
        require(s == row.base.version.scope && s == v.scope &&
                    (body.empty() ? v.digest.empty() : hash(body) == v.digest),
                "Damage to comparison page");
        if (!body.empty())
            row.incoming.nodes = DecodePage(level, s, body);
        visit(std::move(row));
        ++count;
    }
    require(filter || count == index.info.pages, "Missing comparison page");
}
} // namespace
Comparison Workspace::comparison(const std::string& attempt) const {
    return reviewIndex(db->conn, attempt).info;
}
Conflict Workspace::conflict(const std::string& attempt, Scope s) const {
    valid(s);
    std::optional<Conflict> result;
    readReview(db->conn, db->level, attempt, reviewIndex(db->conn, attempt), s, [&](Conflict row) {
        result = std::move(row);
    });
    require(result.has_value(), "Page is not in this comparison");
    return std::move(*result);
}
std::vector<Conflict> Workspace::conflicts(const std::string& attempt) const {
    const auto index = reviewIndex(db->conn, attempt);
    require(index.info.incomplete || index.info.wholeGroup(),
            "Use conflict to read one page at a time for large comparisons");
    std::vector<Conflict> result;
    readReview(db->conn, db->level, attempt, index, {}, [&](Conflict row) {
        result.push_back(std::move(row));
    });
    return result;
}
