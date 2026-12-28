// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Local JSON Lines adapter. A workspace can be opened with no ledger path.
// Only an explicit submit ever advances published history.
#include "codec.h"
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
    std::unique_ptr<Ledger> repository;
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
        if (op == "undo")
            return ws->undo();
        if (op == "redo")
            return ws->redo();
        if (op == "commit")
            return ws->freeze(req.at("attempt"), req.at("description"), selection(req));
        if (op == "frozen")
            return ws->frozen(req.at("attempt"));
        if (op == "conflicts")
            return ws->conflicts(req.at("attempt"));
        if (op == "resolve") {
            const auto choice = req.at("choice").get<std::string>();
            need(choice == "local" || choice == "incoming" || choice == "manual",
                 "Expected local, incoming or manual");
            ws->resolve(req.at("attempt"),
                        choice == "local"      ? Resolution::KeepLocal
                        : choice == "incoming" ? Resolution::TakeIncoming
                                               : Resolution::Manual,
                        choice == "manual" ? edits(req) : std::vector<Write>{});
            return true;
        }
        need(!destination.empty(), "Supply the local ledger path for this operation");
        if (op == "create-ledger") {
            need(!repository && !fs::exists(fs::u8path(destination)), "Ledger already exists");
            repository = std::make_unique<Ledger>(destination, info.level);
            return true;
        }
        if (!repository) {
            need(fs::is_regular_file(fs::u8path(destination)), "No local ledger at this path");
            repository = std::make_unique<Ledger>(destination, info.level);
        }
        const Ledger& db = *repository;
        if (op == "head")
            return db.head();
        if (op == "scan")
            return db.scan(scope(req.at("min")), scope(req.at("max")), integer(req.at("at")));
        if (op == "history")
            return db.history(integer(req.at("after")), integer(req.at("at")));
        if (op == "fetch")
            return db.read(scope(req.at("scope")), integer(req.at("at")));
        if (op == "sync") {
            ws->sync(db, selection(req), integer(req.at("at")));
            return true;
        }
        if (op == "prepare")
            return report(db.prepare(ws->frozen(req.at("attempt"))));
        if (op == "submit")
            return report(ws->submit(*repository, req.at("attempt")));
        if (op == "lookup") {
            auto r = db.lookup(info.id, req.at("attempt"));
            return r ? report(*r) : Json{{"status", "unknown_attempt"}};
        }
        throw std::runtime_error("Unknown operation");
    }
};
} // namespace

int main(int argc, char** argv) {
    if (argc < 2 || argc > 3 || std::string_view(argv[1]) == "--help") {
        std::cerr << "WorldPages <workspace.leveldb> [ledger.db]\nRead one JSON request per line "
                     "on stdin. See docs/world_pages_cli.md.\n";
        return argc == 2 ? 0 : 64;
    }
    Client client;
    client.file = argv[1];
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
