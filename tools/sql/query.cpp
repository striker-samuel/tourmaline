// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "query.h"
#include <nlohmann/json.hpp>
#include <cmath>
#include <iostream>
#include <memory>
#include <set>
#include <stdexcept>
#include <vector>

namespace inspection {
int Authorize(void*, int action, const char* table, const char* arg, const char*, const char*) {
    switch (action) {
    case SQLITE_SELECT:
    case SQLITE_RECURSIVE:
        return SQLITE_OK;
    case SQLITE_READ:
        for (auto name : {"pak_entries", "pages", "nodes", "assets", "content_ids", "artifacts",
                          "sources"}) {
            if (table && sqlite3_stricmp(table, name) == 0)
                return SQLITE_OK;
        }
        return SQLITE_DENY;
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

void Query(sqlite3* db, const char* sql) {
    int rc;
    Check(db, sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION, 0, nullptr));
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

} // namespace inspection
