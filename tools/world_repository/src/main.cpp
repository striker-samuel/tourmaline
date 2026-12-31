// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Local JSON Lines adapter. A workspace can be opened with no ledger path.
// Only an explicit submit ever advances published history.
#include "codec.h"
#include "ledger_maintenance.h"
#include "level_snapshot.h"
#include <world_checkout.h>
#ifdef TOURMALINE_WORLD_SERVICE
#include "world_repository_ipc.h"
#endif
#include <algorithm>
#include <filesystem>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using namespace tour::authoring;
namespace fs = std::filesystem;
using Json = nlohmann::json;

void need(bool test, const char* why) {
    if (!test)
        throw std::runtime_error(why);
}
int64_t integer(const Json& value) {
    need(value.is_number_integer() &&
             (!value.is_number_unsigned() || value.get<uint64_t>() <= uint64_t(INT64_MAX)),
         "Expected signed integer");
    return value.get<int64_t>();
}
uint32_t rangeBudget(const Json& req) {
    auto budget = req.contains("rangeBytes") ? integer(req.at("rangeBytes")) : 32 << 20;
    need(budget > 0 && budget <= 32 << 20, "Invalid range budget");
    return uint32_t(budget);
}
Scope scope(const Json& value) {
    need(value.is_object() && value.size() == 2, "Expected a page key");
    return {integer(value.at("x")), integer(value.at("z"))};
}
std::vector<Scope> selection(const Json& input) {
    const auto& pages = input.at("pages");
    need(pages.is_array(), "Expected a page list");
    std::vector<Scope> out;
    for (const auto& item : pages)
        out.push_back(scope(item));
    return out;
}
std::vector<Write> edits(const Json& in) {
    const auto& changes = in.at("edits");
    need(changes.is_array(), "Expected edits array");
    std::vector<Write> out;
    for (auto& row : changes) {
        Write write{scope(row.at("scope")), {}};
        need(row.size() == 2, "Each edit requires a page and nodes or remove");
        if (row.contains("nodes")) {
            auto& nodes = row.at("nodes");
            need(nodes.is_array() && !nodes.empty(), "An empty page needs explicit remove");
            for (auto& item : nodes) {
                need(item.is_object() && item.contains("id"), "Expected a node with a stable id");
                auto record = Json(Node{});
                for (auto& [key, v] : item.items()) {
                    need(record.contains(key), "Unknown node field");
                    if (record.at(key).is_array())
                        need(v.is_array() && v.size() == record.at(key).size(),
                             "Wrong vector size");
                    record[key] = v;
                }
                write.nodes.push_back(record.get<Node>());
            }
        } else
            need(row.at("remove") == true, "Expected remove=true");
        out.push_back(std::move(write));
    }
    return out;
}
std::vector<Fence> tokens(const Json& req) {
    std::vector<Fence> out;
    const auto& list = req.at("fences");
    need(list.is_array() && !list.empty() && list.size() <= 1024, "Expected 1..1024 lease tokens");
    for (auto& row : list)
        out.push_back({scope(row.at("scope")), integer(row.at("fence"))});
    return out;
}
int ttl(const Json& req) {
    auto value = integer(req.at("ttl"));
    need(value >= 1 && value <= 3600, "Expected a duration in seconds (1..3600)");
    return int(value);
}
Interest interest(const std::string& who, const Json& req) {
    Interest out{who};
    if (req.contains("hints")) {
        need(req.at("hints").is_array(), "Expected an array of page hints");
        for (const auto& item : req.at("hints"))
            out.hints.push_back({scope(item.at("scope")), integer(item.at("snapshot"))});
    }
    if (req.contains("extra"))
        out.extra = req.at("extra").get<std::vector<std::string>>();
    return out;
}
Json report(const Receipt& r) {
    Json out = r;
    switch (r.status) {
    case Status::Published:
        out["status"] = "published";
        break;
    case Status::Blocked:
        out["status"] = "blocked";
        break;
    case Status::Ready:
        out["status"] = "ready";
        break;
    case Status::Unchanged:
        out["status"] = "unchanged";
        break;
    }
    return out;
}
struct Client {
    std::string file, destination;
    std::unique_ptr<Workspace> ws;
    std::unique_ptr<Repository> repository;
    bool remote{};
    WorkspaceInfo info;

    Json execute(const Json& req) {
        const auto op = req.at("op").get<std::string>();
        if (op == "init") {
            need(!ws && !fs::exists(fs::u8path(file)), "Workspace already exists");
            need(req.at("world").is_number_unsigned(), "Expected project-owned world ID");
            info = {{req.at("project"), req.at("level"), req.at("world")}, req.at("workspace")};
            ws = std::make_unique<Workspace>(file, info.level, info.id);
            return info;
        }
        if (!ws) {
            info = InspectWorkspace(file);
            ws = std::make_unique<Workspace>(file, info.level, info.id);
        }
        if (op == "status")
            return Json{{"identity", info}, {"pages", ws->pages()}, {"pending", ws->pending()}};
        if (op == "checkout-streams") {
            const auto page = ws->read(scope(req.at("scope")));
            const auto uid = req.at("asset").get<std::string>();
            need(page && !uid.empty() &&
                     std::any_of(page->working.begin(),
                                 page->working.end(),
                                 [&](const Node& n) { return n.asset == uid; }),
                 "Select a cached page asset");
            CheckoutCache cache(file, info);
            auto rows = cache.list(page->snapshot, uid);
            need(!rows.empty(), "No checkout for this asset at the cached revision");
            auto result = Json::array();
            for (const auto& stream : rows) {
                cache.read(page->snapshot, uid, stream, 512 * 1024 * 1024);
                result.push_back({{"name", stream.name},
                                  {"version", stream.version},
                                  {"sha256", stream.digest},
                                  {"size", stream.size}});
            }
            return result;
        }
        if (op == "read") {
            auto s = scope(req.at("scope"));
            auto page = ws->read(s);
            need(page.has_value(), "Page unavailable offline");
            Json result = *page;
            result["dirty"] = page->dirty();
            if (auto incoming = ws->incoming(s))
                result["incoming"] = *incoming;
            return result;
        }
        if (op == "edit") {
            ws->edit(edits(req));
            return true;
        }
        if (op == "set-position") {
            auto page = ws->read(scope(req.at("scope")));
            const auto& xyz = req.at("position");
            need(page.has_value() && xyz.is_array() && xyz.size() == 3,
                 "Expected cached page and XYZ");
            return ws->setPosition(*page, req.at("node"), xyz.get<std::array<double, 3>>());
        }
        if (op == "linked-pages")
            return ws->linkedPages(scope(req.at("scope")));
        if (op == "undo")
            return ws->undo();
        if (op == "redo")
            return ws->redo();
        if (op == "commit")
            return ws->freeze(req.at("attempt"),
                              req.at("description"),
                              selection(req),
                              req.contains("fences") ? tokens(req) : std::vector<Fence>{},
                              {},
                              req.value("light", false));
        if (op == "notices")
            return ws->notices();
        if (op == "dismiss") {
            ws->dismiss(integer(req.at("id")));
            return true;
        }
        if (op == "frozen")
            return ws->frozen(req.at("attempt"));
        if (op == "comparison")
            return ws->comparison(req.at("attempt"));
        if (op == "conflict")
            return ws->conflict(req.at("attempt"), scope(req.at("scope")));
        if (op == "conflicts")
            return ws->conflicts(req.at("attempt"));
        if (op == "review-merge") {
            const auto plan = ReviewMerge(info.level, ws->conflicts(req.at("attempt")));
            return Json{{"ready", plan.ready()},
                        {"node", plan.node},
                        {"reason", plan.reason},
                        {"edits", plan.edits}};
        }
        if (op == "resolve") {
            const auto choice = req.at("choice").get<std::string>();
            need(choice == "local" || choice == "incoming" || choice == "manual" ||
                     choice == "merge",
                 "Expected local, incoming, manual or merge");
            ws->resolve(req.at("attempt"),
                        choice == "local"      ? Resolution::KeepLocal
                        : choice == "incoming" ? Resolution::TakeIncoming
                        : choice == "merge"    ? Resolution::Merge
                                               : Resolution::Manual,
                        choice == "manual" ? edits(req) : std::vector<Write>{});
            return true;
        }
        need(!destination.empty(), "Supply a ledger path or service name for this operation");
#ifdef TOURMALINE_WORLD_SERVICE
        if (remote && !repository)
            repository = ipc::Connect(destination, info, ws->credential());
#endif
        if (op == "create-ledger") {
            need(!repository && !fs::exists(fs::u8path(destination)), "Ledger already exists");
            repository = std::make_unique<Ledger>(destination, info.level);
            return true;
        }
        if (!repository) {
            need(fs::is_regular_file(fs::u8path(destination)), "No local ledger at this path");
            repository = std::make_unique<Ledger>(destination, info.level);
        }
        if (op == "authorize" || op == "deauthorize" || op == "reconcile" || op == "revoke") {
            need(!remote, "Local administration requires a ledger path");
            auto& local = static_cast<Ledger&>(*repository);
            if (op == "authorize")
                local.authorize(info.id, ws->credential());
            if (op == "deauthorize")
                local.deauthorize(info.id);
            if (op == "reconcile")
                local.reconcile(req.at("projectRoot"));
            if (op == "revoke")
                local.revoke({scope(req.at("scope")), integer(req.at("fence"))}, req.at("reason"));
            return true;
        }
        const Repository& db = *repository;
        if (op == "reserve")
            return repository->reserve({info.id,
                                        req.at("attempt"),
                                        req.at("reason"),
                                        selection(req),
                                        req.at("exclusive").get<bool>(),
                                        ttl(req)});
        if (op == "leases")
            return db.leases(scope(req.at("min")), scope(req.at("max")));
        if (op == "renew")
            return repository->renew(info.id, tokens(req), ttl(req));
        if (op == "release") {
            repository->release(info.id, tokens(req));
            return true;
        }
        if (op == "shelve") {
            repository->shelve(ws->frozen(req.at("attempt")));
            return true;
        }
        if (op == "shelves")
            return db.shelves(info.id, req.value("after", ShelfLink{}));
        if (op == "share-shelf" || op == "unshare-shelf") {
            need(!req.contains("owner"), "Only the originating workspace can share a shelf");
            repository->shareShelf(
                info.id, req.at("attempt"), req.at("recipient"), op == "share-shelf");
            return true;
        }
        if (op == "apply-shelf") {
            ws->applyShelf(
                db, req.value("owner", info.id), req.at("attempt"), nullptr, rangeBudget(req));
            return true;
        }
        if (op == "conflict-brief") {
            const auto owner = req.value("owner", info.id);
            const auto attempt = req.at("attempt").get<std::string>();
            const auto key = scope(req.at("scope"));
            const auto receipt = db.shelfConflict(info.id, owner, attempt);
            const auto change = db.shelf(info.id, attempt, owner);
            const auto it = std::find_if(change.edits.begin(),
                                         change.edits.end(),
                                         [&](const Edit& e) { return e.before.scope == key; });
            need(it != change.edits.end(), "Page outside conflict group");
            const auto base = db.read(key, it->snapshot);
            const auto published = db.read(key, receipt.revision);
            need(base.version == it->before &&
                     published.version == receipt.versions.at(size_t(it - change.edits.begin())),
                 "Conflict snapshot changed");
            // The most recent edit may be unrelated to the conflict. Keep
            // all intervening goals on this page, in bounded history windows.
            const auto goal = [](const Commit& c) {
                return Json{{"workspace", c.workspace},
                            {"attempt", c.attempt},
                            {"goal", c.description},
                            {"revision", c.revision}};
            };
            const auto last = published.version.changedAt;
            const auto through =
                req.contains("through") ? integer(req.at("through")) : std::max(last, it->snapshot);
            need(through >= it->snapshot && through <= receipt.revision,
                 "Outside conflict history");
            const auto after = std::max(it->snapshot, through - 256);
            Json goals = Json::array(), author;
            for (const auto& c : db.history(after, through, key))
                goals.push_back(goal(c));
            if (last) {
                if (last > after && last <= through) {
                    need(!goals.empty() && goals.back().at("revision") == last, "Missing author");
                    author = goals.back();
                } else {
                    const auto commits = db.history(last - 1, last, key);
                    need(commits.size() == 1, "Missing page author");
                    author = goal(commits.front());
                }
            }
            Json out{{"owner", owner},
                     {"attempt", attempt},
                     {"goal", change.description},
                     {"level", change.level},
                     {"receipt", report(receipt)},
                     {"base", base},
                     {"submitted", it->desired},
                     {"published", published},
                     {"author", author},
                     {"goals", goals},
                     {"snapshot", it->snapshot}};
            if (after > it->snapshot)
                out["earlierThrough"] = after;
            return out;
        }
        if (op == "read-shelf")
            return db.shelf(info.id, req.at("attempt"), req.value("owner", info.id));
        if (op == "watch")
            return db.watch(interest(info.id, req), req.value("cursor", std::string{}));
        if (op == "poll") {
            auto name = req.value("policy", std::string("notify"));
            need(name == "notify" || name == "refresh" || name == "ignore",
                 "Unknown asset update policy");
            return ws->poll(db,
                            interest(info.id, req),
                            name == "notify"    ? Policy::Notify
                            : name == "refresh" ? Policy::Refresh
                                                : Policy::Ignore);
        }
        if (op == "head")
            return db.head();
        if (op == "export-map") {
            const auto snapshot = integer(req.at("at"));
            const auto out = ExportLevelMap(db,
                                            snapshot,
                                            req.at("projectRoot"),
                                            req.at("directory"),
                                            req.value("expectedDigest", std::string{}));
            return Json{{"at", snapshot},
                        {"world", db.identity().world},
                        {"file", out.file},
                        {"digest", out.digest},
                        {"pages", out.pages},
                        {"nodes", out.nodes},
                        {"placements", out.placements},
                        {"scenes", out.scenes}};
        }
        if (op == "index-region") {
            need(!remote, "Indexing requires local ledger access");
            return static_cast<Ledger&>(*repository)
                .indexRegion({scope(req.at("min")), scope(req.at("max"))}, integer(req.at("at")));
        }
        if (op == "compare-content")
            return db.compareContent({scope(req.at("min")), scope(req.at("max"))},
                                     integer(req.at("from")),
                                     integer(req.at("at")));
        if (op == "coverage")
            return db.coverage({scope(req.at("min")), scope(req.at("max"))}, integer(req.at("at")));
        if (op == "scan")
            return db.scan(scope(req.at("min")), scope(req.at("max")), integer(req.at("at")));
        if (op == "history") {
            std::optional<Scope> page;
            if (req.contains("scope"))
                page = scope(req.at("scope"));
            return db.history(integer(req.at("after")), integer(req.at("at")), page);
        }
        if (op == "manifest" || op == "sync") {
            auto keys = selection(req);
            auto at = integer(req.at("at"));
            auto budget = rangeBudget(req);
            if (op == "sync") {
                ws->sync(db, std::move(keys), at, budget);
                return true;
            }
            auto plan = db.manifest(keys, at);
            if (req.contains("rangeBytes"))
                return PlanPageReads(db.identity(), keys, at, std::move(plan.entries), budget);
            return plan;
        }
        if (op == "batch")
            return db.readBatch(selection(req), integer(req.at("at")));
        if (op == "fetch")
            return db.read(scope(req.at("scope")), integer(req.at("at")));
        if (op == "prepare")
            return report(db.prepare(ws->frozen(req.at("attempt"))));
        if (op == "submit") {
            const auto id = req.at("attempt").get<std::string>();
            const auto receipt = ws->submit(*repository, id);
            auto result = report(receipt);
            if (!receipt.published() && ws->frozen(id).light)
                result["shelf"] = id;
            if (receipt.published() && ws->comparison(id).pages)
                result["reviewLocalEdits"] = true;
            return result;
        }
        if (op == "lookup") {
            auto r = db.lookup(info.id, req.at("attempt"));
            return r ? report(*r) : Json{{"status", "unknown_attempt"}};
        }
        throw std::runtime_error("Unknown operation");
    }
};
} // namespace

int main(int argc, char** argv) {
    const std::string_view verb = argc > 1 ? argv[1] : "";
    if ((verb == "--verify-ledger" && argc == 3) || (verb == "--backup-ledger" && argc == 4) ||
        (verb == "--restore-ledger" && (argc == 4 || argc == 5))) {
        try {
            auto task = verb == "--verify-ledger"   ? LedgerTask::Verify
                        : verb == "--backup-ledger" ? LedgerTask::Backup
                                                    : LedgerTask::Restore;
            std::cout << MaintainLedger(
                             argv[2], argc >= 4 ? argv[3] : "", argc >= 5 ? argv[4] : "", task)
                      << '\n';
            return 0;
        } catch (const std::exception& e) {
            std::cerr << e.what() << '\n';
            return 1;
        }
    }
    bool remote = false;
#ifdef TOURMALINE_WORLD_SERVICE
    if (argc > 1 && std::string_view(argv[1]) == "--serve") {
        if (argc < 4)
            return 64;
        bool wal = false;
        const char* registry = nullptr;
        for (int i = 4; i < argc; ++i) {
            const std::string_view arg = argv[i];
            if (arg == "--wal" && !wal)
                wal = true;
            else if (arg == "--registry" && !registry && i + 1 < argc)
                registry = argv[++i];
            else
                return 64;
        }
        try {
            Ledger ledger(argv[3], InspectLedger(argv[3]));
            if (wal)
                ledger.enableWriteAheadLog();
            ipc::Serve(argv[2], ledger, registry ? registry : "");
            return 0;
        } catch (const std::exception& e) {
            std::cerr << e.what() << '\n';
            return 1;
        }
    }
    remote = argc == 4 && std::string_view(argv[2]) == "--pipe";
#endif
    if (argc < 2 || (!remote && argc > 3) || std::string_view(argv[1]).starts_with("--")) {
#ifdef TOURMALINE_WORLD_SERVICE
        std::cerr << "WorldPages --serve NAME ledger.db [--registry project-root] [--wal]\n"
                     "WorldPages <workspace.leveldb> --pipe NAME\n";
#endif
        std::cerr << "WorldPages --verify-ledger ledger.db\n"
                     "WorldPages --backup-ledger ledger.db backup.db\n"
                     "WorldPages --restore-ledger backup.db new.db [workspace.leveldb]\n"
                     "WorldPages <workspace.leveldb> [ledger.db]\nRead one JSON request per line "
                     "on stdin. See docs/world_pages_cli.md.\n";
        return argc == 2 && std::string_view(argv[1]) == "--help" ? 0 : 64;
    }
    Client client;
    client.file = argv[1];
    client.remote = remote;
    if (remote)
        client.destination = argv[3];
    if (argc == 3)
        client.destination = argv[2];
    std::string line;
    while (std::getline(std::cin, line)) {
        try {
            need(line.size() <= 32u << 20, "Request exceeds 32 MiB");
            auto input = Json::parse(line, [](int depth, Json::parse_event_t, Json&) {
                need(depth <= 16, "Invalid nesting");
                return true;
            });
            auto response = Json{{"ok", true}, {"result", client.execute(input)}};
            std::cout << response.dump(-1, ' ', true) << std::endl;
        } catch (const std::exception& e) {
            std::cout << Json{{"ok", false}, {"error", e.what()}}.dump(
                             -1, ' ', true, Json::error_handler_t::replace)
                      << std::endl;
            return 1;
        }
    }
    return std::cin.eof() ? 0 : 1;
}
