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
    Store(std::string path, Level id) : Database(std::move(path), std::move(id), "") {
        Tx tx(conn, WriteLock);
        conn.exec(R"sql(
CREATE TABLE IF NOT EXISTS clients(workspace TEXT PRIMARY KEY,secret TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS leases(fence INTEGER PRIMARY KEY AUTOINCREMENT,
 x INTEGER,z INTEGER,workspace TEXT,exclusive INTEGER,expires INTEGER,reason TEXT,UNIQUE(x,z,workspace));
CREATE INDEX IF NOT EXISTS lease_expiry ON leases(expires);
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
    : db(std::make_unique<Store>(std::move(path), std::move(id))) {}
Ledger::~Ledger() = default;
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

std::vector<Commit> Ledger::history(int64_t after, int64_t through) const {
    db->check(through);
    require(after >= 0 && after <= through, "Invalid history range");
    Query q(db->conn,
            "SELECT x,z,generation,revision,coalesce(digest,''),workspace,attempt,description "
            "FROM versions JOIN commits USING(revision) WHERE revision>? AND revision<=? ORDER BY "
            "revision,x,z");
    bindAll(q, after, through);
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
    const auto body = hash(json(change));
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
    std::map<std::string, Scope> candidate;
    std::vector<size_t> delta;
    const auto atTime = nowMs();
    for (size_t i = 0; i < change.edits.size(); ++i) {
        auto& e = change.edits[i];
        const Scope s = e.before.scope;
        require(e.snapshot >= 0 && e.snapshot <= head && at(s, e.snapshot) == e.before,
                "Invalid historical page base");
        const auto current = at(s, head);
        if (auto issue = guardLease(conn, s, change.workspace, e.fence, atTime))
            receipt.issues.push_back({current, issue});
        const auto key = content[i].empty() ? std::string{} : hash(content[i]);
        receipt.versions.push_back(current);
        if (key != current.digest) {
            // Conservative merge: even a change-back needs review.
            if (current != e.before)
                receipt.issues.push_back({current, "Page changed"});
            delta.push_back(i);
        }
        Query owner(conn, "SELECT x,z FROM owners WHERE id=?");
        for (const auto& n : e.desired) {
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
            v.digest = content[i].empty() ? std::string{} : hash(content[i]);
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
                for (const auto& n : edit.desired)
                    if (!n.asset.empty())
                        deps.insert(n.asset);
                for (const auto& id : deps)
                    run(conn, "INSERT OR IGNORE INTO dependencies VALUES(?,?)", v.digest, id);
                run(conn,
                    "INSERT OR IGNORE INTO dependency_index VALUES(?,?)",
                    v.digest,
                    int(deps.size()));
            }
            for (const auto& n : edit.desired) {
                bindAll(claim, n.id, s.x, s.z);
                claim.exec();
                claim.reset();
            }
        }
    }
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
    Store(std::string path, Level level, std::string id, Access mode)
        : Database(std::move(path), std::move(level), std::move(id), mode) {
        if (mode != Access::CreateOrOpen)
            return;
        Tx tx(conn, WriteLock);
        conn.exec(R"sql(
CREATE TABLE IF NOT EXISTS access(secret TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS streams(name TEXT PRIMARY KEY,interest TEXT NOT NULL,cursor TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS observed(name TEXT,guid TEXT,state TEXT NOT NULL,PRIMARY KEY(name,guid));
CREATE TABLE IF NOT EXISTS notices(id INTEGER PRIMARY KEY AUTOINCREMENT,policy INTEGER,event TEXT);
CREATE TABLE IF NOT EXISTS pages(x INTEGER,z INTEGER,data TEXT NOT NULL,incoming TEXT,PRIMARY KEY(x,z));
CREATE INDEX IF NOT EXISTS changed_pages ON pages(x,z)
    WHERE json_extract(data,'$.working')<>json_extract(data,'$.base.nodes');
CREATE TABLE IF NOT EXISTS actions(id INTEGER PRIMARY KEY,prior TEXT NOT NULL,updated TEXT NOT NULL,undone INTEGER NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS changes(attempt TEXT PRIMARY KEY,body TEXT NOT NULL,receipt TEXT,review TEXT,archived INTEGER NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS frozen(x INTEGER,z INTEGER,attempt TEXT NOT NULL REFERENCES changes,PRIMARY KEY(x,z));
)sql");
        if (!conn.execAndGet("SELECT count(*) FROM access").getInt())
            run(conn, "INSERT INTO access VALUES(?)", hash(credentialSeed()));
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
    void update(const Local& local) {
        auto s = local.base.version.scope;
        run(conn,
            "INSERT INTO pages(x,z,data) VALUES(?,?,?) ON CONFLICT(x,z) DO UPDATE SET "
            "data=excluded.data",
            s.x,
            s.z,
            json(local));
    }
    void replace(const Local& local) {
        auto s = local.base.version.scope;
        update(local);
        run(conn, "UPDATE pages SET incoming=NULL WHERE x=? AND z=?", s.x, s.z);
    }
    std::vector<Write> write(std::vector<Write>& items) {
        require(!items.empty() && items.size() <= MaxScopes, "Invalid edit size");
        std::set<Scope> seen;
        size_t bytes = 0;
        std::vector<Write> old;
        for (auto& item : items) {
            require(seen.insert(item.scope).second, "Duplicate edited page");
            auto local = get(item.scope);
            canonical(level, item.scope, item.nodes);
            bytes += json(item.nodes).size();
            require(bytes <= MaxChangeBytes, "Local edit exceeds limit");
            old.push_back({item.scope, std::move(local.working)});
            local.working = item.nodes;
            update(local);
        }
        return old;
    }
    void record(std::vector<Write> writes) {
        auto prior = write(writes);
        run(conn, "DELETE FROM actions WHERE undone=1");
        run(conn, "INSERT INTO actions(prior,updated) VALUES(?,?)", json(prior), json(writes));
    }
    static void match(const Local& local, const Local& reviewed) {
        require(reviewed.snapshot == local.snapshot &&
                    reviewed.base.version == local.base.version &&
                    reviewed.working == local.working,
                "Page changed since review. Refresh and retry.");
    }
    bool step(bool redo) {
        Tx tx(conn, WriteLock);
        Query q(conn,
                redo ? "SELECT id,updated FROM actions WHERE undone=1 ORDER BY id LIMIT 1"
                     : "SELECT id,prior FROM actions WHERE undone=0 ORDER BY id DESC LIMIT 1");
        if (!q.executeStep())
            return false;
        const auto pos = q.getColumn(0).getInt64();
        auto writes = Json::parse(q.getColumn(1).getString()).get<std::vector<Write>>();
        q.reset();
        write(writes);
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
            const auto writes = Json::parse(q.getColumn(1).getString()).get<std::vector<Write>>();
            auto count = std::count_if(writes.begin(), writes.end(), [&](const auto& w) {
                return scopes.contains(w.scope);
            });
            if (!count)
                continue;
            require(!rejectSplit || q.getColumn(2).getInt() || size_t(count) == writes.size(),
                    "Freeze all pages of a grouped edit together");
            remove.push_back(q.getColumn(0).getInt64());
            for (auto& w : writes)
                scopes.insert(w.scope);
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
    // Canonical arrays have stable ordering, number formatting and normalized
    // zero. The partial index stores only coordinates, even on large pages.
    Query q(db->conn,
            "SELECT x,z FROM pages WHERE "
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

std::vector<Local> Workspace::reviewGroup(Scope page) const {
    Tx tx(db->conn);
    // Only on explicit review. Follow every edit containing an affected
    // page, including later moves of the same subtree (A -> B -> C).
    Query q(db->conn,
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
    std::vector<Local> result;
    size_t bytes = 0;
    for (auto s : group) {
        auto& local = result.emplace_back(db->get(s));
        bytes += json(local).size();
        require(bytes <= MaxChangeBytes * 2, "Linked review exceeds limit");
    }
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
                         std::span<const Local> reviewed) {
    require(reviewed.empty() || reviewed.size() == scopes.size(), "Incomplete page review");
    require(guid(attempt) && !description.empty() && description.size() <= 2048 &&
                !scopes.empty() && scopes.size() <= MaxScopes,
            "Invalid changelist");
    Tx tx(db->conn, WriteLock);
    Change c{db->level, db->workspace, std::move(attempt), std::move(description), {}, {}};
    std::set<Scope> seen;
    size_t bytes = 0;
    for (auto s : scopes) {
        require(seen.insert(s).second && !db->reserved(s), "Overlapping pending change");
        auto local = db->get(s);
        if (!reviewed.empty())
            Store::match(local, reviewed[c.edits.size()]);
        bytes += json(local.working).size();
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
                           const Change* reviewed) {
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
    std::set<Scope> seen;
    const auto validate = [&](const Edit& edit, const Local& local) {
        auto s = edit.before.scope;
        require(local.base.version == edit.before, "Shelf base differs from cached page");
        require(!local.dirty() && !db->reserved(s) && !incoming(s),
                "Page has local or incoming work");
    };
    for (auto& edit : change.edits) {
        auto s = edit.before.scope;
        require(seen.insert(s).second, "Duplicate shelf page");
        if (auto local = db->find(s))
            validate(edit, *local);
        else
            missing[edit.snapshot].push_back(s);
    }
    std::map<Scope, Local> loaded;
    size_t beforeBytes = 0;
    for (auto& [at, keys] : missing) {
        StagedPages stage(repo, keys, at);
        for (size_t i = 0; i < keys.size(); ++i) {
            auto record = stage.take(i);
            require(record.version.scope == keys[i] && record.version.changedAt <= at,
                    "Unexpected shelf base");
            beforeBytes += json(record.nodes).size();
            require(beforeBytes <= MaxChangeBytes, "Shelf bases exceed undo budget");
            auto& target = loaded[keys[i]];
            target.snapshot = at;
            target.working = record.nodes;
            target.base = std::move(record);
        }
    }
    Tx tx(db->conn, WriteLock);
    bool different = false;
    std::vector<Write> edits;
    for (auto& edit : change.edits) {
        auto s = edit.before.scope;
        auto current = db->find(s);
        if (!current) {
            require(loaded.contains(s), "Refresh the shelf bases");
            current = std::move(loaded.at(s));
            db->replace(*current);
        } else if (!loaded.contains(s)) {
            beforeBytes += json(current->working).size();
            require(beforeBytes <= MaxChangeBytes, "Shelf bases exceed undo budget");
        }
        validate(edit, *current);
        different |= edit.desired != current->working;
        edits.push_back({s, std::move(edit.desired)});
    }
    require(different, "Shelf has no changes");
    db->record(std::move(edits));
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
Receipt Workspace::submit(Repository& dest, const std::string& attempt) {
    require(dest.identity() == db->level, "Foreign Level");
    auto change = frozen(attempt);
    // No local write transaction spans publication. A lost response is
    // recovered by sending the immutable body with the original ID.
    auto reply = dest.submit(change);
    require(reply.status != Status::Ready && reply.versions.size() == change.edits.size(),
            "Invalid receipt");
    std::optional<StagedPages> incomingPages;
    if (!reply.published()) {
        std::vector<Scope> pages;
        for (auto& edit : change.edits)
            pages.push_back(edit.before.scope);
        incomingPages.emplace(dest, pages, reply.revision);
    }
    Tx tx(db->conn, WriteLock);
    Query q(db->conn, "SELECT receipt FROM changes WHERE attempt=?");
    q.bind(1, attempt);
    require(q.executeStep(), "Missing attempt");
    if (!q.isColumnNull(0)) {
        require(q.getColumn(0).getString() == json(reply), "Conflicting receipt");
        return reply;
    }
    q.reset();
    std::vector<Conflict> review;
    for (size_t i = 0; i < change.edits.size(); i++) {
        auto& edit = change.edits[i];
        const auto& version = reply.versions[i];
        const auto s = edit.before.scope;
        require(version.scope == s && version.changedAt <= reply.revision, "Wrong receipt version");
        auto local = db->get(s);
        require(db->reserved(s) && local.base.version == edit.before, "Pending base was replaced");
        if (reply.published()) {
            // The immutable working copy already contains the bytes. A
            // digest match avoids a second read of every submitted page.
            auto expected =
                edit.desired.empty() ? std::string{} : hash(EncodePage(db->level, s, edit.desired));
            require(version.digest == expected, "Publication differs from frozen page");
            local.snapshot = reply.revision;
            local.base = {version, std::move(edit.desired)};
            // Preserve any successor edit made after the commit was frozen.
            auto newer = incoming(s);
            if (newer && newer->snapshot > reply.revision)
                db->update(local);
            else
                db->replace(local);
        } else {
            auto page = incomingPages->take(i);
            require(page.version == version, "Comparison differs from receipt");
            review.push_back({std::move(local.base),
                              std::move(edit.desired),
                              std::move(page),
                              std::move(local.working)});
        }
    }
    run(db->conn,
        "UPDATE changes SET receipt=?,review=?,archived=? WHERE attempt=?",
        json(reply),
        json(review),
        int(reply.published()),
        attempt);
    if (reply.published())
        run(db->conn, "DELETE FROM frozen WHERE attempt=?", attempt);
    tx.commit();
    return reply;
}
std::vector<Conflict> Workspace::conflicts(const std::string& attempt) const {
    Query q(db->conn, "SELECT review FROM changes WHERE attempt=?");
    q.bind(1, attempt);
    require(q.executeStep(), "No such local commit");
    if (q.isColumnNull(0))
        return {};
    return Json::parse(q.getColumn(0).getString()).get<std::vector<Conflict>>();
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
    auto review = conflicts(attempt);
    require(!review.empty(), "No conflict to resolve");
    Query q(db->conn, "SELECT receipt FROM changes WHERE attempt=? AND archived=0");
    q.bind(1, attempt);
    require(q.executeStep(), "Conflict already archived");
    auto receipt = Json::parse(q.getColumn(0).getString()).get<Receipt>();
    q.reset();
    require(receipt.status == Status::Blocked, "Invalid conflict state");
    require(choice == Resolution::Manual ? manual.size() == review.size()
                                         : manual.empty() && (choice == Resolution::KeepLocal ||
                                                              choice == Resolution::TakeIncoming ||
                                                              choice == Resolution::Merge),
            "Review the complete change");
    if (choice == Resolution::Merge) {
        auto plan = ReviewMerge(db->level, review);
        require(plan.ready(), plan.reason.c_str());
        manual = std::move(plan.edits);
    }
    std::set<Scope> group;
    bool changed = false;
    for (auto& row : review) {
        const auto s = row.base.version.scope;
        group.insert(s);
        auto local = db->get(s);
        require(local.base.version == row.base.version && db->reserved(s), "Stale conflict");
        if (choice == Resolution::KeepLocal)
            manual.push_back({s, std::move(local.working)});
        else
            require(local.working == row.working, "There are newer local edits");
        local.working = row.incoming.nodes;
        local.base = std::move(row.incoming);
        local.snapshot = receipt.revision;
        const auto newer = incoming(s);
        if (newer && newer->snapshot > receipt.revision)
            db->update(local);
        else
            db->replace(local);
    }
    db->checkpoint(group, true);
    // Keep the new local delta as one undoable operation on top of the
    // reviewed incoming base. Both ends of any move must stay linked.
    if (!manual.empty()) {
        auto remaining = group;
        std::set<std::string_view> ids;
        for (const auto& w : manual) {
            require(remaining.erase(w.scope) == 1, "Duplicate or foreign resolution scope");
            for (const auto& n : w.nodes)
                require(ids.insert(n.id).second, "Duplicate owner");
            changed |= w.nodes != db->get(w.scope).working;
        }
        require(remaining.empty(), "Incomplete resolution");
        if (changed)
            db->record(std::move(manual));
    }
    run(db->conn, "UPDATE changes SET archived=1 WHERE attempt=?", attempt);
    run(db->conn, "DELETE FROM frozen WHERE attempt=?", attempt);
    tx.commit();
}
std::string Workspace::credential() const {
    return db->conn.execAndGet("SELECT secret FROM access").getString();
}

#include "subscriptions.inl"
} // namespace tour::authoring
