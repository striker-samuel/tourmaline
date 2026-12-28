// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Included once by world_repository.cpp inside tour::authoring.
namespace {
int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
int64_t expiry(int64_t now, int ttl) {
    require(ttl >= 1 && ttl <= 3600, "Lease duration must be 1..3600 seconds");
    return now + 1000LL * ttl;
}
std::vector<Lease> active(SQLite::Database& conn, Scope lo, Scope hi, int64_t time) {
    valid(lo);
    valid(hi);
    require(lo.x <= hi.x && lo.z <= hi.z, "Invalid lease bounds");
    Query q(conn,
            "SELECT x,z,workspace,reason,exclusive,fence,expires FROM leases "
            "WHERE x BETWEEN ? AND ? AND z BETWEEN ? AND ? AND expires>? ORDER BY x,z,fence");
    bindAll(q, lo.x, hi.x, lo.z, hi.z, time);
    std::vector<Lease> out;
    while (q.executeStep()) {
        require(out.size() < MaxScopes * 4, "Narrow the lease query");
        out.push_back({{q.getColumn(0).getInt64(), q.getColumn(1).getInt64()},
                       q.getColumn(2).getString(),
                       q.getColumn(3).getString(),
                       q.getColumn(4).getInt() != 0,
                       q.getColumn(5).getInt64(),
                       q.getColumn(6).getInt64()});
    }
    return out;
}
const char* guardLease(SQLite::Database& conn,
                       Scope page,
                       const std::string& who,
                       int64_t fence,
                       int64_t time) {
    bool found = false;
    for (const auto& lease : active(conn, page, page, time)) {
        const bool matches = lease.workspace == who && lease.fence == fence;
        if (lease.exclusive && !matches)
            return "Exclusive lease requires its current owner and fence";
        found |= matches;
    }
    return fence && !found ? "Stale lease fence" : nullptr;
}
std::vector<Lease> amend(SQLite::Database& conn,
                         const std::string& who,
                         const std::vector<Fence>& list,
                         int ttl) {
    require(guid(who) && !list.empty() && list.size() <= MaxScopes, "Invalid lease request");
    Tx tx(conn, WriteLock);
    const auto now = nowMs();
    const auto until = ttl ? expiry(now, ttl) : 0;
    std::vector<Lease> result;
    std::set<Scope> seen;
    for (const auto& token : list) {
        require(seen.insert(token.scope).second, "Duplicate lease scope");
        auto rows = active(conn, token.scope, token.scope, now);
        auto it = std::find_if(rows.begin(), rows.end(), [&](const Lease& l) {
            return l.workspace == who && l.fence == token.fence;
        });
        require(it != rows.end(), "Stale or foreign lease");
        if (ttl) {
            it->expires = until;
            run(conn, "UPDATE leases SET expires=? WHERE fence=?", until, it->fence);
            result.push_back(*it);
        } else
            run(conn, "DELETE FROM leases WHERE fence=?", it->fence);
    }
    tx.commit();
    return result;
}
} // namespace

Grant Ledger::reserve(Reservation req) {
    require(guid(req.workspace) && guid(req.attempt) && !req.pages.empty() &&
                req.pages.size() <= MaxScopes && !req.reason.empty() && req.reason.size() <= 512,
            "Invalid reservation");
    std::sort(req.pages.begin(), req.pages.end());
    require(std::adjacent_find(req.pages.begin(), req.pages.end()) == req.pages.end(),
            "Duplicate lease scope");
    auto& conn = db->conn;
    Tx tx(conn, WriteLock);
    const auto body = hash(json(req));
    Query prior(conn, "SELECT body,result FROM reservations WHERE workspace=? AND attempt=?");
    bindAll(prior, req.workspace, req.attempt);
    if (prior.executeStep()) {
        require(prior.getColumn(0).getString() == body, "Reservation ID reused");
        return Json::parse(prior.getColumn(1).getString()).get<Grant>();
    }
    const auto now = nowMs(), until = expiry(now, req.ttl);
    // Fences are durable AUTOINCREMENT identities even after lease expiry.
    run(conn, "DELETE FROM leases WHERE expires<=?", now);
    Grant grant;
    for (auto s : req.pages) {
        for (auto& lease : active(conn, s, s, now)) {
            if (lease.workspace == req.workspace || (req.exclusive && lease.exclusive))
                grant.leases.push_back(std::move(lease));
        }
    }
    if (grant.leases.empty()) {
        grant.granted = true;
        for (auto s : req.pages) {
            run(conn,
                "INSERT INTO leases(x,z,workspace,exclusive,expires,reason) VALUES(?,?,?,?,?,?)",
                s.x,
                s.z,
                req.workspace,
                int(req.exclusive),
                until,
                req.reason);
            grant.leases.push_back(
                {s, req.workspace, req.reason, req.exclusive, conn.getLastInsertRowid(), until});
        }
    }
    run(conn,
        "INSERT INTO reservations VALUES(?,?,?,?)",
        req.workspace,
        req.attempt,
        body,
        json(grant));
    tx.commit();
    return grant;
}
std::vector<Lease> Ledger::renew(const std::string& who, const std::vector<Fence>& list, int ttl) {
    require(ttl > 0, "A renewal requires a positive duration");
    return amend(db->conn, who, list, ttl);
}
void Ledger::release(const std::string& who, const std::vector<Fence>& list) {
    amend(db->conn, who, list, 0);
}
std::vector<Lease> Ledger::leases(Scope lo, Scope hi) const {
    return active(db->conn, lo, hi, nowMs());
}
void Ledger::revoke(Fence token, const std::string& reason) {
    require(!reason.empty() && reason.size() <= 512, "Revocation needs a reason");
    auto& conn = db->conn;
    Tx tx(conn, WriteLock);
    auto rows = active(conn, token.scope, token.scope, nowMs());
    auto it = std::find_if(
        rows.begin(), rows.end(), [&](const Lease& l) { return l.fence == token.fence; });
    require(it != rows.end(), "Lease already expired");
    run(conn, "INSERT INTO revocations VALUES(?,?,?,?)", token.fence, nowMs(), json(*it), reason);
    run(conn, "DELETE FROM leases WHERE fence=?", token.fence);
    tx.commit();
}

void Ledger::authorize(const std::string& who, const std::string& credential) {
    require(guid(who) && credential.size() == 64, "Invalid workspace registration");
    run(db->conn,
        "INSERT INTO clients VALUES(?,?) ON CONFLICT(workspace) DO UPDATE SET "
        "secret=excluded.secret",
        who,
        hash(credential));
}
void Ledger::deauthorize(const std::string& who) {
    require(guid(who), "Invalid workspace");
    run(db->conn, "DELETE FROM clients WHERE workspace=?", who);
}
bool Ledger::authorized(const std::string& who, const std::string& credential) const {
    if (!guid(who) || credential.size() != 64)
        return false;
    Query q(db->conn, "SELECT 1 FROM clients WHERE workspace=? AND secret=?");
    bindAll(q, who, hash(credential));
    return q.executeStep();
}
void Ledger::shelve(const Change& c) {
    // Stale or currently locked pages are valid shelf inputs. Prepare verifies
    // canonical data and the supplied base even if publication would block.
    prepare(c);
    auto& conn = db->conn;
    Tx tx(conn, WriteLock);
    const auto body = json(c);
    run(conn,
        "INSERT OR IGNORE INTO shelves VALUES(?,?,?,?)",
        c.workspace,
        c.attempt,
        hash(body),
        body);
    require(json(shelf(c.workspace, c.attempt)) == body, "Shelf ID reused");
    tx.commit();
}
Change Ledger::shelf(const std::string& who, const std::string& attempt) const {
    Query q(db->conn, "SELECT digest,payload FROM shelves WHERE workspace=? AND attempt=?");
    bindAll(q, who, attempt);
    require(q.executeStep(), "Shelf unavailable");
    auto bytes = q.getColumn(1).getString();
    require(q.getColumn(0).getString() == hash(bytes), "Corrupt shelf");
    return Json::parse(bytes).get<Change>();
}
