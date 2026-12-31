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
Lease readLease(Query& row) {
    return {{row.getColumn(0).getInt64(), row.getColumn(1).getInt64()},
            row.getColumn(2).getString(),
            row.getColumn(3).getString(),
            row.getColumn(4).getInt() != 0,
            row.getColumn(5).getInt64(),
            row.getColumn(6).getInt64()};
}
Lease currentLease(SQLite::Database& conn, Fence token, int64_t time) {
    valid(token.scope);
    Query q(conn,
            "SELECT x,z,workspace,reason,exclusive,fence,expires FROM leases "
            "WHERE fence=? AND x=? AND z=? AND expires>?");
    bindAll(q, token.fence, token.scope.x, token.scope.z, time);
    require(q.executeStep(), "Stale or foreign lease");
    return readLease(q);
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
        out.push_back(readLease(q));
    }
    return out;
}
const char* guardLease(SQLite::Database& conn,
                       Scope page,
                       const std::string& who,
                       int64_t fence,
                       int64_t time) {
    // A light client does not enumerate every other advisory editor on a hot page.
    Query exclusive(
        conn, "SELECT workspace,fence FROM leases WHERE x=? AND z=? AND exclusive=1 AND expires>?");
    bindAll(exclusive, page.x, page.z, time);
    if (exclusive.executeStep()) {
        if (exclusive.getColumn(0).getString() != who || exclusive.getColumn(1).getInt64() != fence)
            return "Exclusive lease requires its current owner and fence";
        return nullptr;
    }
    if (!fence)
        return nullptr;
    Query exact(conn,
                "SELECT 1 FROM leases WHERE fence=? AND workspace=? AND x=? AND z=? AND expires>?");
    bindAll(exact, fence, who, page.x, page.z, time);
    return exact.executeStep() ? nullptr : "Stale lease fence";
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
        auto lease = currentLease(conn, token, now);
        require(lease.workspace == who, "Stale or foreign lease");
        if (ttl) {
            lease.expires = until;
            run(conn, "UPDATE leases SET expires=? WHERE fence=?", until, token.fence);
            result.push_back(std::move(lease));
        } else
            run(conn, "DELETE FROM leases WHERE fence=?", token.fence);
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
    // Two indexed probes at most. A crowded page must remain writable
    // even when a complete presence listing would exceed the query cap.
    Query own(conn,
              "SELECT x,z,workspace,reason,exclusive,fence,expires FROM leases "
              "WHERE x=? AND z=? AND workspace=?");
    Query strong(conn,
                 "SELECT x,z,workspace,reason,exclusive,fence,expires FROM leases "
                 "WHERE x=? AND z=? AND exclusive=1 AND workspace<>?");
    for (auto s : req.pages) {
        valid(s);
        const auto append = [&](Query& q) {
            bindAll(q, s.x, s.z, req.workspace);
            if (q.executeStep())
                grant.leases.push_back(readLease(q));
            q.reset();
        };
        append(own);
        if (req.exclusive)
            append(strong);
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
    const auto now = nowMs();
    const auto lease = currentLease(conn, token, now);
    run(conn, "INSERT INTO revocations VALUES(?,?,?,?)", token.fence, now, json(lease), reason);
    run(conn, "DELETE FROM leases WHERE fence=?", token.fence);
    tx.commit();
}

void Ledger::authorize(const std::string& who, const std::string& credential) {
    require(guid(who) && credential.size() == 64, "Invalid workspace registration");
    // Replacing a registration revokes its incoming and outgoing shelf
    // grants. Re-enrolling the same credential is idempotent.
    const auto secret = hash(credential);
    Tx tx(db->conn, WriteLock);
    run(db->conn, "DELETE FROM clients WHERE workspace=? AND secret<>?", who, secret);
    run(db->conn, "INSERT OR IGNORE INTO clients VALUES(?,?)", who, secret);
    tx.commit();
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
namespace {
void saveShelf(SQLite::Database& conn,
               const Change& c,
               const std::string& body,
               const std::string& digest) {
    run(conn,
        "INSERT OR IGNORE INTO shelves VALUES(?,?,?,?)",
        c.workspace,
        c.attempt,
        digest,
        body);
    Query q(conn, "SELECT digest,payload FROM shelves WHERE workspace=? AND attempt=?");
    bindAll(q, c.workspace, c.attempt);
    require(q.executeStep() && q.getColumn(0).getString() == digest &&
                q.getColumn(1).getString() == body,
            "Shelf ID reused");
}
} // namespace
void Ledger::shelve(const Change& c) {
    // Stale or currently locked pages are valid shelf inputs. Prepare verifies
    // canonical data and the supplied base even if publication would block.
    prepare(c);
    auto& conn = db->conn;
    Tx tx(conn, WriteLock);
    const auto body = json(c);
    saveShelf(conn, c, body, hash(body));
    tx.commit();
}
std::vector<ShelfLink> Ledger::shelves(const std::string& viewer, const ShelfLink& after) const {
    require(guid(viewer) &&
                (after == ShelfLink{} || (guid(after.owner) && guid(after.attempt) &&
                                          (after.recipient.empty() || guid(after.recipient)) &&
                                          (after.owner == viewer || after.recipient == viewer))),
            "Invalid shelf cursor");
    // Read keys from covering indexes only. Never fetch the payload in a list.
    Query q(db->conn, R"sql(
        SELECT workspace AS owner, attempt, '' AS recipient FROM shelves
          WHERE workspace=?1 AND (workspace,attempt,'')>(?2,?3,?4)
        UNION ALL
        SELECT owner,attempt,recipient FROM shelf_grants
          WHERE owner=?1 AND (owner,attempt,recipient)>(?2,?3,?4)
        UNION ALL
        SELECT owner,attempt,recipient FROM shelf_grants
          WHERE recipient=?1 AND (owner,attempt,recipient)>(?2,?3,?4)
        ORDER BY 1,2,3 LIMIT ?5
    )sql");
    bindAll(q, viewer, after.owner, after.attempt, after.recipient, int(ShelfListLimit));
    std::vector<ShelfLink> result;
    while (q.executeStep())
        result.push_back(
            {q.getColumn(0).getString(), q.getColumn(1).getString(), q.getColumn(2).getString()});
    return result;
}
void Ledger::shareShelf(const std::string& owner,
                        const std::string& attempt,
                        const std::string& recipient,
                        bool grant) {
    require(guid(owner) && guid(attempt) && guid(recipient) && owner != recipient,
            "Expected a distinct recipient");
    auto& conn = db->conn;
    Tx tx(conn, WriteLock);
    if (grant) {
        Query allowed(conn,
                      "SELECT 1 FROM shelves WHERE workspace=? AND attempt=? AND "
                      "(SELECT count(*) FROM clients WHERE workspace IN (?,?))=2");
        bindAll(allowed, owner, attempt, owner, recipient);
        require(allowed.executeStep(), "Shelf or recipient unavailable");
        allowed.reset();
        run(conn, "INSERT OR IGNORE INTO shelf_grants VALUES(?,?,?)", owner, attempt, recipient);
    } else {
        run(conn,
            "DELETE FROM shelf_grants WHERE owner=? AND attempt=? AND recipient=?",
            owner,
            attempt,
            recipient);
    }
    tx.commit();
}

Change Ledger::shelf(const std::string& viewer,
                     const std::string& attempt,
                     const std::string& owner) const {
    const auto& who = owner.empty() ? viewer : owner;
    require(guid(viewer) && guid(who) && guid(attempt), "Invalid shelf identity");
    Query q(db->conn,
            "SELECT digest,payload FROM shelves WHERE workspace=?1 AND attempt=?2 AND "
            "(?1=?3 OR EXISTS (SELECT 1 FROM shelf_grants "
            "WHERE owner=?1 AND attempt=?2 AND recipient=?3))");
    bindAll(q, who, attempt, viewer);
    require(q.executeStep(), "Shelf unavailable");
    auto bytes = q.getColumn(1).getString();
    require(q.getColumn(0).getString() == hash(bytes), "Corrupt shelf");
    auto result = Json::parse(bytes).get<Change>();
    require(result.workspace == who && result.attempt == attempt && result.level == identity(),
            "Unexpected shelf identity");
    return result;
}

Receipt Ledger::shelfConflict(const std::string& viewer,
                              const std::string& owner,
                              const std::string& attempt) const {
    // Check the grant and the original request hash in one read snapshot.
    Tx tx(db->conn);
    const auto c = shelf(viewer, attempt, owner);
    const auto digest = hash(json(c));
    auto receipt = db->lookup(owner, attempt, &digest);
    require(c.light && receipt && receipt->status == Status::Blocked,
            "No light conflict for this shelf");
    return *receipt;
}
