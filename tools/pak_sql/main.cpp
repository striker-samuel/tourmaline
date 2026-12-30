// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/Asset/pak.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <memory>
#include <new>
#include <set>
#include <stdexcept>
#include <string_view>

namespace {

struct Package {
    std::string path;
    std::string provider;
    tour::PakReader reader;
};
using Packages = std::vector<Package>;

Packages OpenInputs(int count, char** paths) {
    Packages packages;
    for (int i = 0; i < count; ++i) {
        const std::string path = paths[i];
        for (const auto& other : packages) {
            if (std::filesystem::equivalent(path, other.path))
                throw std::runtime_error("duplicate input: " + path + " and " + other.path);
        }
        std::string error;
        auto reader = tour::PakReader::OpenFile(path, error);
        if (!reader)
            throw std::runtime_error(path + ": " + error);
        for (const auto& e : reader->Entries()) {
            // The runtime's first-wins index would otherwise hide a duplicate SQL key.
            if (reader->FindBySlot(e.slot) != &e)
                throw std::runtime_error(path + ": duplicate slot " + std::to_string(e.slot));
            if (e.size > INT64_MAX || e.offset > INT64_MAX)
                throw std::runtime_error(path + ": offset or size exceeds SQLite INTEGER");
        }
        packages.push_back({path, std::filesystem::path(path).filename().string(), std::move(*reader)});
    }
    return packages;
}

// These are wire kinds, including internal pages, not the smaller catalog ABI.
const char* KindName(tour::PakAssetKind kind) {
    using Kind = tour::PakAssetKind;
    switch (kind) {
    case Kind::Nil: return "Nil";
    case Kind::Scene: return "Scene";
    case Kind::Level: return "Level";
    case Kind::WorldManifest: return "WorldManifest";
    case Kind::Mesh: return "Mesh";
    case Kind::Shape: return "Shape";
    case Kind::Sdf: return "Sdf";
    case Kind::ShapePlacements: return "ShapePlacements";
    case Kind::BakedPlacement: return "BakedPlacement";
    case Kind::Material: return "Material";
    case Kind::Texture: return "Texture";
    case Kind::Shader: return "Shader";
    case Kind::SpriteSet: return "SpriteSet";
    case Kind::Skybox: return "Skybox";
    case Kind::Light: return "Light";
    case Kind::Camera: return "Camera";
    case Kind::Decal: return "Decal";
    case Kind::Gi: return "Gi";
    case Kind::Terrain: return "Terrain";
    case Kind::MapManifest: return "MapManifest";
    case Kind::MapTile: return "MapTile";
    case Kind::EnvTile: return "EnvTile";
    case Kind::Sound: return "Sound";
    case Kind::AudioGraph: return "AudioGraph";
    case Kind::Anim: return "Anim";
    case Kind::StateMachine: return "StateMachine";
    case Kind::NavMesh: return "NavMesh";
    case Kind::ParticleEffect: return "ParticleEffect";
    case Kind::Plan: return "Plan";
    case Kind::Schema: return "Schema";
    case Kind::Identity: return "Identity";
    case Kind::IndependentWorlds: return "IndependentWorlds";
    case Kind::Settings: return "Settings";
    case Kind::CandidateNotes: return "CandidateNotes";
    }
    return nullptr;
}

struct Table : sqlite3_vtab {
    const Packages* packages;
};

// Each scan (including each side of a join) has its own position. Rowid is
// the scan ordinal, independent of the sparse, package-local slot number.
struct Cursor : sqlite3_vtab_cursor {
    size_t package = 0;
    size_t entry = 0;
    sqlite3_int64 row = 1;

    const Packages& Inputs() const {
        return *static_cast<Table*>(pVtab)->packages;
    }
    void SkipEmpty() {
        while (package < Inputs().size() && entry == Inputs()[package].reader.EntryCount()) {
            ++package;
            entry = 0;
        }
    }
};

int Column(sqlite3_vtab_cursor* cursor, sqlite3_context* ctx, int col) {
    const auto& c = *static_cast<Cursor*>(cursor);
    const auto& p = c.Inputs()[c.package];
    const auto& e = p.reader.Entries()[c.entry];
    // Readers and strings outlive every statement on this connection.
    auto text = [ctx](const std::string& value) {
        sqlite3_result_text64(ctx, value.data(), value.size(), SQLITE_STATIC, SQLITE_UTF8);
    };
    switch (col) {
    case 0: sqlite3_result_int64(ctx, c.package + 1); break;
    case 1: text(p.path); break;
    case 2: sqlite3_result_int64(ctx, e.slot); break;
    case 3: sqlite3_result_text(ctx, KindName(e.kind), -1, SQLITE_STATIC); break;
    case 4: text(e.path); break;
    case 5: {
        char hash[17];
        std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(e.pathHash));
        sqlite3_result_text(ctx, hash, 16, SQLITE_TRANSIENT);
        break;
    }
    case 6: sqlite3_result_int64(ctx, e.flags); break;
    case 7: sqlite3_result_int64(ctx, static_cast<sqlite3_int64>(e.offset)); break;
    case 8: sqlite3_result_int64(ctx, static_cast<sqlite3_int64>(e.size)); break;
    case 9: sqlite3_result_int64(ctx, e.contentCrc); break;
    case 10: text(p.provider); break;
    default: return SQLITE_ERROR;
    }
    return SQLITE_OK;
}

sqlite3_module Module() {
    sqlite3_module m{};
    m.iVersion = 1;
    m.xConnect = [](sqlite3* db, void* data, int, const char* const*, sqlite3_vtab** out, char**) {
        int rc = sqlite3_declare_vtab(db,
            "CREATE TABLE x(package_id INTEGER, package TEXT, slot INTEGER, kind TEXT,"
            "path TEXT, path_hash TEXT, flags INTEGER, offset INTEGER, size INTEGER,"
            "crc32 INTEGER, provider TEXT)");
        if (rc != SQLITE_OK)
            return rc;
        *out = new (std::nothrow) Table{{}, static_cast<Packages*>(data)};
        return *out ? SQLITE_OK : SQLITE_NOMEM;
    };
    m.xBestIndex = [](sqlite3_vtab*, sqlite3_index_info*) { return SQLITE_OK; };
    m.xDisconnect = [](sqlite3_vtab* v) {
        delete static_cast<Table*>(v);
        return SQLITE_OK;
    };
    m.xOpen = [](sqlite3_vtab*, sqlite3_vtab_cursor** out) {
        *out = new (std::nothrow) Cursor{};
        return *out ? SQLITE_OK : SQLITE_NOMEM;
    };
    m.xClose = [](sqlite3_vtab_cursor* c) {
        delete static_cast<Cursor*>(c);
        return SQLITE_OK;
    };
    m.xFilter = [](sqlite3_vtab_cursor* cursor, int, const char*, int, sqlite3_value**) {
        auto& c = *static_cast<Cursor*>(cursor);
        c.package = c.entry = 0;
        c.row = 1;
        c.SkipEmpty();
        return SQLITE_OK;
    };
    m.xNext = [](sqlite3_vtab_cursor* cursor) {
        auto& c = *static_cast<Cursor*>(cursor);
        ++c.entry;
        ++c.row;
        c.SkipEmpty();
        return SQLITE_OK;
    };
    m.xEof = [](sqlite3_vtab_cursor* cursor) -> int {
        auto& c = *static_cast<Cursor*>(cursor);
        return c.package == c.Inputs().size();
    };
    m.xRowid = [](sqlite3_vtab_cursor* cursor, sqlite3_int64* out) {
        *out = static_cast<Cursor*>(cursor)->row;
        return SQLITE_OK;
    };
    m.xColumn = Column;
    return m; // Eponymous-only, no xCreate or xUpdate.
}

int Authorize(void*, int action, const char* table, const char* arg, const char*, const char*) {
    switch (action) {
    case SQLITE_SELECT:
    case SQLITE_RECURSIVE:
        return SQLITE_OK;
    case SQLITE_READ:
        return table && sqlite3_stricmp(table, "pak_entries") == 0 ? SQLITE_OK : SQLITE_DENY;
    case SQLITE_FUNCTION:
        for (auto name : {"avg", "count", "max", "min", "sum", "total", "group_concat",
                          "abs", "round", "coalesce", "ifnull", "nullif", "length", "lower",
                          "upper", "substr", "instr", "like", "glob", "hex", "typeof",
                          "row_number", "rank", "dense_rank"}) {
            if (arg && sqlite3_stricmp(arg, name) == 0)
                return SQLITE_OK;
        }
    }
    return SQLITE_DENY;
}

void Check(sqlite3* db, int rc) {
    if (rc != SQLITE_OK)
        throw std::runtime_error(db ? sqlite3_errmsg(db) : sqlite3_errstr(rc));
}

nlohmann::json Value(sqlite3_stmt* stmt, int i) {
    switch (sqlite3_column_type(stmt, i)) {
    case SQLITE_NULL: return nullptr;
    case SQLITE_INTEGER: return sqlite3_column_int64(stmt, i);
    case SQLITE_FLOAT: {
        double value = sqlite3_column_double(stmt, i);
        if (!std::isfinite(value))
            throw std::runtime_error("non-finite JSON number");
        return value;
    }
    case SQLITE_TEXT: {
        auto data = sqlite3_column_text(stmt, i);
        if (!data)
            throw std::bad_alloc();
        return std::string(reinterpret_cast<const char*>(data), sqlite3_column_bytes(stmt, i));
    }
    default: throw std::runtime_error("use hex() for BLOB output");
    }
}

void Query(Packages& packages, const char* sql) {
    sqlite3* db = nullptr;
    int rc = sqlite3_open(":memory:", &db);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(db, sqlite3_close);
    Check(db, rc);
    Check(db, sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 0, nullptr));
    static const auto module = Module();
    Check(db, sqlite3_create_module(db, "pak_entries", &module, &packages));
    // Connect before installing the authorizer: SQLite declares the virtual
    // table schema internally on first reference and needs schema access.
    Check(db, sqlite3_exec(db, "SELECT * FROM pak_entries LIMIT 0", nullptr, nullptr, nullptr));
    Check(db, sqlite3_set_authorizer(db, Authorize, nullptr));

    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> query(nullptr, sqlite3_finalize);
    // Let SQLite parse comments and quoted semicolons. Validate the entire
    // tail before stepping, even when the first query would emit many rows.
    while (*sql) {
        sqlite3_stmt* stmt = nullptr;
        const char* tail = nullptr;
        Check(db, sqlite3_prepare_v2(db, sql, -1, &stmt, &tail));
        sql = tail;
        if (!stmt)
            continue;
        if (query || !sqlite3_stmt_readonly(stmt) || sqlite3_stmt_isexplain(stmt) ||
            sqlite3_bind_parameter_count(stmt)) {
            sqlite3_finalize(stmt);
            throw std::runtime_error("expected one read-only query without parameters");
        }
        query.reset(stmt);
    }
    if (!query)
        throw std::runtime_error("missing SELECT");

    std::vector<std::string> names;
    std::set<std::string> unique;
    for (int i = 0; i < sqlite3_column_count(query.get()); ++i) {
        const char* name = sqlite3_column_name(query.get(), i);
        if (!name || !unique.emplace(name).second)
            throw std::runtime_error("use unique output column aliases");
        names.emplace_back(name);
    }
    while ((rc = sqlite3_step(query.get())) == SQLITE_ROW) {
        nlohmann::json row = nlohmann::json::object();
        for (int i = 0; i < static_cast<int>(names.size()); ++i)
            row[names[i]] = Value(query.get(), i);
        std::cout << row.dump() << '\n';
    }
    if (rc != SQLITE_DONE)
        Check(db, rc);
    if (!std::cout.flush())
        throw std::runtime_error("output write failed");
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 4 || std::string_view(argv[argc - 2]) != "--sql" ||
        std::find(argv + 1, argv + argc - 2, std::string_view("--sql")) != argv + argc - 2) {
        std::cerr << "usage: pak_sql FILE.pak [FILE.pak ...] --sql QUERY\n";
        return 64;
    }
    try {
        auto packages = OpenInputs(argc - 3, argv + 1);
        Query(packages, argv[argc - 1]);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "pak_sql: " << e.what() << '\n';
        return 1;
    }
}
