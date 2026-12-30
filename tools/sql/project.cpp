// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "query.h"
#include "world_repository.h"
#include <Engine/WorldPartition/LevelPageAddress.h>
#include <SQLiteCpp/SQLiteCpp.h>
#include <SQLiteCpp/VariadicBind.h>
#include <algorithm>
#include <charconv>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string_view>

namespace {
using namespace tour::authoring;
namespace fs = std::filesystem;
using Db = SQLite::Database;
using Statement = SQLite::Statement;

constexpr int64_t lo = INT64_MIN >> tour::kLevelPageShift;
constexpr int64_t hi = INT64_MAX >> tour::kLevelPageShift;

struct Options {
    std::string ledger, workspace, project, sql;
    std::optional<int64_t> at;
    Region region{{lo, lo}, {hi, hi}};
};

bool Parse(int argc, char** argv, Options& out) {
    bool bounded = false;
    for (int i = 1; i < argc;) {
        if (i + 1 == argc)
            return false;
        std::string_view flag(argv[i++]);
        std::string_view value(argv[i]);
        if (value.empty())
            return false;
        if (flag == "--ledger" && out.ledger.empty())
            out.ledger = value;
        else if (flag == "--workspace" && out.workspace.empty())
            out.workspace = value;
        else if (flag == "--project" && out.project.empty())
            out.project = value;
        else if (flag == "--sql" && out.sql.empty())
            out.sql = value;
        else if (flag == "--at" && !out.at) {
            int64_t revision{};
            auto end = value.data() + value.size();
            auto [ptr, ec] = std::from_chars(value.data(), end, revision);
            if (ec != std::errc{} || ptr != end || revision < 0)
                return false;
            out.at = revision;
        } else if (flag == "--region" && !bounded && i + 3 < argc) {
            auto& [min, max] = out.region;
            for (auto dest : {&min.x, &min.z, &max.x, &max.z}) {
                std::string_view part(argv[i++]);
                auto end = part.data() + part.size();
                auto [ptr, ec] = std::from_chars(part.data(), end, *dest);
                if (ec != std::errc{} || ptr != end || *dest < lo || *dest > hi)
                    return false;
            }
            if (min.x > max.x || min.z > max.z)
                return false;
            bounded = true;
            continue;
        } else
            return false;
        ++i;
    }
    return (!bounded || !out.workspace.empty() || !out.ledger.empty()) &&
           !out.sql.empty() && (!out.at || !out.ledger.empty()) &&
           (!out.project.empty() || !out.workspace.empty() || !out.ledger.empty());
}

template<class... Args> void Insert(Statement& stmt, const Args&... args) {
    SQLite::bind(stmt, args...);
    stmt.exec();
    stmt.reset();
}

// Only this projection reaches the SQL evaluator. Never ATTACH a user's
// ledger or workspace: those databases also contain private credentials,
// shelves, receipts and pending edits.
struct Pages {
    Statement page, node;
    explicit Pages(Db& db)
        : page(db, "INSERT INTO pages VALUES(?,?,?,?,?,?,?,?,?)"),
          node(db, "INSERT INTO nodes VALUES(?,?,?,?,?,?,?,?,?,?)") {}

    void add(const char* source, int64_t snapshot, const Version& base,
             const Page& nodes, bool dirty) {
        const auto [x, z] = base.scope;
        Insert(page, source, x, z, snapshot, base.generation, base.changedAt,
               base.digest, int(dirty), int64_t(nodes.size()));
        for (const auto& n : nodes)
            Insert(node, source, x, z, n.id, n.parent, n.asset, n.name,
                   n.position[0], n.position[1], n.position[2]);
    }
};

void Published(Pages& rows, const Repository& repo, int64_t at, Region region) {
    // Pin one revision even if the publisher advances during the scan.
    // The repository validates coordinates and limits the scan to 65536 rows.
    auto versions = repo.scan(region.min, region.max, at);
    for (size_t start = 0; start < versions.size(); start += 1024) {
        std::vector<Scope> scopes;
        for (size_t i = start; i < std::min(start + 1024, versions.size()); ++i)
            scopes.push_back(versions[i].scope);
        auto plan = repo.manifest(scopes, at);
        for (size_t i = 0; i < plan.ranges.size(); ++i)
            for (const auto& r : repo.readRange(plan, i))
                rows.add("ledger", at, r.version, r.nodes, false);
    }
}

void Working(Pages& rows, const Workspace& ws, Region region) {
    // Never combine pages observed on opposite sides of a concurrent edit.
    auto before = ws.externalRevision();
    for (auto scope : ws.pages()) {
        if (scope.x < region.min.x || scope.z < region.min.z ||
            scope.x > region.max.x || scope.z > region.max.z)
            continue;
        auto local = ws.read(scope);
        if (!local)
            throw std::runtime_error("Workspace changed during inspection");
        rows.add("workspace", local->snapshot, local->base.version, local->working, local->dirty());
    }
    if (before != ws.externalRevision())
        throw std::runtime_error("Workspace changed during inspection");
}

// Copy only the committed, named fields. Keep source IDs and retired
// content IDs separate: neither table is a complete inventory on its own.
void Copy(Db& from, Db& to, const char* select, const char* insert) {
    Statement read(from, select), write(to, insert);
    while (read.executeStep()) {
        for (int i = 0; i < read.getColumnCount(); ++i) {
            auto field = read.getColumn(i);
            if (field.isInteger())
                write.bind(i + 1, field.getInt64());
            else if (field.isText())
                write.bind(i + 1, field.getString());
            else
                throw std::runtime_error("Unexpected registry column type");
        }
        write.exec();
        write.reset();
    }
}

void Registry(Db& db, const std::string& root) {
    const auto dir = fs::u8path(root) / ".tourmaline";
    Db index(dir / "assets.db", SQLite::OPEN_READONLY, 300);
    SQLite::Transaction snapshot(index);
    Copy(index, db, "SELECT guid,path,kind,size,mtime FROM assets",
         "INSERT INTO assets VALUES(?,?,?,?,?)");
    Copy(index, db, "SELECT guid,id,symbol,kind,path,active FROM content_ids",
         "INSERT INTO content_ids VALUES(?,?,?,?,?,?)");
    snapshot.commit();
    if (fs::is_regular_file(dir / "cache.db")) {
        Db cache(dir / "cache.db", SQLite::OPEN_READONLY, 300);
        Copy(cache, db, "SELECT uuid,klass,uri,hash,pak,offset,size,created FROM artifacts",
             "INSERT INTO artifacts VALUES(?,?,?,?,?,?,?,?)");
    }
}

void Populate(Db& db, const Options& opt) {
    SQLite::Transaction tx(db);
    db.exec(R"sql(
CREATE TABLE sources(source TEXT PRIMARY KEY,project TEXT,level TEXT,world TEXT,workspace TEXT,revision INTEGER);
CREATE TABLE pages(source TEXT,x INTEGER,z INTEGER,snapshot INTEGER,generation INTEGER,
    changed_at INTEGER,base_digest TEXT,dirty INTEGER,node_count INTEGER,PRIMARY KEY(source,x,z));
CREATE TABLE nodes(source TEXT,x INTEGER,z INTEGER,id TEXT,parent TEXT,asset TEXT,name TEXT,
    pos_x REAL,pos_y REAL,pos_z REAL,PRIMARY KEY(source,x,z,id));
CREATE TABLE assets(guid TEXT PRIMARY KEY,path TEXT,kind TEXT,size INTEGER,mtime INTEGER);
CREATE TABLE content_ids(guid TEXT PRIMARY KEY,id INTEGER,symbol TEXT,kind TEXT,path TEXT,active INTEGER);
CREATE TABLE artifacts(uuid TEXT,klass TEXT,uri TEXT,hash TEXT,pak TEXT,offset INTEGER,
    size INTEGER,created INTEGER,PRIMARY KEY(klass,uri));
CREATE INDEX artifact_source ON artifacts(uuid);
)sql");
    Pages rows(db);
    std::optional<Level> level;
    if (!opt.ledger.empty()) {
        level = InspectLedger(opt.ledger);
        Ledger repo(opt.ledger, *level, Ledger::Access::Inspect);
        auto at = opt.at.value_or(repo.head());
        Statement info(db, "INSERT INTO sources VALUES('ledger',?,?,?,NULL,?)");
        Insert(info, level->project, level->level, std::to_string(level->world), at);
        Published(rows, repo, at, opt.region);
    }
    if (!opt.workspace.empty()) {
        auto ws = InspectWorkspace(opt.workspace);
        if (level && *level != ws.level)
            throw std::runtime_error("Workspace and ledger belong to different Levels");
        level = ws.level;
        Statement info(db, "INSERT INTO sources VALUES('workspace',?,?,?,?,NULL)");
        Insert(info, level->project, level->level, std::to_string(level->world), ws.id);
        Workspace workspace(opt.workspace, *level, ws.id, Workspace::Access::Inspect);
        Working(rows, workspace, opt.region);
    }
    if (!opt.project.empty()) {
        auto project = RegistryProjectGuid(opt.project);
        if (level && project != level->project)
            throw std::runtime_error("Project registry belongs to a different project");
        Statement info(db, "INSERT INTO sources(source,project) VALUES('project',?)");
        Insert(info, project);
        Registry(db, opt.project);
    }
    tx.commit();
}
} // namespace

int main(int argc, char** argv) {
    Options options;
    if (!Parse(argc, argv, options)) {
        std::cerr << "usage: project_sql [--ledger FILE [--at REV]] [--workspace FILE] "
                     "[--project ROOT] [--region X0 Z0 X1 Z1] --sql QUERY\n";
        return 64;
    }
    try {
        Db db(":memory:", SQLite::OPEN_READWRITE | SQLite::OPEN_CREATE);
        Populate(db, options);
        inspection::Query(db.getHandle(), options.sql.c_str());
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "project_sql: " << e.what() << '\n';
        return 1;
    }
}
