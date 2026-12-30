// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/Asset/scene_database.h>

#include <filesystem>
#include <memory>
#include <sqlite3.h>

namespace tour {
namespace {
// Keep the verb index derived from the editable record. No duplicate list of
// supported commands, and no parsing of quoted values or trailing comments.
constexpr char schema[] = R"sql(
    PRAGMA application_id = 0x5453434e;
    PRAGMA user_version = 1;
    CREATE TABLE records(
        position INTEGER PRIMARY KEY,
        line TEXT NOT NULL CHECK(instr(line, char(10)) = 0),
        ending TEXT NOT NULL DEFAULT (char(10)) CHECK(ending IN ('', char(10))),
        body TEXT GENERATED ALWAYS AS
            (ltrim(replace(line, char(9), ' '), ' ' || char(13))) VIRTUAL,
        verb TEXT GENERATED ALWAYS AS
            (CASE WHEN body <> '' AND substr(body,1,2) <> '//'
             THEN rtrim(substr(body,1,instr(body || ' ', ' ')-1), ';' || char(13)) END) VIRTUAL
    ) STRICT;
    CREATE INDEX by_verb ON records(verb);
)sql";

using Database = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;
using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

bool Fail(sqlite3* db, std::string& error) {
    error = std::string("scene database: ") + sqlite3_errmsg(db);
    return false;
}

Statement Prepare(sqlite3* db, const char* sql) {
    sqlite3_stmt* stmt = nullptr;
    sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
    return Statement(stmt, sqlite3_finalize);
}

// Validate inside the transaction. Closing the connection rolls back on any
// failure, including a busy COMMIT or a failed insert after DELETE.
bool Open(const std::string& path, bool write, Database& db, std::string& error) {
    sqlite3* raw = nullptr;
    const int flags = write ? SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE : SQLITE_OPEN_READONLY;
    const int rc = sqlite3_open_v2(path.c_str(), &raw, flags, nullptr);
    db.reset(raw);
    if (rc != SQLITE_OK ||
        sqlite3_exec(raw, "PRAGMA trusted_schema=OFF", nullptr, nullptr, nullptr) != SQLITE_OK ||
        sqlite3_exec(raw, write ? "BEGIN IMMEDIATE" : "BEGIN", nullptr, nullptr, nullptr) != SQLITE_OK)
        return Fail(raw, error);

    auto meta = Prepare(raw, "SELECT application_id, user_version, "
                             "(SELECT count(*) FROM sqlite_schema) "
                             "FROM pragma_application_id, pragma_user_version");
    if (!meta || sqlite3_step(meta.get()) != SQLITE_ROW)
        return Fail(raw, error);
    const int id = sqlite3_column_int(meta.get(), 0);
    const int version = sqlite3_column_int(meta.get(), 1);
    const int objects = sqlite3_column_int(meta.get(), 2);
    meta.reset();
    if (write && !id && !version && !objects)
        return sqlite3_exec(raw, schema, nullptr, nullptr, nullptr) == SQLITE_OK || Fail(raw, error);
    if (id != 0x5453434e || version != 1) {
        error = "invalid scene database or unsupported version: " + path;
        return false;
    }
    return true;
}
} // namespace

bool IsSceneDatabase(const std::string& path) {
    const auto ext = std::filesystem::path(path).extension();
    return ext == ".scene" || ext == ".SCENE";
}

bool WriteSceneDatabase(const std::string& path, std::string_view text, std::string& error) {
    if (text.find('\0') != std::string_view::npos) {
        error = "unexpected binary data in scene text";
        return false;
    }
    Database db(nullptr, sqlite3_close);
    if (!Open(path, true, db, error))
        return false;
    if (sqlite3_exec(db.get(), "DELETE FROM records", nullptr, nullptr, nullptr) != SQLITE_OK)
        return Fail(db.get(), error);
    auto stmt = Prepare(db.get(), "INSERT INTO records(line, ending) VALUES(?, ?)");
    if (!stmt)
        return Fail(db.get(), error);
    while (!text.empty()) {
        const auto end = text.find('\n');
        const auto line = text.substr(0, end);
        const bool newline = end != std::string_view::npos;
        if (sqlite3_bind_text64(stmt.get(), 1, line.data(), line.size(), SQLITE_STATIC,
                                SQLITE_UTF8) != SQLITE_OK ||
            sqlite3_bind_text(stmt.get(), 2, newline ? "\n" : "", -1, SQLITE_STATIC) != SQLITE_OK ||
            sqlite3_step(stmt.get()) != SQLITE_DONE || sqlite3_reset(stmt.get()) != SQLITE_OK)
            return Fail(db.get(), error);
        text.remove_prefix(line.size() + newline);
    }
    return sqlite3_exec(db.get(), "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK ||
           Fail(db.get(), error);
}

bool ReadSceneDatabase(const std::string& path, std::string& text, std::string& error) {
    Database db(nullptr, sqlite3_close);
    if (!Open(path, false, db, error))
        return false;
    auto stmt = Prepare(db.get(), "SELECT line, ending FROM records ORDER BY position");
    if (!stmt)
        return Fail(db.get(), error);
    std::string result;
    bool terminated = true;
    int rc;
    while ((rc = sqlite3_step(stmt.get())) == SQLITE_ROW) {
        const auto* line = sqlite3_column_text(stmt.get(), 0);
        const auto* ending = sqlite3_column_text(stmt.get(), 1);
        if (!line || !ending || !terminated) {
            error = "invalid scene record or missing line break";
            return false;
        }
        const std::string_view value(reinterpret_cast<const char*>(line),
                                     sqlite3_column_bytes(stmt.get(), 0));
        const int size = sqlite3_column_bytes(stmt.get(), 1);
        if (value.find_first_of("\n\0", 0, 2) != std::string_view::npos ||
            (size && (size != 1 || *ending != '\n'))) {
            error = "invalid scene record contents";
            return false;
        }
        result.append(value);
        terminated = size != 0;
        if (terminated)
            result += '\n';
    }
    if (rc != SQLITE_DONE)
        return Fail(db.get(), error);
    text.swap(result);
    return true;
}
} // namespace tour
