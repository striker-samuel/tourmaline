// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Included once by world_repository.cpp inside tour::authoring.
namespace {
void canonicalInterest(Interest& interest) {
    require(guid(interest.workspace) && interest.hints.size() <= 256 &&
                interest.extra.size() <= 512 &&
                (!interest.hints.empty() || !interest.extra.empty()),
            "Invalid page interest");
    for (const auto& item : interest.extra)
        require(guid(item), "Invalid extra asset GUID");
    const auto normalize = [](auto& v) {
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
    };
    normalize(interest.hints);
    normalize(interest.extra);
}
AssetState asset(SQLite::Database& conn, const std::string& id) {
    Query q(conn, "SELECT state FROM registry WHERE guid=?");
    q.bind(1, id);
    if (!q.executeStep())
        return {id, {}, Availability::Missing};
    return Json::parse(q.getColumn(0).getString()).get<AssetState>();
}
} // namespace

void Ledger::observe(const std::vector<AssetState>& settled) {
    auto& conn = db->conn;
    Tx tx(conn, WriteLock);
    for (const auto& state : settled) {
        require(guid(state.guid) && state.version.size() <= 256 &&
                    (state.availability == Availability::Missing ||
                     state.availability == Availability::Retired ||
                     (state.availability == Availability::Available && !state.version.empty())),
                "Invalid settled asset");
        auto old = asset(conn, state.guid);
        if (state == old)
            continue;
        auto raw = json(state);
        run(conn,
            "INSERT INTO registry VALUES(?,?) ON CONFLICT(guid) DO UPDATE SET state=excluded.state",
            state.guid,
            raw);
        run(conn,
            "INSERT INTO events(guid,state,previous) VALUES(?,?,?)",
            state.guid,
            raw,
            old.version);
    }
    conn.exec("DELETE FROM events WHERE seq<=(SELECT max(seq) FROM events)-2048");
    tx.commit();
}

std::string RegistryProjectGuid(const std::string& root) {
    namespace fs = std::filesystem;
    const auto project = fs::u8path(root);
    std::ifstream marker(project / "project.tourproj");
    std::string row;
    while (std::getline(marker, row)) {
        if (!row.empty() && row.back() == '\r')
            row.pop_back();
        if (row.starts_with("guid=")) {
            auto id = row.substr(5);
            require(guid(id), "Invalid project GUID");
            return id;
        }
    }
    throw std::runtime_error("Missing project registry GUID");
}

namespace {
std::filesystem::path registryDirectory(const std::string& root, const std::string& projectId) {
    require(RegistryProjectGuid(root) == projectId, "Wrong project registry");
    const auto project = std::filesystem::u8path(root);
    return project / ".tourmaline";
}

std::string artifactRow(Query& q, int first) {
    return json(Json::array({q.getColumn(first).getString(),
                             q.getColumn(first + 1).getString(),
                             q.getColumn(first + 2).getString()}));
}
RegistryAsset registryRow(Query& q, const std::string& artifacts) {
    auto path = q.getColumn(1).getString(), kind = q.getColumn(2).getString();
    auto size = q.getColumn(3).getInt64(), mtime = q.getColumn(4).getInt64();
    auto token = hash(json(Json::array({path, kind, size, mtime, artifacts})));
    return {{q.getColumn(0).getString(),
             std::move(token),
             q.getColumn(5).getInt() ? Availability::Available : Availability::Retired},
            std::move(path),
            std::move(kind),
            size,
            mtime};
}
} // namespace

SceneCatalog ReadSceneCatalog(const std::string& root, const std::string& project) {
    const auto dir = registryDirectory(root, project);
    SQLite::Database index(dir / "assets.db", SQLite::OPEN_READONLY, 300);
    // Materialize the single SELECT before any potentially slow IPC. Never
    // pin a project registry read transaction while waiting for the ledger.
    Query q(index,
            "SELECT c.guid,c.id FROM content_ids c JOIN assets a ON c.guid=a.guid "
            "WHERE c.active=1 AND c.kind='scene' AND a.kind='scene'");
    SceneCatalog catalog;
    std::set<int64_t> ids;
    while (q.executeStep()) {
        auto key = q.getColumn(0).getString();
        auto id = q.getColumn(1).getInt64();
        require(guid(key) && q.getColumn(1).isInteger() && id > 0 && ids.insert(id).second &&
                    catalog.emplace(key, uint64_t(id)).second,
                "Invalid project Scene catalog");
    }
    return catalog;
}

std::vector<RegistryAsset> ReadRegistryAssets(const std::string& root,
                                              const std::string& project,
                                              const std::vector<std::string>& ids) {
    require(ids.size() <= 256, "Narrow the registry query");
    for (auto& id : ids)
        require(guid(id), "Invalid asset GUID");
    const auto dir = registryDirectory(root, project);
    SQLite::Database index(dir / "assets.db", SQLite::OPEN_READONLY, 300);
    Tx snapshot(index);
    Query lookup(index,
                 "SELECT a.guid,a.path,a.kind,a.size,a.mtime,coalesce(c.active,1) "
                 "FROM assets a LEFT JOIN content_ids c ON a.guid=c.guid WHERE a.guid=?1 "
                 "UNION ALL SELECT c.guid,c.path,c.kind,0,0,0 FROM content_ids c "
                 "WHERE c.guid=?1 AND c.active=0 AND NOT EXISTS(SELECT 1 FROM assets a WHERE "
                 "a.guid=c.guid)");
    std::unique_ptr<SQLite::Database> cache;
    std::unique_ptr<Tx> cacheSnapshot;
    std::unique_ptr<Query> artifacts;
    if (std::filesystem::is_regular_file(dir / "cache.db")) {
        cache = std::make_unique<SQLite::Database>(dir / "cache.db", SQLite::OPEN_READONLY, 300);
        cacheSnapshot = std::make_unique<Tx>(*cache);
        artifacts = std::make_unique<Query>(
            *cache, "SELECT klass,uri,hash FROM artifacts WHERE uuid=? ORDER BY klass,uri");
    }
    std::vector<RegistryAsset> result;
    result.reserve(ids.size());
    for (const auto& id : ids) {
        lookup.bind(1, id);
        if (lookup.executeStep()) {
            std::string chain;
            if (artifacts) {
                artifacts->bind(1, id);
                while (artifacts->executeStep())
                    chain += artifactRow(*artifacts, 0);
                artifacts->reset();
            }
            result.push_back(registryRow(lookup, chain));
        } else
            result.push_back({{id, {}, Availability::Missing}, {}, {}, 0, 0});
        lookup.reset();
    }
    if (cacheSnapshot)
        cacheSnapshot->commit();
    snapshot.commit();
    return result;
}

void Ledger::reconcile(const std::string& root) {
    namespace fs = std::filesystem;
    const auto dir = registryDirectory(root, identity().project);
    auto& view = db->registry;
    const bool withCache = fs::is_regular_file(dir / "cache.db");
    if (view.root != root || !view.index || bool(view.cache) != withCache) {
        view = {};
        view.index =
            std::make_unique<SQLite::Database>(dir / "assets.db", SQLite::OPEN_READONLY, 300);
        if (withCache)
            view.cache =
                std::make_unique<SQLite::Database>(dir / "cache.db", SQLite::OPEN_READONLY, 300);
        view.root = root;
    }
    auto& index = *view.index;
    // data_version only compares across reads on the same connection. Sample
    // before collecting rows so a concurrent commit causes another pass.
    const auto indexVersion = index.execAndGet("PRAGMA data_version").getInt64();
    const auto cacheVersion =
        view.cache ? view.cache->execAndGet("PRAGMA data_version").getInt64() : 0;
    if (indexVersion == view.indexVersion && cacheVersion == view.cacheVersion)
        return;
    Tx snapshot(index);
    // Only committed identity rows and artifact hashes enter this feed.
    // A speculative write to a source file cannot change the event cursor.
    std::map<std::string, std::string> artifacts;
    if (view.cache) {
        Query data(
            *view.cache,
            "SELECT uuid,klass,uri,hash FROM artifacts WHERE uuid<>'' ORDER BY uuid,klass,uri");
        while (data.executeStep()) {
            auto& chain = artifacts[data.getColumn(0).getString()];
            chain += artifactRow(data, 1);
        }
    }
    std::set<std::string> present;
    std::vector<AssetState> states;
    Query q(index,
            "SELECT a.guid,a.path,a.kind,a.size,a.mtime,coalesce(c.active,1) "
            "FROM assets a LEFT JOIN content_ids c ON a.guid=c.guid "
            "UNION ALL SELECT c.guid,c.path,c.kind,0,0,0 FROM content_ids c "
            "WHERE c.active=0 AND NOT EXISTS(SELECT 1 FROM assets a WHERE a.guid=c.guid)");
    while (q.executeStep()) {
        auto id = q.getColumn(0).getString();
        if (!guid(id))
            continue;
        present.insert(id);
        states.push_back(registryRow(q, artifacts[id]).state);
    }
    snapshot.commit();
    Query old(db->conn, "SELECT guid FROM registry");
    while (old.executeStep()) {
        auto id = old.getColumn(0).getString();
        if (!present.contains(id))
            states.push_back({id, {}, Availability::Missing});
    }
    observe(states);
    view.indexVersion = indexVersion;
    view.cacheVersion = cacheVersion;
}

Batch Ledger::watch(Interest interest, const std::string& cursor) const {
    canonicalInterest(interest);
    auto& conn = db->conn;
    Tx tx(conn);
    const auto epoch = conn.execAndGet("SELECT epoch FROM feed").getString();
    const auto key = hash(json(Json::array({identity(), interest, epoch}))) + ".";
    const auto low = conn.execAndGet("SELECT coalesce(min(seq),1) FROM events").getInt64();
    const auto high = conn.execAndGet("SELECT coalesce(max(seq),0) FROM events").getInt64();
    int64_t after = 0;
    Batch out;
    out.baseline = cursor.empty();
    if (!out.baseline) {
        auto start = cursor.data() + std::min(cursor.size(), key.size()),
             end = cursor.data() + cursor.size();
        auto [p, ec] = std::from_chars(start, end, after);
        if (!cursor.starts_with(key) || ec != std::errc{} || p != end || after < low - 1 ||
            after > high)
            return {{}, false, true, {}};
    }
    std::map<std::string, std::vector<Hint>> interested;
    for (const auto& id : interest.extra)
        interested[id];
    size_t refs = 0;
    for (const auto& h : interest.hints) {
        db->check(h.snapshot);
        const auto v = db->at(h.scope, h.snapshot);
        if (v.digest.empty())
            continue;
        Query index(conn, "SELECT refs FROM dependency_index WHERE digest=?");
        index.bind(1, v.digest);
        require(index.executeStep(), "No direct asset index for page version");
        int left = index.getColumn(0).getInt();
        Query deps(conn, "SELECT guid FROM dependencies WHERE digest=?");
        deps.bind(1, v.digest);
        while (deps.executeStep()) {
            require(++refs <= 8192, "Narrow the interest set");
            interested[deps.getColumn(0).getString()].push_back(h);
            --left;
        }
        require(left == 0, "Incomplete dependency index");
    }
    require(interested.size() <= 4096, "Too many assets in one subscription");
    if (out.baseline) {
        for (const auto& [id, hints] : interested)
            out.events.push_back({asset(conn, id), {}, hints});
        after = high;
    } else {
        Query events(conn, "SELECT seq,guid,state,previous FROM events WHERE seq>? ORDER BY seq");
        events.bind(1, after);
        while (events.executeStep()) {
            after = events.getColumn(0).getInt64();
            auto it = interested.find(events.getColumn(1).getString());
            if (it == interested.end())
                continue;
            out.events.push_back({Json::parse(events.getColumn(2).getString()).get<AssetState>(),
                                  events.getColumn(3).getString(),
                                  it->second});
            if (out.events.size() == 128)
                break;
        }
    }
    out.cursor = key + std::to_string(after);
    return out;
}

Batch Workspace::poll(const Repository& source, Interest interest, Policy policy) {
    require(source.identity() == db->level && interest.workspace == db->workspace,
            "Wrong interest owner");
    canonicalInterest(interest);
    auto& conn = db->conn;
    const auto desired = json(interest), name = hash(desired);
    auto continuation = [&] {
        Query q(conn, "SELECT cursor FROM streams WHERE name=?");
        q.bind(1, name);
        return q.executeStep() ? q.getColumn(0).getString() : std::string{};
    };
    auto cursor = continuation();
    auto batch = source.watch(interest, cursor);
    if (batch.reset) {
        batch = source.watch(interest, {});
        require(batch.baseline && !batch.reset, "Incomplete subscription baseline");
        batch.reset = true;
    }
    // A quiet stream must not take the writer lock, sync the journal or
    // wake another local reader via SQLite's data_version.
    if (!batch.baseline && batch.events.empty() && batch.cursor == cursor)
        return batch;
    // Never hold the workspace writer over a blocking remote operation.
    Tx tx(conn, WriteLock);
    require(continuation() == cursor, "Another reader advanced this subscription");
    for (const auto& event : batch.events) {
        auto raw = json(event.state);
        Query prior(conn, "SELECT state FROM observed WHERE name=? AND guid=?");
        bindAll(prior, name, event.state.guid);
        const bool changed = prior.executeStep() && prior.getColumn(0).getString() != raw;
        prior.reset();
        if (changed && policy != Policy::Ignore)
            run(conn, "INSERT INTO notices(policy,event) VALUES(?,?)", int(policy), json(event));
        run(conn,
            "INSERT INTO observed VALUES(?,?,?) ON CONFLICT(name,guid) DO UPDATE SET "
            "state=excluded.state",
            name,
            event.state.guid,
            raw);
    }
    run(conn,
        "INSERT INTO streams VALUES(?,?,?) ON CONFLICT(name) DO UPDATE SET cursor=excluded.cursor",
        name,
        desired,
        batch.cursor);
    tx.commit();
    return batch;
}
std::vector<Notice> Workspace::notices() const {
    Query q(db->conn, "SELECT id,policy,event FROM notices ORDER BY id DESC LIMIT 256");
    std::vector<Notice> result;
    while (q.executeStep())
        result.push_back({q.getColumn(0).getInt64(),
                          Policy(q.getColumn(1).getInt()),
                          Json::parse(q.getColumn(2).getString()).get<Event>()});
    std::reverse(result.begin(), result.end());
    return result;
}
void Workspace::dismiss(int64_t id) {
    run(db->conn, "DELETE FROM notices WHERE id=?", id);
}
