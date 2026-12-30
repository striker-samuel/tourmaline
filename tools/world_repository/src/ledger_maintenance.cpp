// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Offline maintenance for WorldPages only. No live service or player calls this.
#include "ledger_maintenance.h"
#include "codec.h"
#include <SQLiteCpp/Backup.h>
#include <SQLiteCpp/SQLiteCpp.h>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <set>
#include <sqlite3.h>
#include <stdexcept>

namespace tour::authoring {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
using Db = SQLite::Database;
using Query = SQLite::Statement;
void check(bool ok, const char* message) {
    if (!ok)
        throw std::runtime_error(message);
}
template <typename... Args> void bindAll(Query& q, const Args&... args) {
    int index = 1;
    (q.bind(index++, args), ...);
}
bool hexKey(const std::string& value, size_t width = 32) {
    return value.size() == width &&
           value.find_first_not_of("0123456789abcdef") == std::string::npos &&
           value.find_first_not_of('0') != std::string::npos;
}
std::string encode(const Json& value) {
    return value.dump(-1, ' ', true);
}
struct Audit {
    Db& db;
    Level level;
    bool archive{};
    std::string digest;
    int64_t head{}, versions{}, owners{}, receipts{}, shelves{};

    // The seal detects accidental loss of whole, otherwise self-consistent
    // records (including the last commit). It does not authenticate a backup.
    void include(const Json& row) {
        digest = ObjectDigest(digest + encode(row));
    }
    Version at(Scope s, int64_t snapshot) {
        check(snapshot >= 0 && snapshot <= head, "Snapshot outside ledger history");
        Query q(db,
                "SELECT generation,revision,coalesce(digest,'') FROM versions "
                "WHERE x=? AND z=? AND revision<=? ORDER BY revision DESC LIMIT 1");
        bindAll(q, s.x, s.z, snapshot);
        if (!q.executeStep())
            return {s};
        return {
            s, q.getColumn(0).getInt64(), q.getColumn(1).getInt64(), q.getColumn(2).getString()};
    }
    void replay(const Version& v) {
        const auto old = at(v.scope, head - 1);
        check(old.generation < INT64_MAX && v.generation == old.generation + 1 &&
                  old.digest != v.digest,
              "Inconsistent page generation or removal");
        ++versions;
        if (v.digest.empty())
            return;
        Query body(db,
                   "SELECT o.payload,coalesce(s.bytes,length(cast(o.payload AS blob))),d.refs "
                   "FROM objects o LEFT JOIN object_sizes s USING(digest) "
                   "JOIN dependency_index d USING(digest) WHERE o.digest=?");
        body.bind(1, v.digest);
        check(body.executeStep(), "Missing page or dependency index");
        auto bytes = body.getColumn(0).getString();
        check(int64_t(bytes.size()) == body.getColumn(1).getInt64() &&
                  ObjectDigest(bytes) == v.digest,
              "Damaged historical object");
        std::set<std::string> deps;
        Query owner(db, "INSERT INTO temp.live VALUES(?,?,?)");
        for (const auto& node : DecodePage(level, v.scope, bytes)) {
            bindAll(owner, node.id, v.scope.x, v.scope.z);
            owner.exec();
            owner.reset();
            if (!node.asset.empty())
                deps.insert(node.asset);
        }
        check(int64_t(deps.size()) == body.getColumn(2).getInt64(), "Incorrect dependency count");
        Query refs(db, "SELECT guid FROM dependencies WHERE digest=?");
        refs.bind(1, v.digest);
        while (refs.executeStep())
            check(deps.erase(refs.getColumn(0).getString()) == 1, "Unexpected page dependency");
        check(deps.empty(), "Missing page dependency");
    }
    void history() {
        // Use temporary SQLite storage for the live ID set. Process just
        // one page body at a time, even across a large multi-page move.
        db.exec("CREATE TEMP TABLE live(id TEXT PRIMARY KEY,x INTEGER,z INTEGER);"
                "CREATE INDEX temp.page ON live(x,z)");
        Query commits(db,
                      "SELECT revision,workspace,attempt,description,created FROM commits "
                      "ORDER BY revision");
        while (commits.executeStep()) {
            auto owner = commits.getColumn(1).getString(), key = commits.getColumn(2).getString();
            auto description = commits.getColumn(3).getString();
            check(++head == commits.getColumn(0).getInt64() && hexKey(owner) && hexKey(key) &&
                      !description.empty() && description.size() <= 2048,
                  "Invalid commit sequence");
            include({head, owner, key, description, commits.getColumn(4).getInt64()});
            Query rows(db,
                       "SELECT x,z,generation,coalesce(digest,'') FROM versions "
                       "WHERE revision=? ORDER BY x,z");
            rows.bind(1, head);
            std::vector<Version> delta;
            Query drop(db, "DELETE FROM temp.live WHERE x=? AND z=?");
            while (rows.executeStep()) {
                check(delta.size() < 1024, "Too many changes in revision");
                Scope s{rows.getColumn(0).getInt64(), rows.getColumn(1).getInt64()};
                delta.push_back(
                    {s, rows.getColumn(2).getInt64(), head, rows.getColumn(3).getString()});
                bindAll(drop, s.x, s.z);
                drop.exec();
                drop.reset();
            }
            check(!delta.empty(), "Commit without page versions");
            // Release every old owner before adding any new ones, exactly
            // as submit does. This permits simultaneous swaps.
            for (const auto& row : delta)
                replay(row);
        }
        owners = db.execAndGet("SELECT count(*) FROM temp.live").getInt64();
        check(owners == db.execAndGet("SELECT count(*) FROM owners").getInt64() &&
                  db.execAndGet("SELECT NOT EXISTS(SELECT id,x,z FROM temp.live EXCEPT "
                                "SELECT id,x,z FROM owners)")
                      .getInt(),
              "Incorrect live ownership");
    }
    void checkReceipts() {
        Query q(db,
                "SELECT r.workspace,r.attempt,r.body,r.result,c.revision FROM receipts r "
                "LEFT JOIN commits c USING(workspace,attempt) ORDER BY r.workspace,r.attempt");
        int64_t published = 0;
        while (q.executeStep()) {
            auto owner = q.getColumn(0).getString(), key = q.getColumn(1).getString();
            auto body = q.getColumn(2).getString(), raw = q.getColumn(3).getString();
            const auto r = Json::parse(raw).get<Receipt>();
            const bool committed = r.status == Status::Published;
            check(hexKey(owner) && hexKey(key) && hexKey(body, 64) && encode(r) == raw &&
                      (committed || r.status == Status::Blocked || r.status == Status::Unchanged) &&
                      (r.status == Status::Blocked) == !r.issues.empty() &&
                      committed == !q.isColumnNull(4) && !r.versions.empty() &&
                      r.versions.size() <= 1024,
                  "Invalid terminal receipt");
            std::set<Scope> seen;
            int64_t changed = 0;
            for (const auto& v : r.versions) {
                check(seen.insert(v.scope).second && v == at(v.scope, r.revision),
                      "Receipt disagrees with page history");
                changed += v.changedAt == r.revision;
            }
            for (const auto& issue : r.issues)
                check(!issue.reason.empty() && issue.current == at(issue.current.scope, r.revision),
                      "Incorrect conflict version");
            if (committed) {
                Query count(db, "SELECT count(*) FROM versions WHERE revision=?");
                count.bind(1, r.revision);
                check(r.revision == q.getColumn(4).getInt64() && count.executeStep() &&
                          changed == count.getColumn(0).getInt64(),
                      "Incomplete commit receipt");
                ++published;
            }
            include({owner, key, body, raw});
            ++receipts;
        }
        check(published == head, "Missing publication receipt");
    }
    void checkShelves() {
        Query q(db,
                "SELECT workspace,attempt,digest,payload FROM shelves ORDER BY workspace,attempt");
        while (q.executeStep()) {
            auto owner = q.getColumn(0).getString(), key = q.getColumn(1).getString();
            auto digest = q.getColumn(2).getString(), raw = q.getColumn(3).getString();
            check(hexKey(owner) && hexKey(key) && ObjectDigest(raw) == digest, "Corrupt shelf");
            const auto c = Json::parse(raw).get<Change>();
            check(c.workspace == owner && c.attempt == key && c.level == level &&
                      encode(c) == raw && !c.edits.empty() && c.edits.size() <= 1024,
                  "Foreign or invalid shelf");
            std::set<Scope> seen;
            for (const auto& edit : c.edits) {
                auto s = edit.before.scope;
                check(seen.insert(s).second && edit.before == at(s, edit.snapshot),
                      "Invalid shelf base");
                if (!edit.desired.empty())
                    EncodePage(level, s, edit.desired);
            }
            include({owner, key, digest});
            ++shelves;
        }
    }
    void verify() {
        SQLite::Transaction tx(db);
        check(db.execAndGet("PRAGMA integrity_check").getString() == "ok" &&
                  !Query(db, "PRAGMA foreign_key_check").executeStep(),
              "Broken SQLite ledger");
        const auto raw = db.execAndGet("SELECT value FROM identity").getString();
        check(raw.size() <= 1024 && db.execAndGet("SELECT count(*) FROM identity").getInt() == 1,
              "Invalid ledger identity");
        const auto marker = Json::parse(raw);
        archive = marker.at(0) == "LevelBackup";
        level = marker.at(2).get<Level>();
        const auto seal = marker.at(3).get<std::string>();
        check(hexKey(level.project) && hexKey(level.level) && level.world &&
                  raw == encode(Json::array(
                             {archive ? "LevelBackup" : "LevelPages", 1, level, seal})) &&
                  (archive ? hexKey(seal, 64) : seal.empty()),
              "Expected a ledger or backup");
        include({"LevelBackup", 1, level});
        history();
        checkReceipts();
        checkShelves();
        Query registry(db, "SELECT guid,state FROM registry ORDER BY guid");
        while (registry.executeStep()) {
            auto key = registry.getColumn(0).getString(), value = registry.getColumn(1).getString();
            auto asset = Json::parse(value).get<AssetState>();
            check(hexKey(key) && asset.guid == key && value == encode(asset) &&
                      (asset.availability != Availability::Available || !asset.version.empty()),
                  "Invalid asset registry record");
            include({key, value});
        }
        check(!archive || digest == seal, "Backup checksum mismatch");
        tx.commit();
    }
    Json report() const {
        return {{"level", level},
                {"backup", archive},
                {"revision", head},
                {"versions", versions},
                {"nodes", owners},
                {"receipts", receipts},
                {"shelves", shelves},
                {"digest", digest}};
    }
};

// Neither a restored service nor a backup may revive stale access or an
// outstanding lease. Retain private shelf bodies and terminal receipts.
void convert(Audit& audit) {
    auto& db = audit.db;
    SQLite::Transaction tx(db);
    db.exec("DELETE FROM shelf_grants;DELETE FROM clients;DELETE FROM leases;"
            "DELETE FROM reservations;DELETE FROM summaries;DELETE FROM events;"
            "DELETE FROM feed;INSERT INTO feed VALUES(lower(hex(randomblob(16))))");
    if (audit.archive) {
        // Put subsequent lease fences above the saved range, leaving
        // a gap for later leases issued on the original timeline.
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
        check(now > 0 && now < (INT64_MAX >> 16), "Invalid recovery clock");
        const auto prior = db.execAndGet("SELECT coalesce(max(seq),0) FROM sqlite_sequence "
                                         "WHERE name='leases'")
                               .getInt64();
        constexpr int64_t gap = int64_t{1} << 32;
        check(prior >= 0 && prior < INT64_MAX - gap, "Lease fence exhausted");
        db.exec("DELETE FROM sqlite_sequence WHERE name='leases'");
        Query fence(db, "INSERT INTO sqlite_sequence(name,seq) VALUES('leases',?)");
        fence.bind(1, std::max<int64_t>(now << 16, prior + gap));
        fence.exec();
    }
    audit.archive = !audit.archive;
    Query mark(db, "UPDATE identity SET value=?");
    mark.bind(1,
              encode(Json::array({audit.archive ? "LevelBackup" : "LevelPages",
                                  1,
                                  audit.level,
                                  audit.archive ? audit.digest : ""})));
    mark.exec();
    tx.commit();
}
} // namespace

std::string MaintainLedger(const std::string& path,
                           const std::string& destination,
                           const std::string& workspace,
                           LedgerTask task) {
    Db source(path, SQLite::OPEN_READONLY, 5000);
    if (task == LedgerTask::Verify) {
        Audit audit{source};
        audit.verify();
        return encode(audit.report());
    }

    const auto output = fs::u8path(destination);
    check(!destination.empty() && !fs::exists(output), "Destination already exists");
    for (auto suffix : {"-wal", "-shm", "-journal"})
        check(!fs::exists(fs::u8path(destination + suffix)), "Destination has SQLite sidecars");
    const auto sibling = output.parent_path() / (".worldpages-" + NewAttempt() + ".tmp");
    const auto u8 = sibling.u8string();
    struct Cleanup {
        fs::path file;
        ~Cleanup() {
            std::error_code ec;
            fs::remove(file, ec);
        }
    } cleanup{sibling};
    std::string result;
    {
        Db copy(std::string(u8.begin(), u8.end()), SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
        {
            // SQLite copies a consistent snapshot including committed WAL pages.
            // No write lock on the source while the expensive audit runs.
            SQLite::Backup backup(copy, source);
            check(backup.executeStep() == SQLITE_DONE, "Could not snapshot the ledger");
        }
        check(copy.execAndGet("PRAGMA journal_mode=DELETE").getString() == "delete",
              "Could not detach ledger journal");
        copy.exec("PRAGMA foreign_keys=ON;PRAGMA secure_delete=ON;PRAGMA synchronous=FULL");
        Audit audit{copy};
        audit.verify();
        check(audit.archive == (task == LedgerTask::Restore),
              "Backup requires a live ledger and restore requires a backup");
        if (!workspace.empty())
            check(InspectWorkspace(workspace).level == audit.level,
                  "Workspace belongs to another Level");
        convert(audit);
        result = encode(audit.report());
    }
    // Never replace an active database or an earlier backup, even if a
    // concurrent writer created the destination after the first check.
    fs::create_hard_link(sibling, output);
    return result;
}
} // namespace tour::authoring
