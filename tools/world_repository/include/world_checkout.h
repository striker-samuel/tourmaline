// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Read-only consumer of the private cache populated by editor_checkout.
// Never infer a version from a timestamp or treat a cache hit as a lease.
#include <SQLiteCpp/SQLiteCpp.h>
#include <filesystem>
#include <stdexcept>
#include <utility>
#include <world_repository.h>

namespace tour::authoring {
struct CheckoutStream {
    std::string name, version, digest;
    int64_t size{};
};

class CheckoutCache {
  public:
    CheckoutCache(const std::string& workspaceFile, WorkspaceInfo info)
        : info_(std::move(info)), db_(checkedPath(workspaceFile), SQLite::OPEN_READONLY) {
        db_.exec("PRAGMA trusted_schema=OFF");
    }

    std::vector<CheckoutStream> list(int64_t revision, const std::string& uid) {
        SQLite::Statement query(
            db_,
            "SELECT c.name,c.version,c.digest,length(b.data),"
            "s.digest IS NULL OR typeof(b.data)<>'blob' FROM checkout_streams c "
            "LEFT JOIN streams s USING(project,uid,name,version,digest) "
            "LEFT JOIN blobs b USING(project,digest) "
            "WHERE c.project=? AND c.workspace=? AND c.at_revision=? AND c.uid=? "
            "ORDER BY c.name LIMIT 257");
        bind(query, revision, uid);
        std::vector<CheckoutStream> rows;
        while (query.executeStep()) {
            if (query.getColumn(4).getInt())
                throw std::runtime_error("Incomplete checkout cache");
            if (rows.size() == 256)
                throw std::runtime_error("Too many checkout streams");
            rows.push_back({query.getColumn(0).getString(),
                            query.getColumn(1).getString(),
                            query.getColumn(2).getString(),
                            query.getColumn(3).getInt64()});
        }
        return rows;
    }

    std::string read(int64_t revision,
                     const std::string& uid,
                     const CheckoutStream& stream,
                     int64_t budget) {
        SQLite::Statement query(
            db_,
            "SELECT b.data FROM checkout_streams c "
            "JOIN streams s USING(project,uid,name,version,digest) "
            "JOIN blobs b USING(project,digest) "
            "WHERE c.project=? AND c.workspace=? AND c.at_revision=? AND c.uid=? "
            "AND c.name=? AND c.version=? AND c.digest=? AND typeof(b.data)='blob' AND "
            "length(b.data)=?");
        bind(query, revision, uid);
        query.bind(5, stream.name);
        query.bind(6, stream.version);
        query.bind(7, stream.digest);
        query.bind(8, stream.size);
        if (stream.size < 0 || stream.size > budget || stream.size > 512 * 1024 * 1024 ||
            !query.executeStep())
            throw std::runtime_error("Missing or oversized checkout stream");
        std::string data;
        if (stream.size)
            data.assign(static_cast<const char*>(query.getColumn(0).getBlob()),
                        size_t(stream.size));
        if (ObjectDigest(data) != stream.digest)
            throw std::runtime_error("Checkout digest mismatch. Rejoin to repair the cache.");
        return data;
    }

  private:
    static std::string checkedPath(const std::string& file) {
        namespace fs = std::filesystem;
        const auto path = fs::absolute(fs::u8path(file + ".sqlite")).lexically_normal();
        if (!fs::is_regular_file(path) || fs::canonical(path) != path)
            throw std::runtime_error("Missing or redirected checkout cache");
        return file + ".sqlite";
    }
    void bind(SQLite::Statement& query, int64_t revision, const std::string& uid) const {
        query.bind(1, info_.level.project);
        query.bind(2, info_.id);
        query.bind(3, revision);
        query.bind(4, uid);
    }
    WorkspaceInfo info_;
    SQLite::Database db_;
};
} // namespace tour::authoring
