// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "codec.h"
#include "level_snapshot.h"
#include <Engine/WorldPartition/LevelPageAddress.h>
#include <SQLiteCpp/SQLiteCpp.h>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <bcrypt.h>
#else
#include <openssl/evp.h>
#include <openssl/rand.h>
#endif

namespace tour::authoring {
namespace {
using Json = nlohmann::json;
using Query = SQLite::Statement;
using Tx = SQLite::Transaction;
constexpr auto WriteLock = SQLite::TransactionBehavior::IMMEDIATE;
constexpr size_t MaxPageBytes = 8u << 20, MaxRows = 16384, MaxScopes = 1024,
                 MaxChangeBytes = 32u << 20;
void require(bool ok, const char* why) {
    if (!ok)
        throw std::runtime_error(why);
}
bool guid(const std::string& id) {
    return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == std::string::npos &&
           id.find_first_not_of('0') != std::string::npos;
}
void valid(const Level& id) {
    require(guid(id.project) && guid(id.level) && id.world,
            "Missing or invalid project-owned Level identity");
}
void valid(Scope s) {
    constexpr int64_t lo = INT64_MIN >> kLevelPageShift, hi = INT64_MAX >> kLevelPageShift;
    require(s.x >= lo && s.x <= hi && s.z >= lo && s.z <= hi,
            "Page coordinate outside root cell domain");
}
std::string json(const Json& value) {
    return value.dump(-1, ' ', true);
}
std::string credentialSeed() {
    unsigned char data[32];
#ifdef _WIN32
    require(BCryptGenRandom(nullptr, data, sizeof(data), BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0,
            "Missing system entropy");
#else
    require(RAND_bytes(data, sizeof(data)) == 1, "Missing system entropy");
#endif
    return {reinterpret_cast<const char*>(data), sizeof(data)};
}
std::string hash(const std::string& raw) {
    std::array<unsigned char, 32> bytes{};
#ifdef _WIN32
    BCRYPT_ALG_HANDLE alg{};
    require(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0,
            "SHA-256 unavailable");
    const auto rc = BCryptHash(alg,
                               nullptr,
                               0,
                               reinterpret_cast<PUCHAR>(const_cast<char*>(raw.data())),
                               ULONG(raw.size()),
                               bytes.data(),
                               ULONG(bytes.size()));
    BCryptCloseAlgorithmProvider(alg, 0);
    require(rc >= 0, "SHA-256 failed");
#else
    require(EVP_Digest(raw.data(), raw.size(), bytes.data(), nullptr, EVP_sha256(), nullptr) == 1,
            "SHA-256 failed");
#endif
    std::string out;
    out.reserve(64);
    for (auto byte : bytes) {
        constexpr char hex[] = "0123456789abcdef";
        out.push_back(hex[byte >> 4]);
        out.push_back(hex[byte & 15]);
    }
    return out;
}

void canonical(const Level& level, Scope scope, Page& page) {
    valid(level);
    valid(scope);
    require(page.size() <= MaxRows, "Page exceeds node limit");
    std::sort(page.begin(), page.end(), [](auto& a, auto& b) { return a.id < b.id; });
    std::map<std::string_view, size_t> ids;
    const auto normalize = [](auto& values) {
        for (auto& v : values) {
            require(std::isfinite(v), "Nonfinite transform");
            if (v == 0)
                v = 0.0;
        }
    };
    for (size_t i = 0; i < page.size(); ++i) {
        auto& n = page[i];
        require(guid(n.id) && ids.emplace(n.id, i).second, "Invalid or duplicate node");
        require((n.asset.empty() || guid(n.asset)) && (n.parent.empty() || guid(n.parent)),
                "Invalid placement or parent identity");
        require(n.name.size() <= 1024 && n.name.find('\0') == std::string::npos,
                "Invalid node name");
        normalize(n.position);
        normalize(n.rotation);
        normalize(n.scale);
        double length = 0;
        for (auto q : n.rotation)
            length += q * q;
        require(std::abs(length - 1.0) <= .0001, "Invalid rotation quaternion");
        if (n.parent.empty())
            require(RootScope(level, n) == scope, "Root anchor belongs to another page");
    }
    // A long valid chain must not consume call stack. Mark each chain once.
    std::vector<uint8_t> mark(page.size());
    std::vector<size_t> chain;
    for (size_t i = 0; i < page.size(); ++i) {
        chain.clear();
        for (size_t j = i; mark[j] != 2;) {
            require(!mark[j], "Cycle in page hierarchy");
            mark[j] = 1;
            chain.push_back(j);
            if (page[j].parent.empty())
                break;
            auto p = ids.find(page[j].parent);
            require(p != ids.end(), "Missing or cross-page parent");
            j = p->second;
        }
        for (auto j : chain)
            mark[j] = 2;
    }
}
template <class... Ts> void bindAll(Query& q, const Ts&... args) {
    int index = 1;
    (q.bind(index++, args), ...);
}
template <class... Ts> void run(SQLite::Database& db, const char* sql, const Ts&... args) {
    Query q(db, sql);
    bindAll(q, args...);
    q.exec();
}
struct Database {
    SQLite::Database conn;
    Level level;
    std::string workspace;
    Database(std::string path,
             Level id,
             std::string owner,
             Workspace::Access mode = Workspace::Access::CreateOrOpen)
        : conn(path,
               mode == Workspace::Access::Inspect  ? SQLite::OPEN_READONLY
               : mode == Workspace::Access::Update ? SQLite::OPEN_READWRITE
                                                   : SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE,
               mode == Workspace::Access::Inspect ? 5 : 5000),
          level(std::move(id)), workspace(std::move(owner)) {
        valid(level);
        const auto key = json(Json::array({"LevelPages", 1, level, workspace}));
        if (mode != Workspace::Access::Inspect)
            conn.exec("PRAGMA foreign_keys=ON;PRAGMA synchronous=FULL;");
        if (mode != Workspace::Access::CreateOrOpen) {
            require(conn.execAndGet("SELECT value FROM identity").getString() == key,
                    "Workspace changed");
            return;
        }
        Tx tx(conn, WriteLock);
        if (conn.execAndGet("SELECT count(*) FROM sqlite_master WHERE type='table'").getInt() ==
            0) {
            conn.exec("CREATE TABLE identity(value TEXT PRIMARY KEY NOT NULL)");
            run(conn, "INSERT INTO identity VALUES(?)", key);
        } else {
            require(conn.execAndGet("SELECT value FROM identity").getString() == key,
                    "Database belongs to another project, Level, format or workspace");
        }
        tx.commit();
    }
};
} // namespace

static WorkspaceInfo inspect(const std::string& path, bool ledger) {
    SQLite::Database conn(path, SQLite::OPEN_READONLY, 300);
    const auto key = conn.execAndGet("SELECT value FROM identity").getString();
    require(key.size() <= 1024, "Invalid workspace header");
    auto data = Json::parse(key);
    WorkspaceInfo result{data.at(2).get<Level>(), data.at(3).get<std::string>()};
    valid(result.level);
    require((ledger ? result.id.empty() : guid(result.id)) &&
                key == json(Json::array({"LevelPages", 1, result.level, result.id})),
            "Unsupported database type or version");
    return result;
}

WorkspaceInfo InspectWorkspace(const std::string& path) {
    return inspect(path, false);
}
Level InspectLedger(const std::string& path) {
    return inspect(path, true).level;
}

std::string NewAttempt() {
    return hash(credentialSeed()).substr(0, 32);
}
std::string ObjectDigest(const std::string& bytes) {
    return hash(bytes);
}
Scope RootScope(const Level& level, const Node& root) {
    valid(level);
    require(root.parent.empty(), "Only roots define page addresses");
    const auto cell = [](double metres) {
        const auto c = std::floor(metres / 256.);
        require(c >= -0x1p63 && c < 0x1p63, "Anchor outside root cell domain");
        return int64_t(c);
    };
    auto key = AddressLevelPage(level.world, cell(root.position[0]), cell(root.position[2])).page;
    return {key.x, key.z};
}

std::string EncodePage(const Level& level, Scope scope, Page page) {
    canonical(level, scope, page);
    require(!page.empty(), "Use an explicit removal for an empty page");
    auto raw = json(Json{{"format", "level-page-v1"}, {"level", level}, {"scope", scope}}) + "\n";
    for (auto& n : page) {
        raw += json(n);
        raw += '\n';
        require(raw.size() <= MaxPageBytes, "Page exceeds byte limit");
    }
    return raw;
}
Page DecodePage(const Level& level, Scope scope, const std::string& raw) {
    require(!raw.empty() && raw.size() <= MaxPageBytes && raw.back() == '\n',
            "Invalid page length");
    Page page;
    for (auto start = raw.find('\n') + 1; start < raw.size();) {
        const auto end = raw.find('\n', start);
        require(page.size() < MaxRows && end - start <= 16384, "Page record exceeds limit");
        page.push_back(Json::parse(raw.begin() + start, raw.begin() + end).get<Node>());
        start = end + 1;
    }
    // This also rejects unknown or duplicate fields, alternate ordering,
    // a foreign Level, truncated vectors and noncanonical numeric conversions.
    require(EncodePage(level, scope, page) == raw, "Noncanonical or foreign page");
    return page;
}

struct Ledger::Store : Database {
    struct Registry {
        std::string root;
        std::unique_ptr<SQLite::Database> index, cache;
        int64_t indexVersion{-1}, cacheVersion{-1};
    } registry;
    Store(std::string path, Level id, Access access)
        : Database(std::move(path), std::move(id), "",
                   access == Access::Inspect ? Workspace::Access::Inspect
                                             : Workspace::Access::CreateOrOpen) {
        if (access == Access::Inspect)
            return;
        Tx tx(conn, WriteLock);
        conn.exec(R"sql(
CREATE TABLE IF NOT EXISTS clients(workspace TEXT PRIMARY KEY,secret TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS leases(fence INTEGER PRIMARY KEY AUTOINCREMENT,
 x INTEGER,z INTEGER,workspace TEXT,exclusive INTEGER,expires INTEGER,reason TEXT,UNIQUE(x,z,workspace));
CREATE INDEX IF NOT EXISTS lease_expiry ON leases(expires);
CREATE UNIQUE INDEX IF NOT EXISTS exclusive_page ON leases(x,z) WHERE exclusive=1;
CREATE TABLE IF NOT EXISTS reservations(workspace TEXT,attempt TEXT,body TEXT,result TEXT,PRIMARY KEY(workspace,attempt));
CREATE TABLE IF NOT EXISTS revocations(fence INTEGER PRIMARY KEY,at INTEGER,lease TEXT,reason TEXT);
CREATE TABLE IF NOT EXISTS shelves(workspace TEXT,attempt TEXT,digest TEXT,payload TEXT,PRIMARY KEY(workspace,attempt));
CREATE TABLE IF NOT EXISTS shelf_grants(
 owner TEXT,attempt TEXT,recipient TEXT,
 PRIMARY KEY(owner,attempt,recipient),
 FOREIGN KEY(owner,attempt) REFERENCES shelves(workspace,attempt),
 FOREIGN KEY(owner) REFERENCES clients(workspace) ON DELETE CASCADE,
 FOREIGN KEY(recipient) REFERENCES clients(workspace) ON DELETE CASCADE);
CREATE INDEX IF NOT EXISTS shared_with ON shelf_grants(recipient,owner,attempt);
CREATE TABLE IF NOT EXISTS registry(guid TEXT PRIMARY KEY,state TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS feed(epoch TEXT NOT NULL);
INSERT INTO feed SELECT lower(hex(randomblob(16))) WHERE NOT EXISTS (SELECT 1 FROM feed);
CREATE TABLE IF NOT EXISTS events(seq INTEGER PRIMARY KEY AUTOINCREMENT,guid TEXT,state TEXT,previous TEXT);
CREATE TABLE IF NOT EXISTS dependencies(digest TEXT,guid TEXT,PRIMARY KEY(digest,guid));
CREATE TABLE IF NOT EXISTS dependency_index(digest TEXT PRIMARY KEY,refs INTEGER);
CREATE TABLE IF NOT EXISTS commits(
 revision INTEGER PRIMARY KEY, workspace TEXT NOT NULL, attempt TEXT NOT NULL,
 description TEXT NOT NULL, created INTEGER NOT NULL, UNIQUE(workspace,attempt));
CREATE TABLE IF NOT EXISTS objects(digest TEXT PRIMARY KEY, payload TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS object_sizes(digest TEXT PRIMARY KEY REFERENCES objects, bytes INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS versions(
 x INTEGER,z INTEGER,generation INTEGER NOT NULL,revision INTEGER NOT NULL REFERENCES commits,
 digest TEXT REFERENCES objects, PRIMARY KEY(x,z,generation), UNIQUE(x,z,revision));
CREATE INDEX IF NOT EXISTS changed ON versions(revision,x,z);
CREATE INDEX IF NOT EXISTS removed_pages ON versions(x,z,revision) WHERE digest IS NULL;
CREATE TABLE IF NOT EXISTS summaries(
 revision INTEGER NOT NULL,x INTEGER NOT NULL,z INTEGER NOT NULL,side INTEGER NOT NULL,
 digest TEXT NOT NULL,checksum TEXT NOT NULL,PRIMARY KEY(revision,x,z,side));
CREATE TABLE IF NOT EXISTS owners(id TEXT PRIMARY KEY,x INTEGER NOT NULL,z INTEGER NOT NULL);
CREATE INDEX IF NOT EXISTS page_owners ON owners(x,z);
CREATE TABLE IF NOT EXISTS receipts(
 workspace TEXT,attempt TEXT,body TEXT NOT NULL,result TEXT NOT NULL,PRIMARY KEY(workspace,attempt));
)sql");
        tx.commit();
    }
    void check(int64_t at) {
        require(at >= 0 &&
                    at <=
                        conn.execAndGet("SELECT coalesce(max(revision),0) FROM commits").getInt64(),
                "Snapshot is not available");
    }
    static Version version(Query& q) {
        return {{q.getColumn(0).getInt64(), q.getColumn(1).getInt64()},
                q.getColumn(2).getInt64(),
                q.getColumn(3).getInt64(),
                q.getColumn(4).getString()};
    }
    Version at(Scope s, int64_t snapshot) {
        valid(s);
        Query q(conn,
                "SELECT x,z,generation,revision,coalesce(digest,'') FROM versions "
                "WHERE x=? AND z=? AND revision<=? ORDER BY revision DESC LIMIT 1");
        bindAll(q, s.x, s.z, snapshot);
        return q.executeStep() ? version(q) : Version{s, 0, 0, {}};
    }
    std::optional<Receipt> lookup(const std::string& who,
                                  const std::string& attempt,
                                  const std::string* body) {
        require(guid(who) && guid(attempt), "Missing workspace or attempt");
        Query q(conn, "SELECT body,result FROM receipts WHERE workspace=? AND attempt=?");
        bindAll(q, who, attempt);
        if (!q.executeStep())
            return std::nullopt;
        require(!body || q.getColumn(0).getString() == *body,
                "Attempt reused with different changes");
        return Json::parse(q.getColumn(1).getString()).get<Receipt>();
    }
    Receipt evaluate(Change change, bool submit);
};
Ledger::Ledger(std::string path, Level id)
    : Ledger(std::move(path), std::move(id), Access::CreateOrOpen) {}
Ledger::Ledger(std::string path, Level id, Access access)
    : db(std::make_unique<Store>(std::move(path), std::move(id), access)) {}
Ledger::~Ledger() = default;
void Ledger::enableWriteAheadLog() {
    auto& conn = db->conn;
    require(conn.execAndGet("PRAGMA journal_mode=WAL").getString() == "wal" &&
                conn.execAndGet("PRAGMA synchronous").getInt() == 2,
            "Could not enable durable write-ahead logging");
}
const Level& Ledger::identity() const {
    return db->level;
}
int64_t Ledger::head() const {
    return db->conn.execAndGet("SELECT coalesce(max(revision),0) FROM commits").getInt64();
}
Record Ledger::read(Scope s, int64_t snapshot) const {
    auto rows = readBatch({s}, snapshot);
    return std::move(rows.front());
}
#include "page_batch.inl"

std::vector<PageBytes> Ledger::readBytes(const std::vector<Scope>& pages, int64_t snapshot) const {
    require(!pages.empty() && pages.size() <= MaxScopes, "Invalid fetch size");
    Tx tx(db->conn);
    db->check(snapshot);
    Query q(db->conn,
            "SELECT generation,revision,coalesce(v.digest,''),payload FROM versions v "
            "LEFT JOIN objects o ON v.digest=o.digest WHERE x=? AND z=? AND revision<=? ORDER BY "
            "revision DESC LIMIT 1");
    size_t bytes = 0;
    std::set<Scope> seen;
    std::vector<PageBytes> rows;
    rows.reserve(pages.size());
    for (auto s : pages) {
        valid(s);
        require(seen.insert(s).second, "Duplicate fetch scope");
        auto& row = rows.emplace_back();
        row.version.scope = s;
        bindAll(q, s.x, s.z, snapshot);
        if (q.executeStep()) {
            row.version.generation = q.getColumn(0).getInt64();
            row.version.changedAt = q.getColumn(1).getInt64();
            auto& digest = row.version.digest;
            digest = q.getColumn(2).getString();
            if (!digest.empty()) {
                require(!q.isColumnNull(3), "Missing published object");
                auto data = q.getColumn(3).getString();
                bytes += data.size();
                require(bytes <= MaxChangeBytes, "Reduce the fetch batch to 32 MiB");
                require(hash(data) == digest, "Corrupt published object");
                row.body = std::move(data);
            }
        }
        q.reset();
    }
    tx.commit();
    return rows;
}
std::vector<Version> Ledger::scan(Scope min, Scope max, int64_t snapshot) const {
    valid(min);
    valid(max);
    db->check(snapshot);
    require(min.x <= max.x && min.z <= max.z, "Reversed region");
    Query q(db->conn, R"sql(
        SELECT x,z,generation,revision,coalesce(digest,'') FROM versions v
        WHERE x BETWEEN ? AND ? AND z BETWEEN ? AND ? AND revision=(
          SELECT max(revision) FROM versions h WHERE h.x=v.x AND h.z=v.z AND revision<=?)
        ORDER BY x,z)sql");
    bindAll(q, min.x, max.x, min.z, max.z, snapshot);
    std::vector<Version> rows;
    while (q.executeStep()) {
        require(rows.size() < 65536, "Narrow the scan region");
        rows.push_back(Store::version(q));
    }
    return rows;
}
#include "coverage.inl"

std::vector<Commit> Ledger::history(int64_t after,
                                    int64_t through,
                                    std::optional<Scope> page) const {
    db->check(through);
    require(after >= 0 && after <= through, "Invalid history range");
    std::string sql =
        "SELECT x,z,generation,revision,coalesce(digest,''),workspace,attempt,description "
        "FROM versions JOIN commits USING(revision) WHERE revision>? AND revision<=?";
    if (page) {
        valid(*page);
        sql += " AND x=? AND z=?";
    }
    Query q(db->conn, sql + " ORDER BY revision,x,z");
    bindAll(q, after, through);
    if (page) {
        q.bind(3, page->x);
        q.bind(4, page->z);
    }
    std::vector<Commit> out;
    size_t count = 0;
    while (q.executeStep()) {
        require(++count <= 65536 && out.size() < 8192, "Narrow the history range");
        auto v = Store::version(q);
        if (out.empty() || out.back().revision != v.changedAt)
            out.push_back({v.changedAt,
                           q.getColumn(5).getString(),
                           q.getColumn(6).getString(),
                           q.getColumn(7).getString(),
                           {}});
        out.back().versions.push_back(std::move(v));
    }
    return out;
}
std::optional<Receipt> Ledger::lookup(const std::string& who, const std::string& attempt) const {
    return db->lookup(who, attempt, nullptr);
}
#include "leases.inl"

Receipt Ledger::prepare(const Change& c) const {
    return db->evaluate(c, false);
}
Receipt Ledger::submit(const Change& c) {
    return db->evaluate(c, true);
}

// The same transaction serializes ownership validation and publication.
// Prepare is advisory only. Every check runs again at submit.
Receipt Ledger::Store::evaluate(Change change, bool submit) {
    require(change.level == level && guid(change.workspace) && guid(change.attempt),
            "Foreign or invalid change identity");
    require(!change.edits.empty() && change.edits.size() <= MaxScopes &&
                change.guards.size() <= MaxScopes && !change.description.empty() &&
                change.description.size() <= 2048,
            "Invalid change size or description");
    std::set<Scope> touched, guards;
    std::vector<std::string> content;
    size_t size = 0;
    for (auto& edit : change.edits) {
        auto s = edit.before.scope;
        require(touched.insert(s).second, "Duplicate edit");
        canonical(level, s, edit.desired);
        content.push_back(edit.desired.empty() ? std::string{}
                                               : EncodePage(level, s, edit.desired));
        size += content.back().size();
        require(size <= MaxChangeBytes, "Change exceeds byte limit");
    }
    require(!change.light || change.description.find_first_not_of(" \t\r\n") != std::string::npos,
            "Light changes require a goal");
    // Hash authored pages before taking the writer lock.
    std::vector<std::string> digests;
    digests.reserve(content.size());
    for (const auto& data : content)
        digests.push_back(data.empty() ? std::string{} : hash(data));
    const auto original = json(change);
    const auto body = hash(original);
    Tx tx(conn, submit ? WriteLock : SQLite::TransactionBehavior::DEFERRED);
    if (auto prior = lookup(change.workspace, change.attempt, &body))
        return *prior;
    const auto head = conn.execAndGet("SELECT coalesce(max(revision),0) FROM commits").getInt64();
    Receipt receipt{Status::Ready, head, {}, {}};
    for (auto& guard : change.guards) {
        require(guards.insert(guard.scope).second, "Duplicate read guard");
        auto current = at(guard.scope, head);
        if (current != guard)
            receipt.issues.push_back({current, "Read guard changed"});
    }
    const auto atTime = nowMs();
    bool stale = false;
    for (size_t i = 0; i < change.edits.size(); ++i) {
        const auto& e = change.edits[i];
        const Scope s = e.before.scope;
        require(e.snapshot >= 0 && e.snapshot <= head && at(s, e.snapshot) == e.before,
                "Invalid historical page base");
        const auto current = e.snapshot == head ? e.before : at(s, head);
        if (auto issue = guardLease(conn, s, change.workspace, e.fence, atTime))
            receipt.issues.push_back({current, issue});
        receipt.versions.push_back(current);
        if (digests[i] != current.digest && current != e.before) {
            // A change-back can hide a delete/recreate. Never waive that check.
            if (!change.light || e.before.digest == current.digest)
                receipt.issues.push_back({current, "Page changed"});
            else {
                if (current.generation - e.before.generation > 1) {
                    Query removed(conn,
                                  "SELECT 1 FROM versions WHERE x=? AND z=? AND revision>? "
                                  "AND digest IS NULL LIMIT 1");
                    bindAll(removed, s.x, s.z, e.snapshot);
                    if (removed.executeStep()) {
                        receipt.issues.push_back({current, "Page deleted since base"});
                        continue;
                    }
                }
                stale = true;
            }
        }
    }

    // Only the contended path decodes history. Review the entire submission,
    // including both ends of a move, against this transaction's pinned HEAD.
    std::vector<Write> combined;
    if (stale && receipt.issues.empty()) {
        Query object(conn, "SELECT payload FROM objects WHERE digest=?");
        size_t remaining = MaxChangeBytes;
        auto load = [&](Record& row) {
            if (row.version.digest.empty())
                return true;
            object.bind(1, row.version.digest);
            require(object.executeStep(), "Missing merge input");
            const auto payload = object.getColumn(0).getString();
            object.reset();
            require(hash(payload) == row.version.digest, "Corrupt merge input");
            if (payload.size() > remaining)
                return false;
            remaining -= payload.size();
            row.nodes = DecodePage(level, row.version.scope, payload);
            return true;
        };
        std::vector<Conflict> review;
        for (size_t i = 0; i < change.edits.size(); ++i) {
            const auto& edit = change.edits[i];
            const auto& current = receipt.versions[i];
            Conflict row{{edit.before, {}}, {}, {current, {}}, edit.desired};
            if (!load(row.base) || !load(row.incoming)) {
                receipt.issues.push_back({current, "Merge input exceeds 32 MiB"});
                break;
            }
            review.push_back(std::move(row));
        }
        if (receipt.issues.empty()) {
            auto plan = ReviewMerge(level, review);
            if (!plan.ready()) {
                const auto reason =
                    plan.reason + (plan.node.empty() ? "" : " at node " + plan.node);
                for (size_t i = 0; i < review.size(); ++i)
                    if (review[i].base.version != receipt.versions[i])
                        receipt.issues.push_back({receipt.versions[i], reason});
            } else {
                combined = std::move(plan.edits);
                size_t total = 0;
                for (size_t i = 0; i < combined.size(); ++i) {
                    const auto& w = combined[i];
                    require(w.scope == receipt.versions[i].scope, "Merge order changed");
                    try {
                        content[i] =
                            w.nodes.empty() ? std::string{} : EncodePage(level, w.scope, w.nodes);
                        total += content[i].size();
                        require(total <= MaxChangeBytes, "Merged change exceeds byte limit");
                    } catch (const std::runtime_error& error) {
                        receipt.issues.push_back({receipt.versions[i], error.what()});
                        break;
                    }
                    digests[i] = content[i].empty() ? std::string{} : hash(content[i]);
                }
            }
        }
    }
    auto desired = [&](size_t i) -> const Page& {
        return combined.empty() ? change.edits[i].desired : combined[i].nodes;
    };
    std::map<std::string, Scope> candidate;
    std::vector<size_t> delta;
    for (size_t i = 0; i < change.edits.size(); ++i) {
        const auto& current = receipt.versions[i];
        const Scope s = current.scope;
        if (digests[i] != current.digest)
            delta.push_back(i);
        Query owner(conn, "SELECT x,z FROM owners WHERE id=?");
        for (const auto& n : desired(i)) {
            if (!candidate.emplace(n.id, s).second) {
                receipt.issues.push_back({current, "Node occurs in multiple pages"});
                break;
            }
            owner.bind(1, n.id);
            if (owner.executeStep() && !touched.contains(Scope{owner.getColumn(0).getInt64(),
                                                               owner.getColumn(1).getInt64()})) {
                receipt.issues.push_back({current, "Node already owned by an unchanged page"});
                break;
            }
            owner.reset();
        }
    }
    if (!receipt.issues.empty())
        receipt.status = Status::Blocked;
    if (!submit)
        return receipt;
    if (receipt.status != Status::Blocked && delta.empty())
        receipt.status = Status::Unchanged;
    if (receipt.status == Status::Ready) {
        require(head < INT64_MAX, "Revision exhausted");
        receipt.revision = head + 1;
        receipt.status = Status::Published;
        run(conn,
            "INSERT INTO commits VALUES(?,?,?,?,unixepoch())",
            receipt.revision,
            change.workspace,
            change.attempt,
            change.description);
        // Release all old owners before claiming any. This also permits swaps.
        for (auto i : delta) {
            const auto s = change.edits[i].before.scope;
            run(conn, "DELETE FROM owners WHERE x=? AND z=?", s.x, s.z);
        }
        Query claim(conn, "INSERT INTO owners VALUES(?,?,?)");
        for (auto i : delta) {
            const auto& edit = change.edits[i];
            const auto s = edit.before.scope;
            auto& v = receipt.versions[i];
            require(v.generation < INT64_MAX, "Page generation exhausted");
            v.generation++;
            v.changedAt = receipt.revision;
            v.digest = digests[i];
            if (!v.digest.empty()) {
                run(conn, "INSERT OR IGNORE INTO objects VALUES(?,?)", v.digest, content[i]);
                run(conn,
                    "INSERT OR REPLACE INTO object_sizes VALUES(?,?)",
                    v.digest,
                    int64_t(content[i].size()));
                Query verify(conn, "SELECT payload FROM objects WHERE digest=?");
                verify.bind(1, v.digest);
                require(verify.executeStep() && verify.getColumn(0).getString() == content[i],
                        "Existing object disagrees with digest");
            }
            run(conn,
                "INSERT INTO versions VALUES(?,?,?,?,nullif(?,''))",
                s.x,
                s.z,
                v.generation,
                v.changedAt,
                v.digest);
            if (!v.digest.empty()) {
                std::set<std::string> deps;
                for (const auto& n : desired(i))
                    if (!n.asset.empty())
                        deps.insert(n.asset);
                for (const auto& id : deps)
                    run(conn, "INSERT OR IGNORE INTO dependencies VALUES(?,?)", v.digest, id);
                run(conn,
                    "INSERT OR IGNORE INTO dependency_index VALUES(?,?)",
                    v.digest,
                    int(deps.size()));
            }
            for (const auto& n : desired(i)) {
                bindAll(claim, n.id, s.x, s.z);
                claim.exec();
                claim.reset();
            }
        }
    }
    // If publication cannot be proved safe, the losing side survives even
    // loss of the client. The receipt pins the other side in versions.
    if (receipt.status == Status::Blocked && change.light)
        saveShelf(conn, change, original, body);
    run(conn,
        "INSERT INTO receipts VALUES(?,?,?,?)",
        change.workspace,
        change.attempt,
        body,
        json(receipt));
    tx.commit();
    return receipt;
}

struct Workspace::Store : Database {
    bool indexed = false;
    bool hasDirtyColumn() {
        return conn.execAndGet(
                       "SELECT EXISTS(SELECT 1 FROM pragma_table_info('pages') WHERE name='dirty')")
                   .getInt() != 0;
    }
    Store(std::string path, Level level, std::string id, Access mode)
        : Database(std::move(path), std::move(level), std::move(id), mode) {
        indexed = hasDirtyColumn();
        if (mode == Access::Inspect || (mode == Access::Update && indexed))
            return;
        Tx tx(conn, WriteLock);
        if (mode == Access::CreateOrOpen) {
            conn.exec(R"sql(
CREATE TABLE IF NOT EXISTS access(secret TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS streams(name TEXT PRIMARY KEY,interest TEXT NOT NULL,cursor TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS observed(name TEXT,guid TEXT,state TEXT NOT NULL,PRIMARY KEY(name,guid));
CREATE TABLE IF NOT EXISTS notices(id INTEGER PRIMARY KEY AUTOINCREMENT,policy INTEGER,event TEXT);
CREATE TABLE IF NOT EXISTS pages(x INTEGER,z INTEGER,data TEXT NOT NULL,incoming TEXT,dirty INTEGER NOT NULL,PRIMARY KEY(x,z));
CREATE TABLE IF NOT EXISTS actions(id INTEGER PRIMARY KEY,prior TEXT NOT NULL,updated TEXT NOT NULL,undone INTEGER NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS changes(attempt TEXT PRIMARY KEY,body TEXT NOT NULL,receipt TEXT,review TEXT,archived INTEGER NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS frozen(x INTEGER,z INTEGER,attempt TEXT NOT NULL REFERENCES changes,PRIMARY KEY(x,z));
)sql");
            if (!conn.execAndGet("SELECT count(*) FROM access").getInt())
                run(conn, "INSERT INTO access VALUES(?)", hash(credentialSeed()));
        }
        // Old private workspaces already index the changed coordinates.
        // Reuse that index during the first writable open, then maintain
        // the flag with the page instead of parsing entire JSON arrays in
        // SQLite on every write. Inspection never changes a database.
        if (!hasDirtyColumn()) {
            conn.exec(R"sql(
ALTER TABLE pages ADD COLUMN dirty INTEGER NOT NULL DEFAULT 0;
UPDATE pages SET dirty=1 WHERE json_extract(data,'$.working')<>json_extract(data,'$.base.nodes');
DROP INDEX IF EXISTS changed_pages;
)sql");
        }
        conn.exec("CREATE INDEX IF NOT EXISTS changed_pages ON pages(x,z) WHERE dirty=1");
        indexed = true;
        tx.commit();
    }
    std::optional<Local> find(Scope s) {
        valid(s);
        Query q(conn, "SELECT data FROM pages WHERE x=? AND z=?");
        bindAll(q, s.x, s.z);
        if (!q.executeStep())
            return std::nullopt;
        auto local = Json::parse(q.getColumn(0).getString()).get<Local>();
        const auto& version = local.base.version;
        require(version.scope == s && local.snapshot >= version.changedAt &&
                    (local.base.nodes.empty()
                         ? version.digest.empty()
                         : hash(EncodePage(level, s, local.base.nodes)) == version.digest),
                "Damaged workspace base");
        canonical(level, s, local.working);
        return local;
    }
    Local get(Scope s) {
        auto result = find(s);
        require(result.has_value(), "Page unavailable offline");
        return std::move(*result);
    }
    bool reserved(Scope s) {
        Query q(conn, "SELECT 1 FROM frozen WHERE x=? AND z=?");
        bindAll(q, s.x, s.z);
        return q.executeStep();
    }
    void update(const Local& local, bool clearIncoming = false) {
        const auto s = local.base.version.scope;
        run(conn,
            "INSERT INTO pages(x,z,data,dirty) VALUES(?,?,?,?) ON CONFLICT(x,z) DO UPDATE SET "
            "data=excluded.data,dirty=excluded.dirty,incoming=CASE WHEN ? THEN NULL ELSE incoming "
            "END",
            s.x,
            s.z,
            json(local),
            int(local.dirty()),
            int(clearIncoming));
    }
    void replace(const Local& local) {
        update(local, true);
    }
    // Persist one row per page, with a small key list for ownership links
    // and checkpointing. Prior data can exceed the authored request budget
    // when an edit removes or replaces a large set of existing pages.
    struct History {
        SQLite::Database& conn;
        int64_t action{};
        size_t bytes{};
        Json index = Json::array();
        bool changed{};
        explicit History(SQLite::Database& connection) : conn(connection) {
            conn.exec(R"sql(
CREATE TABLE IF NOT EXISTS action_pages(
 action INTEGER NOT NULL REFERENCES actions(id) ON DELETE CASCADE,
 x INTEGER NOT NULL,z INTEGER NOT NULL,
 prior TEXT NOT NULL,updated TEXT NOT NULL,
 PRIMARY KEY(action,x,z));
)sql");
            run(conn, "INSERT INTO actions(prior,updated) VALUES('paged','[]')");
            action = conn.getLastInsertRowid();
        }
        void add(Scope s, const Page& before, const Page& after) {
            auto updated = json(after);
            bytes += updated.size();
            require(bytes <= MaxChangeBytes, "Local edit exceeds limit");
            const auto prior = json(before);
            index.push_back(Json{{"scope", s}, {"prior", hash(prior)}, {"updated", hash(updated)}});
            run(conn,
                "INSERT INTO action_pages VALUES(?,?,?,?,?)",
                action,
                s.x,
                s.z,
                prior,
                updated);
            changed |= before != after;
        }
        void finish() {
            if (!changed) {
                run(conn, "DELETE FROM actions WHERE id=?", action);
                return;
            }
            run(conn, "DELETE FROM actions WHERE undone=1");
            run(conn, "UPDATE actions SET updated=? WHERE id=?", json(index), action);
        }
    };
    void record(std::vector<Write> writes) {
        require(!writes.empty() && writes.size() <= MaxScopes, "Invalid edit size");
        History history(conn);
        for (auto& item : writes) {
            const auto s = item.scope;
            auto local = get(s);
            canonical(level, s, item.nodes);
            history.add(s, local.working, item.nodes);
            local.working = std::move(item.nodes);
            update(local);
        }
        history.finish();
    }
    static void match(const Local& local, const Local& reviewed) {
        require(reviewed.snapshot == local.snapshot &&
                    reviewed.base.version == local.base.version &&
                    reviewed.working == local.working,
                "Page changed since review. Refresh and retry.");
    }
    bool step(bool redo) {
        Tx tx(conn, WriteLock);
        Query q(
            conn,
            redo ? "SELECT id,prior,updated FROM actions WHERE undone=1 ORDER BY id LIMIT 1"
                 : "SELECT id,prior,updated FROM actions WHERE undone=0 ORDER BY id DESC LIMIT 1");
        if (!q.executeStep())
            return false;
        int64_t pos = q.getColumn(0).getInt64();
        bool paged = q.getColumn(1).getString() == "paged";
        // Inline groups written before page storage still need to undo even
        // when their total prior bytes exceed the current edit limit.
        auto rows = Json::parse(q.getColumn(redo || paged ? 2 : 1).getString());
        q.reset();
        require(rows.is_array() && !rows.empty() && rows.size() <= MaxScopes, "Invalid undo group");
        std::set<Scope> seen;
        for (auto& row : rows) {
            auto s = row.at("scope").get<Scope>();
            require(seen.insert(s).second, "Duplicate history page");
            auto local = get(s);
            if (paged) {
                Query page(conn,
                           redo ? "SELECT updated FROM action_pages WHERE action=? AND x=? AND z=?"
                                : "SELECT prior FROM action_pages WHERE action=? AND x=? AND z=?");
                bindAll(page, pos, s.x, s.z);
                require(page.executeStep(), "Missing history page");
                auto payload = page.getColumn(0).getString();
                require(hash(json(local.working)) ==
                            row.at(redo ? "prior" : "updated").get<std::string>(),
                        "Working page differs from history");
                require(hash(payload) == row.at(redo ? "updated" : "prior").get<std::string>(),
                        "Damaged history page");
                local.working = Json::parse(payload).get<Page>();
            } else
                local.working = row.at("nodes").get<Page>();
            canonical(level, s, local.working);
            update(local);
        }
        run(conn, "UPDATE actions SET undone=? WHERE id=?", int(!redo), pos);
        tx.commit();
        return true;
    }
    // A group cannot be split across commits or replay over a changed base.
    // Remove only affected undo groups, leaving disjoint offline work intact.
    void checkpoint(std::set<Scope> scopes, bool rejectSplit) {
        Query q(conn, "SELECT id,updated,undone FROM actions ORDER BY id DESC");
        std::vector<int64_t> remove;
        while (q.executeStep()) {
            const auto keys = Json::parse(q.getColumn(1).getString());
            std::vector<Scope> touched;
            for (auto& row : keys)
                touched.push_back(row.at("scope").get<Scope>());
            auto count = std::count_if(
                touched.begin(), touched.end(), [&](Scope s) { return scopes.contains(s); });
            if (!count)
                continue;
            require(!rejectSplit || q.getColumn(2).getInt() || size_t(count) == touched.size(),
                    "Freeze all pages of a grouped edit together");
            remove.push_back(q.getColumn(0).getInt64());
            scopes.insert(touched.begin(), touched.end());
        }
        for (auto id : remove)
            run(conn, "DELETE FROM actions WHERE id=?", id);
    }
};

Workspace::Workspace(std::string path, Level level, std::string id, Access access) {
    require(guid(id), "Invalid workspace identity");
    db = std::make_unique<Store>(std::move(path), std::move(level), std::move(id), access);
}
Workspace::~Workspace() = default;
int64_t Workspace::externalRevision() const {
    return db->conn.execAndGet("PRAGMA data_version").getInt64();
}
std::optional<Receipt> Workspace::receipt(const std::string& attempt) const {
    Query q(db->conn, "SELECT receipt FROM changes WHERE attempt=?");
    q.bind(1, attempt);
    require(q.executeStep(), "No such local commit");
    if (q.isColumnNull(0))
        return std::nullopt;
    return Json::parse(q.getColumn(0).getString()).get<Receipt>();
}
std::optional<Local> Workspace::read(Scope s) const {
    return db->find(s);
}
std::vector<Scope> Workspace::pages() const {
    Query q(db->conn, "SELECT x,z FROM pages ORDER BY x,z");
    std::vector<Scope> out;
    while (q.executeStep())
        out.push_back({q.getColumn(0).getInt64(), q.getColumn(1).getInt64()});
    return out;
}
std::vector<Scope> Workspace::changedPages() const {
    Query q(db->conn,
            db->indexed
                ? "SELECT x,z FROM pages WHERE dirty=1 ORDER BY x,z"
                : "SELECT x,z FROM pages WHERE "
                  "json_extract(data,'$.working')<>json_extract(data,'$.base.nodes') ORDER BY x,z");
    std::vector<Scope> out;
    while (q.executeStep())
        out.push_back({q.getColumn(0).getInt64(), q.getColumn(1).getInt64()});
    return out;
}
void Workspace::sync(const Repository& source,
                     std::vector<Scope> scopes,
                     int64_t snapshot,
                     uint32_t rangeBytes) {
    require(source.identity() == db->level, "Foreign Level");
    require(!scopes.empty() && scopes.size() <= MaxScopes, "Invalid fetch size");
    // Resolve the complete immutable snapshot before taking a workspace lock.
    StagedPages rows(source, scopes, snapshot, rangeBytes);
    Tx tx(db->conn, WriteLock);
    std::set<Scope> changed;
    for (size_t i = 0; i < scopes.size(); i++) {
        const auto s = scopes[i];
        auto remote = rows.take(i);
        require(remote.version.scope == s && remote.version.changedAt <= snapshot,
                "Wrong snapshot");
        auto local = db->find(s);
        require(!local || local->snapshot <= snapshot, "Refusing to rewind workspace");
        auto staged = incoming(s);
        require(!staged || staged->snapshot <= snapshot, "Refusing to rewind staged snapshot");
        if (local && (db->reserved(s) || local->dirty())) {
            run(db->conn,
                "UPDATE pages SET incoming=? WHERE x=? AND z=?",
                json(Local{snapshot, remote, remote.nodes}),
                s.x,
                s.z);
        } else {
            if (local && local->base.version != remote.version)
                changed.insert(s);
            db->replace({snapshot, remote, remote.nodes});
        }
    }
    if (!changed.empty())
        db->checkpoint(changed, false);
    tx.commit();
}
void Workspace::edit(std::vector<Write> writes) {
    Tx tx(db->conn, WriteLock);
    db->record(std::move(writes));
    tx.commit();
}
Scope Workspace::setPosition(const Local& reviewed,
                             const std::string& node,
                             std::array<double, 3> position) {
    const auto source = reviewed.base.version.scope;
    for (double v : position)
        require(std::isfinite(v), "Invalid placement position");
    Tx tx(db->conn, WriteLock);
    auto local = db->get(source);
    Store::match(local, reviewed);
    auto& rows = local.working;
    auto it = std::find_if(rows.begin(), rows.end(), [&](const Node& n) { return n.id == node; });
    require(it != rows.end(), "Placement no longer exists on this page.");
    if (it->position == position)
        return source;
    it->position = position;
    const auto dest = it->parent.empty() ? RootScope(db->level, *it) : source;
    std::vector<Write> writes;
    if (dest != source) {
        auto target = db->get(dest);
        // Page storage is in GUID order, never hierarchy order. Traverse
        // iteratively so deep chains and children before parents work too.
        std::map<std::string_view, std::vector<size_t>> children;
        for (size_t i = 0; i < rows.size(); ++i)
            if (!rows[i].parent.empty())
                children[rows[i].parent].push_back(i);
        std::vector<size_t> queue{size_t(it - rows.begin())};
        for (size_t head = 0; head < queue.size(); ++head) {
            if (auto q = children.find(rows[queue[head]].id); q != children.end())
                queue.insert(queue.end(), q->second.begin(), q->second.end());
        }
        children.clear();
        for (auto index : queue) {
            target.working.push_back(std::move(rows[index]));
            rows[index].id.clear();
        }
        std::erase_if(rows, [](auto& n) { return n.id.empty(); });
        writes.push_back({dest, std::move(target.working)});
    }
    writes.push_back({source, std::move(rows)});
    db->record(std::move(writes));
    tx.commit();
    return dest;
}

namespace {
PageReview summarize(const Local& local, const std::string& working) {
    return {local.base.version,
            local.snapshot,
            hash(working),
            local.base.nodes.size(),
            local.working.size(),
            local.dirty()};
}

std::vector<Scope> linkedScopes(SQLite::Database& conn, Scope page) {
    valid(page);
    // Only on explicit review. Follow every edit containing an affected
    // page, including later moves of the same subtree (A -> B -> C).
    Query q(conn,
            "SELECT a.id,json_extract(w.value,'$.scope.x'),json_extract(w.value,'$.scope.z') "
            "FROM actions a,json_each(a.updated) w WHERE a.undone=0 ORDER BY a.id");
    std::map<Scope, std::vector<Scope>> links;
    std::optional<int64_t> action;
    Scope first{};
    while (q.executeStep()) {
        auto id = q.getColumn(0).getInt64();
        Scope s{q.getColumn(1).getInt64(), q.getColumn(2).getInt64()};
        if (action != id) {
            action = id;
            first = s;
        } else {
            links[first].push_back(s);
            links[s].push_back(first);
        }
    }
    std::set<Scope> group{page};
    std::vector<Scope> queue{page};
    for (size_t i = 0; i < queue.size(); ++i) {
        for (auto next : links[queue[i]]) {
            if (group.insert(next).second) {
                require(group.size() <= MaxScopes, "Too many linked pages");
                queue.push_back(next);
            }
        }
    }
    return {group.begin(), group.end()};
}
} // namespace

PageReview Local::review() const {
    return summarize(*this, json(working));
}

std::vector<Scope> Workspace::linkedPages(Scope page) const {
    Tx tx(db->conn);
    auto keys = linkedScopes(db->conn, page);
    Query cached(db->conn, "SELECT 1 FROM pages WHERE x=? AND z=?");
    for (auto s : keys) {
        bindAll(cached, s.x, s.z);
        require(cached.executeStep(), "Page unavailable offline");
        cached.reset();
    }
    tx.commit();
    return keys;
}

std::vector<PageReview> Workspace::reviewGroup(Scope page) const {
    Tx tx(db->conn);
    std::vector<PageReview> result;
    for (auto s : linkedScopes(db->conn, page))
        result.push_back(db->get(s).review());
    tx.commit();
    return result;
}
bool Workspace::canUndo() const {
    return db->conn.execAndGet("SELECT EXISTS(SELECT 1 FROM actions WHERE undone=0)").getInt() != 0;
}
bool Workspace::canRedo() const {
    return db->conn.execAndGet("SELECT EXISTS(SELECT 1 FROM actions WHERE undone=1)").getInt() != 0;
}
bool Workspace::undo() {
    return db->step(false);
}
bool Workspace::redo() {
    return db->step(true);
}
Change Workspace::freeze(std::string attempt,
                         std::string description,
                         std::vector<Scope> scopes,
                         std::vector<Fence> fences,
                         std::span<const PageReview> reviewed,
                         bool light) {
    require(!light || description.find_first_not_of(" \t\r\n") != std::string::npos,
            "Light changes require a goal");
    require(reviewed.empty() || reviewed.size() == scopes.size(), "Incomplete page review");
    require(guid(attempt) && !description.empty() && description.size() <= 2048 &&
                !scopes.empty() && scopes.size() <= MaxScopes,
            "Invalid changelist");
    Tx tx(db->conn, WriteLock);
    Change c{db->level, db->workspace, std::move(attempt), std::move(description), {}, {}, light};
    std::set<Scope> seen;
    size_t bytes = 0;
    for (auto s : scopes) {
        require(seen.insert(s).second && !db->reserved(s), "Overlapping pending change");
        auto local = db->get(s);
        auto working = json(local.working);
        if (!reviewed.empty())
            require(reviewed[c.edits.size()] == summarize(local, working),
                    "Page changed since review. Refresh and retry.");
        bytes += working.size();
        require(bytes <= MaxChangeBytes, "Changelist exceeds limit");
        c.edits.push_back({local.base.version, local.snapshot, std::move(local.working)});
    }
    for (const auto& fence : fences) {
        auto it = std::find_if(c.edits.begin(), c.edits.end(), [&](const Edit& e) {
            return e.before.scope == fence.scope;
        });
        require(it != c.edits.end() && !it->fence && fence.fence > 0, "Invalid commit fence");
        it->fence = fence.fence;
    }
    db->checkpoint(seen, true);
    run(db->conn, "INSERT INTO changes(attempt,body) VALUES(?,?)", c.attempt, json(c));
    for (auto s : scopes)
        run(db->conn, "INSERT INTO frozen VALUES(?,?,?)", s.x, s.z, c.attempt);
    tx.commit();
    return c;
}
void Workspace::applyShelf(const Repository& repo,
                           const std::string& owner,
                           const std::string& attempt,
                           const Change* reviewed,
                           uint32_t rangeBytes) {
    require(repo.identity() == db->level && guid(owner) && guid(attempt), "Invalid shelf identity");
    auto change = repo.shelf(db->workspace, attempt, owner);
    require(change.level == db->level && change.workspace == owner && change.attempt == attempt &&
                !change.edits.empty() && change.edits.size() <= MaxScopes,
            "Unexpected shelf");
    require(!reviewed || *reviewed == change, "Shelf changed since review");
    require(change.guards.empty(), "Read guards require a separate guarded change");
    // A cold workspace can request the owner's exact historical bases. Do
    // all service calls before starting a local write transaction. Never
    // silently rewind a cached page or update an existing draft.
    std::map<int64_t, std::vector<Scope>> missing;
    std::map<Scope, size_t> offsets;
    {
        // Test membership without hydrating the working copy. Perform all
        // checks below inside the transaction, including any page that
        // became cached while the remote reads were in progress.
        Query cached(db->conn, "SELECT 1 FROM pages WHERE x=? AND z=?");
        for (auto& edit : change.edits) {
            const auto s = edit.before.scope;
            valid(s);
            require(offsets.emplace(s, MaxScopes).second, "Duplicate shelf page");
            bindAll(cached, s.x, s.z);
            if (!cached.executeStep())
                missing[edit.snapshot].push_back(s);
            cached.reset();
        }
    }
    StagedPages stage(repo, rangeBytes);
    for (auto& [at, keys] : missing) {
        auto slot = stage.append(keys, at);
        for (auto s : keys)
            offsets.at(s) = slot++;
    }

    Tx tx(db->conn, WriteLock);
    Store::History history(db->conn);
    for (auto& edit : change.edits) {
        const auto s = edit.before.scope;
        auto local = db->find(s);
        if (!local) {
            const auto slot = offsets.at(s);
            require(slot < stage.size(), "Refresh the shelf bases");
            local.emplace();
            local->snapshot = edit.snapshot;
            local->base = stage.take(slot);
            require(local->base.version.changedAt <= local->snapshot, "Unexpected shelf base");
        } else
            require(!local->dirty(), "Page has local or incoming work");
        require(local->base.version == edit.before, "Shelf base differs from cached page");
        require(!db->reserved(s) && !incoming(s), "Page has local or incoming work");
        canonical(db->level, s, edit.desired);
        history.add(s, local->base.nodes, edit.desired);
        local->working = std::move(edit.desired);
        db->replace(*local);
    }
    require(history.changed, "Shelf has no changes");
    history.finish();
    tx.commit();
}

Change Workspace::frozen(const std::string& attempt) const {
    Query q(db->conn, "SELECT body FROM changes WHERE attempt=?");
    q.bind(1, attempt);
    require(q.executeStep(), "No such local commit");
    auto c = Json::parse(q.getColumn(0).getString()).get<Change>();
    require(c.level == db->level && c.workspace == db->workspace && c.attempt == attempt,
            "Corrupt local commit");
    return c;
}
std::vector<std::string> Workspace::pending() const {
    Query q(db->conn, "SELECT attempt FROM changes WHERE archived=0 ORDER BY rowid");
    std::vector<std::string> ids;
    while (q.executeStep())
        ids.push_back(q.getColumn(0).getString());
    return ids;
}
std::optional<Local> Workspace::incoming(Scope s) const {
    valid(s);
    Query q(db->conn, "SELECT incoming FROM pages WHERE x=? AND z=?");
    bindAll(q, s.x, s.z);
    if (!q.executeStep() || q.isColumnNull(0))
        return std::nullopt;
    return Json::parse(q.getColumn(0).getString()).get<Local>();
}
#include "workspace_review.inl"

Receipt Workspace::submit(Repository& dest, const std::string& attempt) {
    require(dest.identity() == db->level, "Foreign Level");
    if (auto prior = receipt(attempt)) {
        // The receipt is terminal. A restored ledger might not contain
        // it, so a comparison retry must never issue a new publication.
        auto remote = dest.lookup(db->workspace, attempt);
        require(remote && json(*remote) == json(*prior),
                "Ledger lost or changed the recorded receipt");
        if (comparison(attempt).incomplete)
            finishReview(db->conn, dest, attempt, *prior);
        return *prior;
    }
    auto change = frozen(attempt);
    // No local write transaction spans publication. A lost response is
    // recovered by sending the immutable body with the original ID.
    auto reply = dest.submit(change);
    require(reply.status != Status::Ready && reply.versions.size() == change.edits.size(),
            "Invalid receipt");
    // Only merged pages can differ from the frozen bytes. Fetch those at
    // the receipt revision before taking the local lock, never at latest.
    std::map<Scope, size_t> merged;
    std::vector<Scope> keys;
    if (reply.published()) {
        for (size_t i = 0; i < change.edits.size(); ++i) {
            const auto& edit = change.edits[i];
            const auto s = edit.before.scope;
            auto expected =
                edit.desired.empty() ? std::string{} : hash(EncodePage(db->level, s, edit.desired));
            if (reply.versions[i].digest != expected) {
                require(change.light, "Publication differs from frozen page");
                merged.emplace(s, keys.size());
                keys.push_back(s);
            }
        }
    }
    std::optional<StagedPages> stage;
    if (!keys.empty())
        stage.emplace(dest, keys, reply.revision);
    Tx tx(db->conn, WriteLock);
    Query q(db->conn, "SELECT receipt FROM changes WHERE attempt=?");
    q.bind(1, attempt);
    require(q.executeStep(), "Missing attempt");
    if (!q.isColumnNull(0)) {
        require(q.getColumn(0).getString() == json(reply), "Conflicting receipt");
        q.reset();
        tx.commit();
        if (comparison(attempt).incomplete)
            finishReview(db->conn, dest, attempt, reply);
        return reply;
    }
    q.reset();
    // A successor gesture may depend on the old placement (including a
    // cross-page move). In that case keep the whole group for local review
    // instead of silently rebasing the gesture onto somebody else's edit.
    bool reconcile = !reply.published();
    if (stage) {
        std::set<Scope> group;
        for (const auto& edit : change.edits) {
            group.insert(edit.before.scope);
            if (db->get(edit.before.scope).working != edit.desired)
                reconcile = true;
        }
        if (!reconcile)
            db->checkpoint(group, false);
    }
    Comparison review;
    for (size_t i = 0; i < change.edits.size(); i++) {
        auto& edit = change.edits[i];
        const auto& version = reply.versions[i];
        const auto s = edit.before.scope;
        require(version.scope == s && version.changedAt <= reply.revision, "Wrong receipt version");
        auto local = db->get(s);
        require(db->reserved(s) && local.base.version == edit.before, "Pending base was replaced");
        if (!reconcile) {
            local.snapshot = reply.revision;
            if (auto it = merged.find(s); it != merged.end()) {
                auto record = stage->take(it->second);
                require(record.version == version, "Merged page differs from receipt");
                local.working = record.nodes;
                local.base = std::move(record);
            } else
                local.base = {version, std::move(edit.desired)};
            // Preserve any successor edit made after the commit was frozen.
            auto newer = incoming(s);
            if (newer && newer->snapshot > reply.revision)
                db->update(local);
            else
                db->replace(local);
        } else {
            pinReview(db->conn,
                      attempt,
                      review,
                      {std::move(local.base),
                       std::move(edit.desired),
                       {version, {}},
                       std::move(local.working)});
        }
    }
    run(db->conn,
        "UPDATE changes SET receipt=?,review=?,archived=? WHERE attempt=?",
        json(reply),
        reconcile ? json(review) : "[]",
        int(!reconcile),
        attempt);
    if (!reconcile)
        run(db->conn, "DELETE FROM frozen WHERE attempt=?", attempt);
    tx.commit();
    if (reconcile)
        finishReview(db->conn, dest, attempt, reply);
    return reply;
}
// Compare the entire attempt in one pass so a cross-page move is a
// change of ownership, never an unrelated delete and insertion.
MergePlan ReviewMerge(const Level& level, std::span<const Conflict> review) {
    require(!review.empty() && review.size() <= MaxScopes, "Invalid comparison");
    struct Site {
        Scope page{};
        const Node* node = nullptr;
        bool operator==(const Site& other) const {
            if (!node || !other.node)
                return node == other.node;
            return page == other.page && *node == *other.node;
        }
    };
    MergePlan result;
    std::map<Scope, size_t> pages;
    std::map<std::string_view, std::array<Site, 3>> sites;
    for (const auto& row : review) {
        const auto page = row.base.version.scope;
        require(page == row.incoming.version.scope &&
                    pages.emplace(page, result.edits.size()).second,
                "Invalid comparison scope");
        result.edits.push_back({page, {}});
        const Page* sides[] = {&row.base.nodes, &row.working, &row.incoming.nodes};
        for (size_t side = 0; side < 3; ++side) {
            for (const auto& node : *sides[side]) {
                auto& slot = sites[node.id][side];
                if (slot.node)
                    return {{}, node.id, "Duplicate owner"};
                slot = {page, &node};
            }
        }
    }
    const auto placement = [](const Site& site) {
        const auto& n = *site.node;
        return std::tie(site.page, n.parent, n.position, n.rotation, n.scale);
    };
    for (const auto& [id, group] : sites) {
        const auto& [base, ours, theirs] = group;
        if (ours == theirs || base == theirs || base == ours) {
            const auto& chosen = base == ours ? theirs : ours;
            if (chosen.node)
                result.edits[pages.at(chosen.page)].nodes.push_back(*chosen.node);
            continue;
        }
        if (!base.node)
            return {{}, std::string(id), "Different additions"};
        if (!ours.node || !theirs.node)
            return {{}, std::string(id), "Delete versus edit"};

        // Selecting a parent from one branch and a local pose from the
        // other can silently move an object. Treat all four as one field.
        if (placement(base) != placement(ours) && placement(base) != placement(theirs) &&
            placement(ours) != placement(theirs))
            return {{}, std::string(id), "Different transforms or parents"};
        const auto& pose = placement(base) == placement(ours) ? theirs : ours;
        auto& node = result.edits[pages.at(pose.page)].nodes.emplace_back(*pose.node);
        const auto merge = [&](std::string Node::* field) {
            const auto& old = base.node->*field;
            const auto& local = ours.node->*field;
            const auto& incoming = theirs.node->*field;
            if (local != incoming && local != old && incoming != old)
                return false;
            node.*field = local == old ? incoming : local;
            return true;
        };
        if (!merge(&Node::name))
            return {{}, node.id, "Different names"};
        if (!merge(&Node::asset))
            return {{}, node.id, "Different asset references"};
    }
    // A combination of valid inputs can still introduce cycles,
    // a dangling child or a page overflow.
    try {
        size_t bytes = 0;
        for (auto& write : result.edits) {
            canonical(level, write.scope, write.nodes);
            bytes += json(write.nodes).size();
            require(bytes <= MaxChangeBytes, "Combined edit exceeds limit");
        }
    } catch (const std::runtime_error& e) {
        return {{}, {}, e.what()};
    }
    return result;
}

void Workspace::resolve(const std::string& attempt, Resolution choice, std::vector<Write> manual) {
    Tx tx(db->conn, WriteLock);
    const auto index = reviewIndex(db->conn, attempt);
    require(index.info.pages && !index.info.incomplete, "No complete conflict to resolve");
    Query q(db->conn, "SELECT receipt FROM changes WHERE attempt=? AND archived=0");
    q.bind(1, attempt);
    require(q.executeStep(), "Conflict already archived");
    auto receipt = Json::parse(q.getColumn(0).getString()).get<Receipt>();
    q.reset();
    require(receipt.status == Status::Blocked || (receipt.published() && frozen(attempt).light),
            "Invalid conflict state");
    require(choice == Resolution::Manual ? manual.size() == index.info.pages
                                         : manual.empty() && (choice == Resolution::KeepLocal ||
                                                              choice == Resolution::TakeIncoming ||
                                                              choice == Resolution::Merge),
            "Review the complete change");
    if (choice == Resolution::Merge) {
        auto plan = ReviewMerge(db->level, conflicts(attempt));
        require(plan.ready(), plan.reason.c_str());
        manual = std::move(plan.edits);
    }
    std::set<Scope> group;
    for (const auto& version : receipt.versions)
        require(group.insert(version.scope).second, "Duplicate conflict page");
    require(group.size() == index.info.pages, "Incomplete conflict group");
    db->checkpoint(group, true);
    // Write each final working copy just once. Undo restores the reviewed
    // incoming page on the new base, including both ends of a move.
    std::optional<Store::History> history;
    if (choice != Resolution::TakeIncoming)
        history.emplace(db->conn);
    std::map<Scope, Page> replacements;
    for (auto& w : manual)
        require(replacements.emplace(w.scope, std::move(w.nodes)).second,
                "Duplicate resolution scope");
    std::set<std::string> ids;
    size_t i = 0;
    readReview(db->conn, db->level, attempt, index, {}, [&](Conflict row) {
        const auto s = row.base.version.scope;
        require(group.erase(s) == 1 && receipt.versions.at(i++) == row.incoming.version,
                "Unexpected comparison page");
        auto local = db->get(s);
        require(local.base.version == row.base.version && db->reserved(s), "Stale conflict");
        if (choice != Resolution::KeepLocal) {
            require(local.working == row.working, "There are newer local edits");
            if (choice == Resolution::TakeIncoming)
                local.working = row.incoming.nodes;
            else {
                require(replacements.contains(s), "Incomplete resolution");
                local.working = std::move(replacements.at(s));
                canonical(db->level, s, local.working);
            }
        }
        if (history) {
            for (const auto& n : local.working)
                require(ids.insert(n.id).second, "Duplicate owner");
            history->add(s, row.incoming.nodes, local.working);
        }
        local.base = std::move(row.incoming);
        local.snapshot = receipt.revision;
        const auto newer = incoming(s);
        db->update(local, !newer || newer->snapshot <= receipt.revision);
    });
    require(group.empty(), "Incomplete resolution");
    if (history)
        history->finish();
    run(db->conn, "UPDATE changes SET archived=1 WHERE attempt=?", attempt);
    run(db->conn, "DELETE FROM frozen WHERE attempt=?", attempt);
    tx.commit();
}
std::string Workspace::credential() const {
    return db->conn.execAndGet("SELECT secret FROM access").getString();
}

#include "subscriptions.inl"
} // namespace tour::authoring
