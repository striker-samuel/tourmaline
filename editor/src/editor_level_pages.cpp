// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Private Level workspace review. No dependency on a loaded World, scene
// commands, the map save path or project export. All I/O is off the UI thread.
#include "editor_app.h"
#include "editor_change_ui.h"
#ifdef TOURMALINE_LEVEL_PAGES
#include "editor_level_preview.h"
#include <world_checkout.h>
#include <world_repository.h>
#ifdef TOURMALINE_WORLD_SERVICE
#include "editor_asset_dcc.h"
#include <cstdlib>
#include <world_repository_ipc.h>
#endif
#include <algorithm>
#include <charconv>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <future>
#include <map>
#include <set>
#include <stdexcept>

#endif
namespace editor {
#ifdef TOURMALINE_LEVEL_PAGES
namespace {
namespace pages = tour::authoring;
namespace fs = std::filesystem;
using Op = tcp::LevelOp;
using Command = tcp::LevelCommand;
using LocalDb = pages::Workspace;
using Clock = std::chrono::steady_clock;

struct Home {
    std::string file, label;
    pages::WorkspaceInfo info;
};
struct Focus {
    std::string id, attempt, service;
    pages::Scope page{};
    std::optional<pages::Hint> watch;
    pages::Policy policy = pages::Policy::Notify;
};
struct NodeRow {
    std::string id;
    std::array<int, 5> at{-1, -1, -1, -1, -1};
    bool changed{}, diverged{};
};
struct ReviewedGroup {
    std::vector<pages::PageReview> pages;
    size_t before{}, after{}, changed{};
    std::vector<pages::Fence> fences;
};
struct ShelfReview {
    std::vector<pages::ShelfLink> entries;
    std::shared_ptr<const pages::Change> change;
    size_t index{};
    bool loaded{};
};
struct View {
    ShelfReview shelves;
    std::shared_ptr<ReviewedGroup> review;
    pages::Level observerLevel;
    std::string observerFile;
    std::string moved;
    std::vector<Home> homes;
    Focus focus;
    std::vector<pages::Scope> keys, modified;
    std::vector<std::string> pending;
    std::vector<pages::Notice> notices;
    std::vector<pages::Lease> leases;
    bool checkoutAvailable{};
    std::string inspectedAsset;
    std::vector<std::string> streamSummary;
    std::vector<pages::Issue> issues;
    std::vector<NodeRow> nodes;
    std::string name, description, message;
    bool pendingLight{}, publishedReview{};
    std::shared_ptr<const pages::Local> local;
    pages::Page frozen;
    std::optional<pages::Page> combined;
    std::string mergeBlock;
    bool mergeable{}, incomplete{}, pagedComparison{};
    std::optional<pages::Record> incoming;
    std::shared_ptr<LocalDb> observer;
    level_review::Inbox inbox;
    size_t conflicts{}, groupSize{}, skipped{};
    int64_t head{}, version{};
    bool member{}, dirty{}, canUndo{}, canRedo{};
    std::set<pages::Scope> group;
    const char* outcome = "ready";
    const pages::Page* column(size_t i) const {
        if (!local)
            return nullptr;
        switch (i) {
        case 0:
            return &local->base.nodes;
        case 1:
            return member ? &frozen : nullptr;
        case 2:
            return incoming ? &incoming->nodes : nullptr;
        case 3:
            return &local->working;
        default:
            return combined ? &*combined : nullptr;
        }
    }
    void compare() {
        std::map<std::string, NodeRow> rows;
        for (size_t col = 0; col < 5; ++col)
            if (auto* page = column(col)) {
                for (size_t i = 0; i < page->size(); ++i) {
                    auto& row = rows[(*page)[i].id];
                    row.id = (*page)[i].id;
                    row.at[col] = int(i);
                }
            }
        for (auto& [key, row] : rows) {
            const auto differs = [&](size_t a, size_t b) {
                if (!column(a) || !column(b))
                    return false;
                int left = row.at[a], right = row.at[b];
                if (left < 0 || right < 0)
                    return left != right;
                return column(a)->at(left) != column(b)->at(right);
            };
            row.changed = differs(0, 3) || differs(0, 1) || differs(0, 2);
            row.diverged = differs(0, 3) && differs(0, 2) && differs(3, 2);
            nodes.push_back(std::move(row));
        }
        std::stable_sort(nodes.begin(), nodes.end(), [](auto& a, auto& b) {
            if (a.diverged != b.diverged)
                return a.diverged;
            return a.changed > b.changed;
        });
    }
};
void require(bool ok, const char* why) {
    if (!ok)
        throw std::runtime_error(why);
}
std::vector<Home> discover(const std::string& root, const std::string& project, size_t& skipped) {
    std::vector<Home> out;
    auto base = fs::canonical(fs::u8path(root));
    auto dir = base / ".tourmaline" / "workspaces";
    if (!fs::exists(dir))
        return out;
    require(fs::canonical(dir) == dir, "Workspace directory points outside this project.");
    std::set<std::string> known;
    for (const auto& item : fs::directory_iterator(dir)) {
        const auto& file = item.path();
        if (file.extension() != ".leveldb" || item.is_symlink() || !item.is_regular_file())
            continue;
        require(out.size() + skipped < 256, "Too many Level workspaces in this project.");
        auto u8 = file.generic_u8string();
        std::string path(u8.begin(), u8.end());
        pages::WorkspaceInfo info;
        try {
            info = pages::InspectWorkspace(path);
        } catch (const std::exception&) {
            ++skipped;
            continue;
        }
        if (info.level.project != project) {
            ++skipped;
            continue;
        }
        require(known.insert(info.id).second,
                "Duplicate workspace identity. Move the extra copy outside the workspace folder.");
        auto name = file.stem().u8string();
        out.push_back({path, std::string(name.begin(), name.end()), std::move(info)});
    }
    std::sort(out.begin(), out.end(), [](auto& a, auto& b) { return a.label < b.label; });
    return out;
}
bool changeAction(Op op) {
    return op == Op::Merge || op == Op::KeepLocal || op == Op::TakeIncoming || op == Op::Shelve ||
           op == Op::Submit;
}
bool leaseAction(Op op) {
    return op == Op::Reserve || op == Op::Exclusive || op == Op::Renew || op == Op::Release;
}
bool shelfAction(Op op) {
    return op == Op::Shelves || op == Op::NextShelves || op == Op::ReviewShelf ||
           op == Op::ApplyShelf || op == Op::ShareShelf || op == Op::UnshareShelf;
}
bool writes(Op op) {
    return changeAction(op) || leaseAction(op) || op == Op::Dismiss || op == Op::Watch ||
           op == Op::Sync || op == Op::Commit || op == Op::Undo || op == Op::Redo ||
           op == Op::Position || op == Op::CommitGroup || op == Op::ApplyShelf ||
           op == Op::ShareShelf || op == Op::UnshareShelf;
}
bool sameScope(const Command& c, pages::Scope s) {
    return c.x == s.x && c.z == s.z;
}
const pages::Lease* owned(const View& view) {
    for (auto& l : view.leases)
        if (l.workspace == view.focus.id && l.scope == view.focus.page)
            return &l;
    return nullptr;
}
void disconnectService(View& view) {
    view.focus.watch.reset();
    view.focus.service.clear();
    view.leases.clear();
    view.head = 0;
}
void loadLocal(View& out, const Home& home, const Command& cmd) {
    auto& focus = out.focus;
    out.name = home.label;
    out.observerLevel = home.info.level;
    out.observerFile = home.file;
    auto& db = *out.observer;
    out.version = db.externalRevision();
    out.canUndo = db.canUndo();
    out.canRedo = db.canRedo();
    out.keys = db.pages();
    out.modified = db.changedPages();
    out.pending = db.pending();
    out.notices = db.notices();
    const auto contains = [](auto& rows, const auto& value) {
        return std::find(rows.begin(), rows.end(), value) != rows.end();
    };
    if (cmd.op == Op::Compare) {
        require(contains(out.pending, std::string(cmd.target.data())),
                "That change is no longer pending.");
        focus.attempt = cmd.target.data();
    }
    if (!contains(out.pending, focus.attempt))
        focus.attempt = out.pending.empty() ? "" : out.pending.front();
    if (cmd.op == Op::Page || cmd.op == Op::Sync) {
        focus.page = {cmd.x, cmd.z};
        require(contains(out.keys, focus.page), "The requested page is not cached.");
    }
    if (!focus.attempt.empty()) {
        auto change = db.frozen(focus.attempt);
        out.description = change.description;
        out.pendingLight = change.light;
        out.groupSize = change.edits.size();
        for (auto& edit : change.edits)
            out.group.insert(edit.before.scope);
        if (auto r = db.receipt(focus.attempt)) {
            out.issues = std::move(r->issues);
            out.publishedReview = r->published();
        }
        auto review = db.comparison(focus.attempt);
        out.conflicts = review.pages;
        out.incomplete = review.incomplete;
        out.pagedComparison = !review.incomplete && !review.wholeGroup();
        if (out.incomplete && out.outcome == std::string_view("ready"))
            out.outcome = "incomplete";
        if (cmd.op == Op::Compare || cmd.op == Op::Workspace || cmd.op == Op::Open ||
            !contains(out.keys, focus.page))
            focus.page = change.edits.at(0).before.scope;
        for (auto& edit : change.edits)
            if (edit.before.scope == focus.page) {
                out.member = true;
                out.frozen = std::move(edit.desired);
                break;
            }
        std::vector<pages::Conflict> conflicts;
        if (out.pagedComparison && out.member)
            out.incoming = db.conflict(focus.attempt, focus.page).incoming;
        if (review.pages && review.wholeGroup())
            conflicts = db.conflicts(focus.attempt);
        if (!conflicts.empty()) {
            auto plan = pages::ReviewMerge(home.info.level, conflicts);
            out.mergeable = plan.ready();
            if (out.mergeable) {
                for (auto& row : conflicts) {
                    const auto latest = db.read(row.base.version.scope);
                    if (!latest || latest->working != row.working ||
                        latest->base.version != row.base.version) {
                        out.mergeable = false;
                        out.mergeBlock = "Working copy changed after review";
                        break;
                    }
                }
                if (out.mergeable)
                    for (auto& edit : plan.edits)
                        if (edit.scope == focus.page)
                            out.combined = std::move(edit.nodes);
            } else {
                out.mergeBlock = std::move(plan.reason);
                if (!plan.node.empty())
                    out.mergeBlock += " (" + plan.node.substr(0, 8) + ")";
            }
        }
        for (auto& conflict : conflicts)
            if (conflict.incoming.version.scope == focus.page) {
                out.incoming = std::move(conflict.incoming);
                break;
            }
    }
    if (focus.attempt.empty() && !out.modified.empty() &&
        (cmd.op == Op::Open || cmd.op == Op::Workspace))
        focus.page = out.modified.front();
    if (!out.keys.empty()) {
        if (!contains(out.keys, focus.page))
            focus.page = out.keys.front();
        if (auto local = db.read(focus.page)) {
            out.dirty = local->dirty();
            out.local = std::make_shared<pages::Local>(std::move(*local));
        }
        if (!out.incoming && !(out.incomplete && out.member))
            if (auto staged = db.incoming(focus.page))
                out.incoming = std::move(staged->base);
        out.compare();
        if (cmd.op == Op::ReviewGroup) {
            require(out.local && sameScope(cmd, focus.page), "Select the requested page first.");
            out.review = std::make_shared<ReviewedGroup>();
            out.review->pages = db.reviewGroup(focus.page);
            for (const auto& row : out.review->pages) {
                out.review->before += row.beforeCount;
                out.review->after += row.afterCount;
                out.review->changed += row.changed;
            }
            out.outcome = "reviewed";
            out.message = "Review the linked pages together before committing.";
        }
    }
}
#ifdef TOURMALINE_WORLD_SERVICE
// Transfers use the same local-only client as the CLI. The installed script,
// server and secret come from the operator, never from project data or TCP.
const char* checkoutScript() {
    const auto* script = std::getenv("TOURMALINE_CHECKOUT_SCRIPT");
    return script && *script && fs::u8path(script).is_absolute() ? script : nullptr;
}
void checkoutPage(const Home& home, const Focus& f, const Command& cmd) {
    auto script = checkoutScript();
    require(script && !f.service.empty(), "Configure the checkout client and connect first.");
    std::string err;
    if (!RunDccPython(script,
                      {"editor",
                       "--workspace",
                       home.file,
                       "--id",
                       home.info.id,
                       "--service",
                       f.service,
                       "--at",
                       std::to_string(cmd.token),
                       cmd.light ? "--light-lock" : "--lock",
                       std::to_string(cmd.x),
                       std::to_string(cmd.z)},
                      err))
        throw std::runtime_error(
            "Checkout failed. Check the host, access, revision and reservations. " + err);
}
void shelfAction(View& out, const Home& home, const Command& cmd, ShelfReview before) {
    const auto& id = home.info.id;
    LocalDb db(home.file,
               home.info.level,
               id,
               cmd.op == Op::ApplyShelf ? LocalDb::Access::Update : LocalDb::Access::Inspect);
    auto client = pages::ipc::Connect(out.focus.service, home.info, db.credential());
    auto& list = out.shelves;
    if (cmd.op == Op::ReviewShelf) {
        const auto& row = before.entries.at(size_t(cmd.x));
        auto change = client->shelf(id, row.attempt, row.owner);
        require(change.workspace == row.owner && change.attempt == row.attempt &&
                    !change.edits.empty(),
                "The requested shelf is unavailable.");
        list = std::move(before);
        list.change = std::make_shared<const pages::Change>(std::move(change));
        list.index = size_t(cmd.x);
        out.outcome = "reviewed";
        out.message = "Read-only shelf. No pages have been changed.";
        return;
    }
    if (cmd.op == Op::ApplyShelf) {
        require(bool(before.change), "Review this shelf first.");
        const auto& change = *before.change;
        db.applyShelf(*client, change.workspace, change.attempt, &change);
        out.focus.page = change.edits.front().before.scope;
        out.outcome = "applied";
        out.message = "Shelf applied locally. Use Workspace to undo or commit the group.";
        return;
    }
    pages::ShelfLink after;
    if (cmd.op == Op::NextShelves) {
        require(before.entries.size() == pages::ShelfListLimit, "No further shelves.");
        after = before.entries.back();
    }
    if (cmd.op == Op::ShareShelf || cmd.op == Op::UnshareShelf) {
        require(before.change && before.change->workspace == id, "Review one of your own shelves.");
        bool grant = cmd.op == Op::ShareShelf;
        client->shareShelf(id, before.change->attempt, cmd.target.data(), grant);
        out.outcome = grant ? "shared" : "revoked";
        out.message = grant ? "The selected workspace can now read this shelf."
                            : "Access revoked. Existing local copies are unchanged.";
    } else {
        out.outcome = "listed";
        out.message = "Only your own shelves and explicit sharing grants are listed.";
    }
    list.entries = client->shelves(id, after);
    list.loaded = true;
}
void remote(View& out, const Home& home, const Command& cmd, const std::string& reason) {
    auto& f = out.focus;
    auto& id = home.info.id;
    auto client = pages::ipc::Connect(f.service, home.info, out.observer->credential());
    out.head = client->head();
    const auto page = f.page;
    if (leaseAction(cmd.op)) {
        require(out.local && sameScope(cmd, page), "Select the requested page first.");
        if (cmd.op == Op::Reserve || cmd.op == Op::Exclusive) {
            auto grant = client->reserve(
                {id, pages::NewAttempt(), reason, {page}, cmd.op == Op::Exclusive, cmd.ttl});
            out.outcome = grant.granted ? "reserved" : "blocked";
            out.message = grant.granted ? "Reservation granted."
                                        : "This page already has a conflicting reservation.";
        } else if (cmd.op == Op::Renew) {
            const auto renewed = client->renew(id, {{page, cmd.token}}, cmd.ttl);
            require(renewed.size() == 1 && renewed[0].scope == page && renewed[0].workspace == id &&
                        renewed[0].fence == cmd.token,
                    "Reservation changed. Review it before publishing.");
            const bool hold = std::string_view(cmd.target.data()) == "hold";
            out.outcome = hold ? "holding" : "renewed";
            out.message =
                hold ? "Renewing while this page stays selected." : "Reservation renewed once.";
        } else {
            client->release(id, {{page, cmd.token}});
            out.outcome = "released";
            out.message = "Reservation released.";
        }
    }
    if (cmd.op == Op::Shelve) {
        client->shelve(out.observer->frozen(f.attempt));
        out.shelves.entries = client->shelves(id);
        out.shelves.loaded = true;
        out.outcome = "shelved";
        out.message = "Shelf saved. Published history is unchanged.";
    }
    if (cmd.op == Op::Watch) {
        require(out.local && sameScope(cmd, page), "Select the requested page first.");
        f.watch = pages::Hint{page, out.local->snapshot};
        const std::string_view policy(cmd.target.data());
        f.policy = policy == "refresh"  ? pages::Policy::Refresh
                   : policy == "ignore" ? pages::Policy::Ignore
                                        : pages::Policy::Notify;
    }
    if (f.watch && cmd.op == Op::Watch) {
        LocalDb writer(home.file, home.info.level, id, LocalDb::Access::Update);
        auto updates = writer.poll(*client, {id, {*f.watch}, {}}, f.policy);
        out.message = "Watching the selected snapshot. No reservation is required.";
        if (updates.reset)
            out.message = "Restored subscription from a fresh baseline.";
        out.notices = writer.notices();
    }
    if (out.review) {
        pages::Scope low = page, high = page;
        std::set<pages::Scope> scopes;
        for (auto& row : out.review->pages) {
            auto s = row.version.scope;
            scopes.insert(s);
            low.x = std::min(low.x, s.x);
            low.z = std::min(low.z, s.z);
            high.x = std::max(high.x, s.x);
            high.z = std::max(high.z, s.z);
        }
        for (const auto& l : client->leases(low, high)) {
            if (l.scope == page)
                out.leases.push_back(l);
            if (l.workspace == id && l.exclusive && scopes.contains(l.scope))
                out.review->fences.push_back({l.scope, l.fence});
        }
    } else if (out.local)
        out.leases = client->leases(page, page);
}
#endif
View execute(const std::string& root,
             const std::string& project,
             Focus f,
             Command cmd,
             const std::string& reason,
             std::shared_ptr<const pages::Local> reviewed,
             std::shared_ptr<const ReviewedGroup> group,
             ShelfReview shelves,
             const level_review::Inbox& previous) {
    View out;
    out.homes = discover(root, project, out.skipped);
    if (out.homes.empty()) {
        require(!writes(cmd.op) && cmd.op != Op::Workspace && cmd.op != Op::Connect &&
                    cmd.op != Op::Preview,
                "Workspace unavailable.");
        return out;
    }
    if (cmd.op == Op::Workspace) {
        f = {};
        f.id = cmd.target.data();
    }
    if (f.id.empty())
        f.id = out.homes.front().info.id;
    auto it = std::find_if(
        out.homes.begin(), out.homes.end(), [&](auto& h) { return h.info.id == f.id; });
    require(it != out.homes.end(),
            "Workspace unavailable. Reopen Level pages to choose a different workspace.");
    const auto& home = *it;
    if (cmd.op == Op::Disconnect) {
        f.service.clear();
        f.watch.reset();
    }
    if (cmd.op == Op::Connect) {
        f.service = cmd.target.data();
        f.watch.reset();
    }
    if (cmd.op == Op::Unwatch)
        f.watch.reset();
    if (changeAction(cmd.op)) {
        require(!f.attempt.empty() && f.attempt == cmd.target.data(),
                "Select the pending change first.");
    }
    if (writes(cmd.op) || cmd.op == Op::Page || cmd.op == Op::Preview || cmd.op == Op::ReviewGroup)
        require(f.id == cmd.workspace.data(), "Workspace selection changed.");
    out.focus = f;
    if (shelfAction(cmd.op)) {
#ifdef TOURMALINE_WORLD_SERVICE
        require(f.id == cmd.workspace.data() && !f.service.empty(), "Shelf connection changed.");
        shelfAction(out, home, cmd, std::move(shelves));
#else
        (void)shelves;
        throw std::runtime_error("Local service unavailable in this build.");
#endif
    }
    const bool checkout = cmd.op == Op::Sync && std::string_view(cmd.target.data()) == "checkout";
    if (checkout) {
#ifdef TOURMALINE_WORLD_SERVICE
        checkoutPage(home, f, cmd);
        out.outcome = "checked_out";
        out.message = "World snapshot and assets cached. See Reservations to enable auto-renew.";
#else
        throw std::runtime_error("Local service unavailable in this build.");
#endif
    } else if (cmd.op == Op::Dismiss || cmd.op == Op::Merge || cmd.op == Op::KeepLocal ||
               cmd.op == Op::TakeIncoming || cmd.op == Op::Submit || cmd.op == Op::Sync ||
               cmd.op == Op::Commit || cmd.op == Op::Undo || cmd.op == Op::Redo ||
               cmd.op == Op::Position || cmd.op == Op::CommitGroup) {
        LocalDb writer(home.file, home.info.level, f.id, LocalDb::Access::Update);
        if (cmd.op == Op::Position) {
            require(reviewed && sameScope(cmd, f.page), "Select the requested page first.");
            out.focus.page = writer.setPosition(*reviewed, cmd.target.data(), cmd.position);
            out.moved = cmd.target.data();
            out.outcome = "positioned";
            out.message =
                out.focus.page == f.page
                    ? "Position changed in the working copy."
                    : "Subtree moved. Review linked pages in Workspace to commit both sides.";
        } else if (cmd.op == Op::CommitGroup) {
            require(group && !group->pages.empty(), "Review linked pages first.");
            std::vector<pages::Scope> scopes;
            for (const auto& row : group->pages)
                scopes.push_back(row.version.scope);
            require(group->changed, "The reviewed group has no changes.");
            auto change = writer.freeze(pages::NewAttempt(),
                                        reason,
                                        std::move(scopes),
                                        group->fences,
                                        group->pages,
                                        cmd.light);
            out.focus.attempt = change.attempt;
            out.outcome = "committed";
            out.message = "Linked pages committed locally. Review them before submitting.";
        } else if (cmd.op == Op::Commit) {
            require(reviewed && reviewed->dirty() && sameScope(cmd, f.page),
                    "Review a changed page first.");
            std::vector<pages::Fence> fences;
            if (cmd.token)
                fences.push_back({f.page, cmd.token});
            const auto checked = reviewed->review();
            auto change = writer.freeze(
                pages::NewAttempt(), reason, {f.page}, std::move(fences), {&checked, 1}, cmd.light);
            out.focus.attempt = change.attempt;
            out.outcome = "committed";
            out.message = "Local change committed. Review it before submitting.";
        } else if (cmd.op == Op::Undo || cmd.op == Op::Redo) {
            bool undo = cmd.op == Op::Undo;
            require(undo ? writer.undo() : writer.redo(), "No working change available.");
            out.outcome = undo ? "undone" : "redone";
            out.message = undo ? "Undid the last workspace edit." : "Restored a workspace edit.";
        } else if (cmd.op == Op::Sync) {
#ifdef TOURMALINE_WORLD_SERVICE
            require(!f.service.empty(), "Connect to a local service first.");
            auto db = pages::ipc::Connect(f.service, home.info, writer.credential());
            pages::Scope page{cmd.x, cmd.z};
            writer.sync(*db, {page}, cmd.token);
            out.outcome = "synced";
            out.message = writer.incoming(page)
                              ? "Snapshot staged for comparison. Local work was preserved."
                              : "Page cached at revision " + std::to_string(cmd.token) + ".";
#else
            throw std::runtime_error("Local service unavailable in this build.");
#endif
        } else if (cmd.op == Op::Dismiss) {
            writer.dismiss(cmd.token);
            out.outcome = "dismissed";
        } else if (cmd.op == Op::Submit) {
#ifdef TOURMALINE_WORLD_SERVICE
            require(!f.service.empty(), "Connect to a local service first.");
            auto db = pages::ipc::Connect(f.service, home.info, writer.credential());
            if (cmd.token)
                require(writer.receipt(f.attempt).has_value(),
                        "The receipt is no longer available.");
            auto receipt = writer.submit(*db, f.attempt);
            out.outcome = receipt.published() ? "published" : "blocked";
            if (receipt.published()) {
                out.message =
                    "Change accepted at revision " + std::to_string(receipt.revision) + ".";
                if (writer.comparison(f.attempt).pages)
                    out.message += " Review newer local edits against the merged result.";
            } else {
                out.message =
                    writer.frozen(f.attempt).light
                        ? "Both versions kept. Review the conflict or share its private shelf."
                        : "Publication blocked. Review the incoming version.";
            }
#else
            throw std::runtime_error("Local service unavailable in this build.");
#endif
        } else {
            writer.resolve(f.attempt,
                           cmd.op == Op::Merge       ? pages::Resolution::Merge
                           : cmd.op == Op::KeepLocal ? pages::Resolution::KeepLocal
                                                     : pages::Resolution::TakeIncoming);
            out.outcome = cmd.op == Op::Merge ? "merged" : "resolved";
            out.message = cmd.op == Op::Merge
                              ? "Merged locally. Review the working copy before publication."
                          : cmd.op == Op::KeepLocal
                              ? "Working copy kept on the reviewed base. Commit again to publish."
                              : "Accepted the reviewed pages in this workspace.";
        }
    }
    out.observer =
        std::make_shared<LocalDb>(home.file, home.info.level, f.id, LocalDb::Access::Inspect);
    loadLocal(out, home, cmd);
    // Only an explicit refresh reads product bytes. The local page and
    // immutable checkout revision decide the binding, never a UI path.
    std::error_code cacheError;
    out.checkoutAvailable = fs::is_regular_file(fs::u8path(home.file + ".sqlite"), cacheError);
    if (cmd.op == Op::Refresh && cmd.target[0] && out.local && out.checkoutAvailable) {
        const auto& nodes = out.local->working;
        auto it = std::find_if(
            nodes.begin(), nodes.end(), [&](auto& n) { return n.id == cmd.target.data(); });
        if (it != nodes.end() && !it->asset.empty()) {
            try {
                pages::CheckoutCache cache(home.file, home.info);
                out.inspectedAsset = it->asset;
                const auto snapshot = out.local->snapshot;
                int64_t budget = 32 * 1024 * 1024;
                bool complete = true;
                for (const auto& stream : cache.list(snapshot, it->asset)) {
                    std::string line = stream.name + "   " + std::to_string(stream.size) + " B";
                    if (stream.size > budget) {
                        line += "   exceeds preview budget";
                        complete = false;
                    } else {
                        auto data = cache.read(snapshot, it->asset, stream, budget);
                        budget -= stream.size;
                        line += "   verified";
                        if (data.size() <= 65536 && !data.empty() && data.front() == '{') {
                            auto summary = level_review::ModelSummary(data);
                            if (!summary.empty())
                                line += "\n" + summary;
                        }
                    }
                    out.streamSummary.push_back(std::move(line));
                }
                out.outcome = out.streamSummary.empty() ? "asset_missing"
                              : complete                ? "asset_verified"
                                                        : "asset_partial";
                if (out.streamSummary.empty())
                    out.message = "No checkout for this asset at the selected revision.";
            } catch (const std::exception& e) {
                out.streamSummary.clear();
                out.outcome = "asset_error";
                out.message = e.what();
            }
        }
    }
#ifdef TOURMALINE_WORLD_SERVICE
    if (!out.focus.service.empty()) {
        try {
            remote(out, home, cmd, reason);
            if (checkout) {
                const auto* lease = owned(out);
                require(lease && lease->exclusive == !cmd.light && out.local &&
                            out.local->snapshot == cmd.token,
                        "Checkout changed before review. Reconnect and check the page.");
            }
        } catch (const std::exception& e) {
            disconnectService(out);
            out.message += (out.message.empty() ? "" : " ") + std::string("Offline. ") + e.what();
            out.outcome = "offline";
        }
    } else
#endif
        require(!(cmd.op == Op::Watch || cmd.op == Op::Connect || cmd.op == Op::Shelve ||
                  leaseAction(cmd.op)),
                "Connect to a local service first.");
    out.inbox = level_review::Prepare(
        root, project, out.notices, previous, cmd.op == Op::Preview ? cmd.token : 0);
    if (cmd.op == Op::Preview) {
        auto prepared = std::find_if(out.inbox.begin(), out.inbox.end(), [&](const auto& pair) {
            return pair.second.newest == cmd.token;
        });
        require(prepared != out.inbox.end(), "A newer asset notice superseded this selection.");
        auto& row = prepared->second;
        if (row.preview && row.issue.empty()) {
            out.message = "Read-only preview updated.";
            out.outcome = "previewed";
        } else {
            out.message = row.issue;
            out.outcome = "deferred";
        }
    }
    return out;
}

void copy(auto& dst, std::string_view s) {
    std::copy_n(s.data(), std::min(dst.size() - 1, s.size()), dst.begin());
}
std::string cell(pages::Scope s) {
    return std::to_string(s.x) + ", " + std::to_string(s.z);
}
void reviewRows(const char* label, size_t count, const char* first, const char* second, auto draw) {
    const auto row = ImGui::GetTextLineHeight() + 2 * ImGui::GetStyle().CellPadding.y;
    const auto height = (1 + std::min<size_t>(6, count)) * row;
    if (!ImGui::BeginTable(label,
                           5,
                           ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                               ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable,
                           {0, height}))
        return;
    ImGui::TableSetupColumn("Page X, Z");
    ImGui::TableSetupColumn("Snapshot");
    ImGui::TableSetupColumn("Generation");
    ImGui::TableSetupColumn(first);
    ImGui::TableSetupColumn(second);
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();
    ImGuiListClipper clipper;
    clipper.Begin(int(count));
    while (clipper.Step())
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            ImGui::TableNextRow();
            draw(size_t(i));
        }
    ImGui::EndTable();
}
void reviewBase(const pages::Version& version, int64_t snapshot, bool changed) {
    ImGui::TableNextColumn();
    ImGui::Text("  %s%s", cell(version.scope).c_str(), changed ? "  *" : "");
    ui::PendingBar(changed);
    ImGui::TableNextColumn();
    ImGui::Text("%lld", (long long)snapshot);
    ImGui::TableNextColumn();
    ImGui::Text("%lld", (long long)version.generation);
}
std::string shortId(const std::string& s) {
    return s.empty() ? "None" : s.substr(0, 8);
}
} // namespace

struct EditorApp::LevelPanel {
    // Polling is separate from foreground work. A result belongs only to
    // the snapshot's original connection. Switching pages invalidates it.
    struct Check {
        std::shared_ptr<LocalDb> source;
        int64_t version{};
        std::string error;
        bool reset{};
    };
    std::future<Check> check;
#ifdef TOURMALINE_WORLD_SERVICE
    // A hold never follows a selection to another page, service or fence.
    struct Hold {
        std::string workspace, service;
        pages::Scope page;
        int64_t fence;
        int seconds;
        bool operator==(const Hold&) const = default;
        bool matches(const View& v) const {
            auto* lease = owned(v);
            return lease && v.focus.id == workspace && v.focus.service == service &&
                   v.focus.page == page && lease->fence == fence;
        }
    };
    struct Renewal {
        Hold key;
        int64_t expires{};
        std::string error;
    };
    std::future<Renewal> renewal;
    std::optional<Hold> hold, requested;
    Clock::time_point nextRenew{};
    void loseHold(const std::string& reason) {
        hold.reset();
        disconnectService(view);
        outcome = "lease_lost";
        message = "Reservation lost. Local edits kept. Reconnect before submitting. " + reason;
    }
    void tickHold(Clock::time_point now) {
        if (hold && !hold->matches(view)) {
            if (hold->workspace == view.focus.id && hold->page == view.focus.page &&
                hold->service == view.focus.service)
                loseHold("Reservation changed.");
            else
                hold.reset();
        }
        if (renewal.valid()) {
            if (renewal.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                return;
            auto result = renewal.get();
            if (hold && *hold == result.key) {
                if (!result.error.empty()) {
                    loseHold(result.error);
                    return;
                }
                for (auto& lease : view.leases)
                    if (lease.workspace == hold->workspace && lease.scope == hold->page &&
                        lease.fence == hold->fence)
                        lease.expires = result.expires;
            }
        }
        if (!hold || now < nextRenew || !view.observer)
            return;
        nextRenew = now + std::chrono::milliseconds(hold->seconds * 1000 / 3);
        renewal = std::async(
            std::launch::async,
            [key = *hold,
             info = pages::WorkspaceInfo{view.observerLevel, view.focus.id},
             file = view.observerFile] {
                Renewal result{key, 0, {}};
                try {
                    LocalDb reader(file, info.level, info.id, LocalDb::Access::Inspect);
                    auto client = pages::ipc::Connect(key.service, info, reader.credential());
                    auto rows = client->renew(key.workspace, {{key.page, key.fence}}, key.seconds);
                    require(rows.size() == 1 && rows[0].scope == key.page &&
                                rows[0].workspace == key.workspace && rows[0].fence == key.fence,
                            "Reservation changed.");
                    result.expires = rows[0].expires;
                } catch (const std::exception& e) {
                    result.error = e.what();
                }
                return result;
            });
    }
#endif
    View view;
    std::future<View> task;
    Clock::time_point nextCheck{}, nextPoll{};
    std::string message, selected;
    std::optional<std::array<double, 3>> draft;
    int64_t review{};
    // Only allocated on the UI thread. Reopening the window cannot recover
    // an old selection token, even in the same scene.
    void advanceReview() {
        static int64_t last{};
        review = ++last;
    }
    const pages::Node* placement(std::string_view id) const {
        if (!view.local)
            return nullptr;
        const auto& nodes = view.local->working;
        auto it = std::lower_bound(
            nodes.begin(), nodes.end(), id, [](auto& n, auto name) { return n.id < name; });
        return it != nodes.end() && it->id == id ? &*it : nullptr;
    }
    void selectPlacement(std::string_view id) {
        if (selected != id && !draft) {
            selected = id;
            advanceReview();
        }
    }
    const char* outcome = "idle";
    char endpoint[49]{}, reason[128] = "Page editing", description[256] = "Update placements";
    bool light{};
    char goal[256]{};
    pages::Scope syncPage{};
    int ttl = 300, policy = 0;
    Command confirm{};
    bool changedOnly = false;
    bool busy() const {
        return task.valid();
    }
    bool online() const {
        return !view.focus.service.empty();
    }
    Command command(Op op, std::string_view target = {}) const {
        Command c;
        c.op = op;
        copy(c.workspace, view.focus.id);
        copy(c.target, target);
        c.x = view.focus.page.x;
        c.z = view.focus.page.z;
        c.ttl = ttl;
        if (op == Op::Commit || op == Op::CommitGroup || op == Op::Sync) {
            c.light = light;
            if (light)
                copy(c.goal, goal);
        }
        if (op == Op::Position || op == Op::CommitGroup || shelfAction(op))
            c.token = review;
        else if (auto* lease = owned(view))
            c.token = lease->fence;
        return c;
    }
    const char* run(EditorApp& app, Command cmd, bool automatic = false) {
        if (busy())
            return "busy";
        if (draft && cmd.op != Op::Position)
            return "placement_pending";
        if (cmd.op == Op::Close) {
            app.m_showLevelPages = false;
            return nullptr;
        }
        if (cmd.op == Op::Open)
            app.m_showLevelPages = true;
        if (!app.m_showLevelPages)
            return "closed";
        if (app.m_projectRoot.empty() || app.m_projectGuid.empty())
            return "no_project";
        if (cmd.workspace[0] && view.focus.id != cmd.workspace.data())
            return "stale_workspace";
        if (shelfAction(cmd.op)) {
            static_assert(pages::ShelfListLimit == 256);
            if (!online())
                return "offline";
            const auto& list = view.shelves;
            if (cmd.op != Op::Shelves) {
                if (cmd.token != review)
                    return "stale_review";
                copy(cmd.workspace, view.focus.id);
            }
            if (cmd.op == Op::NextShelves && list.entries.size() != pages::ShelfListLimit)
                return "no_more_shelves";
            if (cmd.op == Op::ReviewShelf && size_t(cmd.x) >= list.entries.size())
                return "missing_shelf";
            if (cmd.op == Op::ShareShelf || cmd.op == Op::UnshareShelf) {
                if (!list.change || list.change->workspace != view.focus.id)
                    return "not_shelf_owner";
                if (cmd.target.data() == view.focus.id)
                    return "same_workspace";
            }
            if (cmd.op == Op::ApplyShelf && !list.change)
                return "review_shelf_first";
        }
        if (cmd.op == Op::SelectNode) {
            if (!placement(cmd.target.data()))
                return "missing_placement";
            selectPlacement(cmd.target.data());
            changedOnly = false;
            outcome = "selected";
            message.clear();
            return nullptr;
        }
        if (cmd.op == Op::Refresh && !automatic && placement(selected))
            copy(cmd.target, selected);
        if (cmd.op == Op::Position) {
            if (!placement(selected) || cmd.token != review)
                return "stale_placement";
            copy(cmd.target, selected);
            cmd.x = view.focus.page.x;
            cmd.z = view.focus.page.z;
        }
        if (cmd.op == Op::ReviewGroup && (!view.local || !sameScope(cmd, view.focus.page)))
            return "stale_page";
        if (cmd.op == Op::CommitGroup && (!view.review || cmd.token != review))
            return "stale_review";
        if (changeAction(cmd.op) &&
            (view.focus.attempt != cmd.target.data() || view.focus.attempt.empty()))
            return "stale_change";
        if (view.incomplete &&
            (cmd.op == Op::Merge || cmd.op == Op::KeepLocal || cmd.op == Op::TakeIncoming))
            return "comparison_incomplete";
        if (cmd.op == Op::Merge && !view.mergeable)
            return "manual_resolution";
        if ((cmd.op == Op::TakeIncoming || cmd.op == Op::KeepLocal) && !view.conflicts)
            return "no_conflict";
        if (cmd.op == Op::Sync && cmd.target[0]) {
            if (cmd.token != view.head)
                return "stale_page";
            if (!view.modified.empty() || !view.pending.empty())
                return "workspace_dirty";
            if (owned(view))
                return "already_reserved";
        }
        if (cmd.op == Op::Submit)
            cmd.token = view.incomplete ? 1 : 0;
        if (cmd.op == Op::Commit) {
            if (!view.local || !sameScope(cmd, view.focus.page))
                return "stale_page";
            if (!view.dirty)
                return "clean_page";
            if (view.member)
                return "pending_change";
            auto* lease = owned(view);
            cmd.token = lease && lease->exclusive ? lease->fence : 0;
        }
        if ((leaseAction(cmd.op) || cmd.op == Op::Watch) &&
            (!view.local || !sameScope(cmd, view.focus.page)))
            return "stale_page";
        if (cmd.op == Op::Release || cmd.op == Op::Renew) {
            const auto* l = owned(view);
            if (!l || l->fence != cmd.token)
                return "stale_lease";
        }
        if ((cmd.op == Op::Dismiss || cmd.op == Op::Preview) &&
            std::none_of(view.notices.begin(), view.notices.end(), [&](const auto& n) {
                return n.id == cmd.token;
            }))
            return "stale_notice";
        if ((leaseAction(cmd.op) || cmd.op == Op::Watch || cmd.op == Op::Submit ||
             cmd.op == Op::Shelve || cmd.op == Op::Sync) &&
            !online())
            return "offline";
        if (!automatic) {
            outcome = "pending";
            message.clear();
        }
#ifdef TOURMALINE_WORLD_SERVICE
        requested.reset();
        if (cmd.op == Op::Renew && std::string_view(cmd.target.data()) == "hold")
            requested =
                Hold{view.focus.id, view.focus.service, view.focus.page, cmd.token, cmd.ttl};
        if (cmd.op == Op::Renew || cmd.op == Op::Release || cmd.op == Op::Disconnect ||
            cmd.op == Op::Connect || cmd.op == Op::Workspace)
            hold.reset();
#endif
        // Capture data only. This task has no EditorApp, rendering, UI or
        // live asset access and cannot publish into another project.
        task = std::async(std::launch::async,
                          execute,
                          app.m_projectRoot,
                          app.m_projectGuid,
                          view.focus,
                          cmd,
                          std::string(cmd.op == Op::Commit || cmd.op == Op::CommitGroup
                                          ? (cmd.light ? cmd.goal.data() : description)
                                          : reason),
                          cmd.op == Op::Commit || cmd.op == Op::Position ? view.local : nullptr,
                          cmd.op == Op::CommitGroup ? view.review : nullptr,
                          shelfAction(cmd.op) ? view.shelves : ShelfReview{},
                          cmd.op == Op::Workspace ? level_review::Inbox{} : view.inbox);
        return nullptr;
    }
    void tick(EditorApp& app) {
        auto now = Clock::now();
        if (busy()) {
            if (task.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                return;
            try {
                auto next = task.get();
                if (next.focus.id != view.focus.id || next.focus.page != view.focus.page)
                    syncPage = next.focus.page;
                if (next.focus.id != view.focus.id || next.focus.page != view.focus.page ||
                    next.focus.attempt != view.focus.attempt)
                    selected.clear();
                if (outcome == std::string_view("pending") ||
                    next.outcome != std::string_view("ready")) {
                    message = next.message;
                    outcome = next.outcome;
                }
                if (!next.moved.empty()) {
                    selected = next.moved;
                    draft.reset();
                }
#ifdef TOURMALINE_WORLD_SERVICE
                shelfRecipient.clear();
                if (requested && next.outcome == std::string_view("holding") &&
                    requested->matches(next)) {
                    hold = requested;
                    nextRenew = now + std::chrono::milliseconds(hold->seconds * 1000 / 3);
                }
#endif
                view = std::move(next);
                if (!placement(selected) && view.local && !view.local->working.empty())
                    selected = view.local->working.front().id;
                advanceReview();
            } catch (const std::exception& e) {
                message = e.what();
                outcome = "failed";
                view.focus.watch.reset();
            }
            nextCheck = now + std::chrono::milliseconds(600);
            nextPoll = now + std::chrono::seconds(2);
        }
#ifdef TOURMALINE_WORLD_SERVICE
        if (app.m_showLevelPages)
            tickHold(now);
#endif
        if (draft || !app.m_showLevelPages || confirm.op != Op::Status || !view.observer)
            return;
        if (check.valid()) {
            if (check.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                return;
            const auto update = check.get();
            if (update.source == view.observer) {
                if (!update.error.empty()) {
                    disconnectService(view);
                    outcome = "offline";
                    message = "Subscription interrupted. " + update.error;
                } else if (update.reset) {
                    message = "Restored subscription from a fresh baseline.";
                }
                if (update.version != view.version) {
                    run(app, command(Op::Refresh), true);
                    return;
                }
            }
        }
        if (now < nextCheck)
            return;
        nextCheck = now + std::chrono::milliseconds(600);
        std::optional<Home> home;
        if (view.focus.watch && now >= nextPoll) {
            nextPoll = now + std::chrono::seconds(2);
            for (const auto& h : view.homes)
                if (h.info.id == view.focus.id)
                    home = h;
        }
        check = std::async(
            std::launch::async,
            [home = std::move(home),
             focus = view.focus,
             db = view.observer,
             version = view.version] {
                Check result{db, version};
#ifdef TOURMALINE_WORLD_SERVICE
                if (home) {
                    try {
                        const auto& id = home->info.id;
                        auto client =
                            pages::ipc::Connect(focus.service, home->info, db->credential());
                        LocalDb writer(home->file, home->info.level, id, LocalDb::Access::Update);
                        auto batch = writer.poll(*client, {id, {*focus.watch}, {}}, focus.policy);
                        result.reset = batch.reset;
                    } catch (const std::exception& e) {
                        result.error = e.what();
                    }
                }
#endif
                try {
                    result.version = db->externalRevision();
                } catch (const std::exception&) {
                    // Retry a transient exclusive lock on the next check.
                }
                return result;
            });
    }
    void status(tcp::LevelInfo& info) const {
        info.connected = online();
        info.watching = view.focus.watch.has_value();
        info.working = busy();
        info.workspaces = view.homes.size();
        info.review = review;
        info.linked = view.review ? view.review->pages.size() : 0;
        info.shelfCount = view.shelves.entries.size();
        if (auto& shelf = view.shelves.change) {
            copy(info.shelfOwner, shelf->workspace);
            copy(info.shelfAttempt, shelf->attempt);
            info.shelfSize = shelf->edits.size();
        }
        if (auto* n = placement(selected)) {
            copy(info.node, n->id);
            info.position = n->position;
            info.local = !n->parent.empty();
        }
        info.pages = view.keys.size();
        info.pending = view.pending.size();
        info.conflicts = view.conflicts;
        info.mergeable = view.mergeable;
        info.notices = view.notices.size();
        info.leases = view.leases.size();
        info.head = view.head;
        info.outcome = outcome;
        info.x = view.focus.page.x;
        info.z = view.focus.page.z;
        if (view.local) {
            info.snapshot = view.local->snapshot;
            info.dirty = view.dirty;
        }
        if (auto* l = owned(view))
            info.fence = l->fence;
        if (!view.notices.empty())
            info.notice = view.notices.front().id;
        copy(info.workspace, view.focus.id);
        copy(info.attempt, view.focus.attempt);
    }
    void compare() {
        if (!view.local) {
            ImGui::TextWrapped(
                "No cached pages. Sync a region in WorldPages to review it offline.");
            return;
        }
        if (view.incomplete) {
            ImGui::TextColored(ui::changeColors.conflict, "Comparison incomplete");
            ImGui::TextWrapped(
                "Local versions are safe. Connect and retry to fetch the missing pages.");
        } else if (view.conflicts) {
            ImGui::TextColored(view.mergeable ? ImGui::GetStyleColorVec4(ImGuiCol_Text)
                                              : ui::changeColors.conflict,
                               "%s    %zu page%s",
                               view.mergeable ? "Ready to merge" : "Review required",
                               view.conflicts,
                               view.conflicts == 1 ? "" : "s");
            for (auto& issue : view.issues) {
                if (issue.current.scope == view.focus.page) {
                    ImGui::SameLine();
                    ImGui::TextDisabled("%s", issue.reason.c_str());
                    break;
                }
            }
        } else {
            ImGui::Text("  Working copy%s", view.dirty ? " *" : "");
            ui::PendingBar(view.dirty);
        }
        if (view.pagedComparison)
            ImGui::TextWrapped("Large comparison. Review each page separately. A resolution still "
                               "applies to the whole change.");
        if (!view.mergeBlock.empty())
            ImGui::TextWrapped("Manual review needed. %s", view.mergeBlock.c_str());
        if (view.pendingLight) {
            ImGui::TextDisabled("%s",
                                view.publishedReview ? "Published  /  Review newer edits"
                                : view.conflicts     ? "Light  /  Both versions kept on the ledger"
                                                     : "Light  /  Merge independent changes");
        }
        if (!view.description.empty())
            ImGui::TextWrapped("%s", view.description.c_str());
        if (!view.member && !view.focus.attempt.empty())
            ImGui::TextDisabled("This page is outside the selected change.");
        if (view.nodes.empty()) {
            ImGui::TextDisabled("No placements in this page.");
            return;
        }
        auto draw = [&](const NodeRow& row) {
            auto& at = row.at;
            auto label = [&]() -> const char* {
                for (size_t c : {3u, 1u, 2u, 0u})
                    if (at[c] >= 0)
                        return view.column(c)->at(at[c]).name.c_str();
                return "";
            };
            std::string name = label();
            if (name.empty())
                name = "Transform";
            return name + "  ·  " + shortId(row.id);
        };
        if (draft) {
            ImGui::TextDisabled("Apply or reset the pending position in Placement.");
            return;
        }
        auto wanted = [&](const auto& r) { return !changedOnly || r.changed; };
        auto it = std::find_if(view.nodes.begin(), view.nodes.end(), [&](auto& n) {
            return selected == n.id && wanted(n);
        });
        if (it == view.nodes.end())
            it = std::find_if(view.nodes.begin(), view.nodes.end(), wanted);
        ImGui::SetNextItemWidth(std::max(100.f, ImGui::GetContentRegionAvail().x - 175));
        if (ImGui::BeginCombo("##placement",
                              it == view.nodes.end() ? "No changes" : draw(*it).c_str())) {
            for (auto i = view.nodes.begin(); i != view.nodes.end(); ++i)
                if (wanted(*i)) {
                    ImGui::PushID(i->id.c_str());
                    if (ImGui::Selectable(draw(*i).c_str(), it == i))
                        it = i;
                    ImGui::PopID();
                }
            ImGui::EndCombo();
        }
        if (it != view.nodes.end() && ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", it->id.c_str());
        ImGui::SameLine();
        ImGui::Checkbox("Changes only", &changedOnly);
        if (it == view.nodes.end())
            return;
        selectPlacement(it->id);
        if (it->diverged && !view.mergeable)
            ImGui::TextColored(ui::changeColors.conflict, "Both versions changed this placement.");
        if (!ImGui::BeginTable(view.combined ? "proposed" : "versions",
                               view.combined ? 6 : 5,
                               ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg |
                                   ImGuiTableFlags_SizingStretchSame))
            return;
        ImGui::TableSetupColumn("Property", ImGuiTableColumnFlags_WidthFixed, 95);
        for (auto* h : {"Base", "Committed", "Incoming", "Working"})
            ImGui::TableSetupColumn(h);
        if (view.combined)
            ImGui::TableSetupColumn("Proposed");
        ImGui::TableHeadersRow();
        struct Cell {
            std::string label, full;
        };
        auto field = [&](const char* title, auto value) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", title);
            Cell base, incoming;
            for (size_t col = 0; col < (view.combined ? 5u : 4u); ++col) {
                ImGui::TableNextColumn();
                auto* page = view.column(col);
                int ix = it->at[col];
                if (!page) {
                    ImGui::TextDisabled("-");
                    continue;
                }
                Cell v = ix >= 0 ? value(page->at(ix))
                                 : Cell{col && it->at[0] >= 0 ? "Removed" : "Absent", ""};
                if (!col)
                    base = v;
                if (col == 2)
                    incoming = v;
                const bool changed = col && ((ix >= 0) != (it->at[0] >= 0) || base.full != v.full);
                if (changed) {
                    ImGui::PushStyleColor(ImGuiCol_Text,
                                          col == 2 || (col == 4 && v.full == incoming.full &&
                                                       (ix >= 0) == (it->at[2] >= 0))
                                              ? ui::changeColors.inherited
                                              : ui::changeColors.pending);
                    if (base.label == v.label)
                        v.label = v.full;
                }
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextUnformatted(v.label.c_str());
                ImGui::PopTextWrapPos();
                if (changed)
                    ImGui::PopStyleColor();
                if (ImGui::IsItemHovered() && !v.full.empty())
                    ImGui::SetTooltip("%s", v.full.c_str());
            }
        };
        field("Name", [](auto& n) { return Cell{n.name.empty() ? "(unnamed)" : n.name, n.name}; });
        field("Scene", [](auto& n) { return Cell{shortId(n.asset), n.asset}; });
        field("Parent", [](auto& n) { return Cell{shortId(n.parent), n.parent}; });
        const auto number = [](double x) {
            char buf[48], exact[48];
            auto end = std::to_chars(exact, exact + sizeof(exact), x);
            std::string full(exact, end.ptr);
            std::snprintf(buf, sizeof(buf), "%.3f", x);
            return Cell{std::abs(x) < 1e9 ? buf : full, full};
        };
        for (int i = 0; i < 3; i++)
            field(std::array{"X (m)", "Y (m)", "Z (m)"}[i],
                  [&](auto& n) { return number(n.position[i]); });
        for (int i = 0; i < 3; i++)
            field(std::array{"Scale X", "Scale Y", "Scale Z"}[i],
                  [&](auto& n) { return number(n.scale[i]); });
        for (int i = 0; i < 4; i++)
            field(std::array{"Rotation X", "Rotation Y", "Rotation Z", "Rotation W"}[i],
                  [&](auto& n) { return number(n.rotation[i]); });
        ImGui::EndTable();
    }
#ifdef TOURMALINE_WORLD_SERVICE
    std::string shelfRecipient;
    std::string workspaceLabel(const std::string& id) const {
        for (const auto& home : view.homes)
            if (home.info.id == id)
                return home.label;
        return shortId(id) + "..." + id.substr(26);
    }
    void drawShelves(const auto& invoke) {
        const auto& f = view.focus;
        const auto& list = view.shelves;
        if (!online()) {
            ImGui::TextWrapped("Connect on the Reservations tab to use private shelves.");
            return;
        }
        if (!f.attempt.empty()) {
            ImGui::TextUnformatted("Pending change");
            ImGui::SameLine();
            ImGui::TextDisabled("%s", view.description.c_str());
            if (ImGui::Button("Shelve change"))
                invoke(command(Op::Shelve, f.attempt));
            ImGui::SameLine();
        }
        if (ImGui::Button(list.loaded ? "Refresh shelves" : "List shelves"))
            invoke(command(Op::Shelves));
        if (list.entries.size() == pages::ShelfListLimit) {
            ImGui::SameLine();
            if (ImGui::Button("Next page"))
                invoke(command(Op::NextShelves));
        }
        if (!list.loaded) {
            ImGui::Spacing();
            ImGui::TextWrapped("Save a private copy without publishing. To share or recover a "
                               "change, list your shelves and select one for review.");
            return;
        }
        if (list.entries.empty()) {
            ImGui::TextDisabled("No shelves on this page.");
            return;
        }
        const float row = ImGui::GetTextLineHeightWithSpacing();
        float lines = float(std::min<size_t>(list.change ? 4 : 9, list.entries.size()));
        if (ImGui::BeginTable("shelves",
                              3,
                              ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                                  ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_Resizable,
                              {0, (lines + 1) * row + 8})) {
            ImGui::TableSetupColumn("Shelf");
            ImGui::TableSetupColumn("Owner");
            ImGui::TableSetupColumn("Shared with");
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableHeadersRow();
            ImGuiListClipper clipper;
            clipper.Begin(int(list.entries.size()));
            while (clipper.Step())
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    auto& key = list.entries[size_t(i)];
                    auto compact = shortId(key.attempt) + "..." + key.attempt.substr(26);
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::PushID(i);
                    if (ImGui::Selectable(compact.c_str(),
                                          list.change && list.index == size_t(i),
                                          ImGuiSelectableFlags_SpanAllColumns)) {
                        auto c = command(Op::ReviewShelf);
                        c.x = i;
                        invoke(c);
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
                        ImGui::SetTooltip("Shelf  %s\nOwner  %s\nRecipient  %s",
                                          key.attempt.c_str(),
                                          key.owner.c_str(),
                                          key.recipient.empty() ? "Private entry"
                                                                : key.recipient.c_str());
                    ImGui::PopID();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(key.owner == f.id ? "You"
                                                             : workspaceLabel(key.owner).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(key.recipient.empty() ? "Owner copy"
                                           : key.recipient == f.id
                                               ? "You"
                                               : workspaceLabel(key.recipient).c_str());
                }
            ImGui::EndTable();
        }
        if (!list.change) {
            ImGui::TextDisabled("Select a shelf to review its pages.");
            return;
        }
        const auto& change = *list.change;
        const auto& key = list.entries.at(list.index);
        ImGui::Separator();
        ImGui::TextWrapped("%s", change.description.c_str());
        ImGui::TextDisabled("%zu page%s    %s",
                            change.edits.size(),
                            change.edits.size() == 1 ? "" : "s",
                            change.attempt.c_str());
        reviewRows("shelfReview", change.edits.size(), "Nodes", "First node", [&](size_t i) {
            const auto& edit = change.edits[i];
            reviewBase(edit.before, edit.snapshot, false);
            ImGui::TableNextColumn();
            ImGui::Text("%zu", edit.desired.size());
            ImGui::TableNextColumn();
            if (edit.desired.empty()) {
                ImGui::TextColored(ui::changeColors.conflict, "Remove page");
            } else {
                const auto& first = edit.desired.front();
                const auto& label = first.name.empty() ? first.id : first.name;
                ImGui::TextUnformatted(label.c_str());
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal))
                    ImGui::SetTooltip("%s", label.c_str());
            }
        });
        if (key.owner == f.id) {
            if (!key.recipient.empty()) {
                auto label = "Revoke access for " + workspaceLabel(key.recipient) + "...";
                if (ImGui::Button(label.c_str()))
                    confirm = command(Op::UnshareShelf, key.recipient);
            } else {
                if (ImGui::BeginCombo("Recipient",
                                      shelfRecipient.empty()
                                          ? "Choose workspace"
                                          : workspaceLabel(shelfRecipient).c_str())) {
                    for (auto& home : view.homes) {
                        auto& id = home.info.id;
                        if (id == f.id || home.info.level != view.observerLevel)
                            continue;
                        ImGui::PushID(id.c_str());
                        if (ImGui::Selectable(home.label.c_str(), id == shelfRecipient))
                            shelfRecipient = id;
                        if (ImGui::IsItemHovered())
                            ImGui::SetTooltip("%s", id.c_str());
                        ImGui::PopID();
                    }
                    ImGui::EndCombo();
                }
                ImGui::BeginDisabled(shelfRecipient.empty());
                if (ImGui::Button("Share shelf..."))
                    confirm = command(Op::ShareShelf, shelfRecipient);
                ImGui::EndDisabled();
                ImGui::SameLine();
            }
        }
        if (change.guards.empty()) {
            if (ImGui::Button("Apply to working copy"))
                invoke(command(Op::ApplyShelf));
            ImGui::TextWrapped("One undoable local edit. All affected pages must be clean and "
                               "match the original bases. Missing pages will be fetched.");
        } else
            ImGui::TextWrapped("This shelf has read guards. Review only.");
    }
#endif
    void draw(EditorApp& app);
};

#endif
bool EditorApp::HasLevelPages() const {
#ifdef TOURMALINE_LEVEL_PAGES
    return true;
#else
    return false;
#endif
}
void EditorApp::DrawLevelPagesPanel() {
#ifdef TOURMALINE_LEVEL_PAGES
    if (!m_levelPanel && m_showLevelPages) {
        m_levelPanel = std::make_shared<LevelPanel>();
        m_levelPanel->run(*this, {Op::Open});
    }
    if (!m_levelPanel)
        return;
    auto& p = *m_levelPanel;
    p.tick(*this);
    if (!m_showLevelPages) {
        if (!p.busy())
            m_levelPanel.reset();
        return;
    }
    if (m_uiMode || m_workspace != Workspace::World)
        p.draw(*this);
#endif
}
tcp::Result EditorApp::TcpLevelPages(const tcp::Action& a) {
#ifdef TOURMALINE_LEVEL_PAGES
    auto cmd = a.level;
    if (cmd.op != Op::Status && cmd.op != Op::Selection && cmd.op != Op::Service &&
        cmd.op != Op::Placement && cmd.op != Op::Shelf && cmd.op != Op::ShelfAt &&
        cmd.op != Op::GroupAt) {
        if (a.mode != tcp::WorkMode::Active)
            return {"active_required"};
        if (writes(cmd.op) && !m_tcpConfig.projectWrites)
            return {"project_read_only"};
        if (m_levelPanel && m_levelPanel->draft)
            return {"placement_pending"};
        if (m_levelPanel && m_levelPanel->confirm.op != Op::Status)
            return {"confirmation_pending"};
        if (m_projectRoot.empty() || m_projectGuid.empty())
            return {"no_project"};
        if (!m_levelPanel) {
            if (cmd.op != Op::Open)
                return {"closed"};
            m_levelPanel = std::make_shared<LevelPanel>();
        }
        if (auto err = m_levelPanel->run(*this, cmd))
            return {err};
    }
    tcp::Result result;
    result.scene = m_tcpScene;
    auto& info = result.data.emplace<tcp::LevelInfo>();
    info.detail = cmd.op;
    info.open = m_showLevelPages;
    if (m_levelPanel)
        m_levelPanel->status(info);
    if (cmd.op == Op::GroupAt) {
        if (!info.open || !m_levelPanel || !m_levelPanel->view.review || cmd.token != info.review)
            return {"stale_review"};
        if (size_t(cmd.x) >= info.linked)
            return {"missing_page"};
        const auto& row = m_levelPanel->view.review->pages[size_t(cmd.x)];
        info.x = row.version.scope.x;
        info.z = row.version.scope.z;
        info.snapshot = row.snapshot;
        info.generation = row.version.generation;
        info.beforeCount = row.beforeCount;
        info.afterCount = row.afterCount;
        info.dirty = row.changed;
    }
    if (cmd.op == Op::ShelfAt) {
        if (!m_levelPanel || size_t(cmd.x) >= info.shelfCount)
            return {"missing_shelf"};
        const auto& row = m_levelPanel->view.shelves.entries[size_t(cmd.x)];
        info.shelfOwner = {};
        info.shelfAttempt = {};
        copy(info.shelfOwner, row.owner);
        copy(info.shelfAttempt, row.attempt);
        copy(info.recipient, row.recipient);
    }
    return result;
#else
    (void)a;
    return {"level_pages_unavailable"};
#endif
}

#ifdef TOURMALINE_LEVEL_PAGES
void EditorApp::LevelPanel::draw(EditorApp& app) {
    auto* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowSize(ImVec2(1020, 680), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_FirstUseEver, {.5f, .5f});
    ImGui::SetNextWindowSizeConstraints({700, 420}, {FLT_MAX, FLT_MAX});
    if (!ImGui::Begin("Level pages", draft ? nullptr : &app.m_showLevelPages)) {
        ImGui::End();
        return;
    }
    const auto& f = view.focus;
    const auto invoke = [&](Command c) {
        if (auto* e = run(app, c))
            message = draft ? "Apply or reset the position on the Placement tab." : e;
    };
    auto button = [&](const char* text, Op op) {
        if (ImGui::Button(text))
            invoke(command(op));
    };
    ImGui::BeginDisabled(busy());
    ImGui::SetNextItemWidth(230);
    if (ImGui::BeginCombo("##workspace", view.name.empty() ? "Workspace" : view.name.c_str())) {
        for (auto& home : view.homes) {
            auto label = home.label + "    " + shortId(home.info.id);
            if (ImGui::Selectable(label.c_str(), home.info.id == f.id))
                invoke(command(Op::Workspace, home.info.id));
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Level  %s\nWorkspace  %s",
                                  home.info.level.level.c_str(),
                                  home.info.id.c_str());
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    button("Refresh", Op::Refresh);
    ImGui::SameLine();
    ImGui::TextDisabled("%zu page%s   %zu modified   %zu pending   %zu update%s",
                        view.keys.size(),
                        view.keys.size() == 1 ? "" : "s",
                        view.modified.size(),
                        view.pending.size(),
                        view.notices.size(),
                        view.notices.size() == 1 ? "" : "s");
    if (view.skipped) {
        ImGui::SameLine();
        ImGui::TextColored(ui::changeColors.conflict, "%zu unavailable", view.skipped);
    }
    ImGui::Separator();
    if (view.homes.empty()) {
        if (!busy()) {
            ImGui::TextUnformatted("No Level workspaces in this project");
            ImGui::TextWrapped(
                "Initialize a private .leveldb with WorldPages in .tourmaline/workspaces, then "
                "refresh. Scene saves remain separate.");
        }
    } else {
        const float h = std::max(
            180.f, ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() * 1.25f);
        ImGui::BeginChild("scopes", {213, h}, ImGuiChildFlags_Borders);
        ImGui::TextDisabled("Pending changes");
        if (view.pending.empty())
            ImGui::TextDisabled("None");
        for (auto& id : view.pending) {
            ImGui::PushID(id.c_str());
            std::string label =
                shortId(id) + (f.attempt == id && view.conflicts ? "    Review" : "");
            if (ImGui::Selectable(label.c_str(), f.attempt == id))
                invoke(command(Op::Compare, id));
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", id.c_str());
            ImGui::PopID();
        }
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::TextDisabled("Cached pages    X, Z");
        ImGuiListClipper clipper;
        clipper.Begin(int(view.keys.size()));
        while (clipper.Step())
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; i++) {
                const auto& key = view.keys[i];
                bool current = f.page == key;
                bool dirty = std::binary_search(view.modified.begin(), view.modified.end(), key);
                auto label = " " + cell(key) + (dirty ? "  *" : "") +
                             (view.group.contains(key) ? "    In change" : "");
                if (ImGui::Selectable(label.c_str(), current)) {
                    auto c = command(Op::Page);
                    c.x = key.x;
                    c.z = key.z;
                    invoke(c);
                }
                ui::PendingBar(dirty);
            }
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("review", {0, h});
        if (view.local) {
            ImGui::Text("Page  %s", cell(f.page).c_str());
            ImGui::SameLine();
            ImGui::TextDisabled("Snapshot %lld    Generation %lld    %zu placement%s",
                                (long long)view.local->snapshot,
                                (long long)view.local->base.version.generation,
                                view.local->working.size(),
                                view.local->working.size() == 1 ? "" : "s");
        } else
            ImGui::TextUnformatted("Workspace");
        if (ImGui::BeginTabBar("pageModes")) {
            if (ImGui::BeginTabItem("Compare")) {
                auto controls = ImGui::GetFrameHeightWithSpacing();
                ImGui::BeginChild("diff", {0, -controls - 4});
                compare();
                ImGui::EndChild();
                if (view.incomplete) {
                    ImGui::BeginDisabled(!online());
                    if (ImGui::Button("Retry comparison"))
                        invoke(command(Op::Submit, f.attempt));
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                    ImGui::TextDisabled("Fetch the recorded revision without publishing.");
                } else if (view.conflicts) {
                    if (view.mergeable) {
                        if (ImGui::Button("Merge..."))
                            confirm = command(Op::Merge, f.attempt);
                        ImGui::SameLine();
                    }
                    if (ImGui::Button("Keep working copy"))
                        invoke(command(Op::KeepLocal, f.attempt));
                    ImGui::SameLine();
                    if (ImGui::Button("Take incoming..."))
                        confirm = command(Op::TakeIncoming, f.attempt);
                    ImGui::SameLine();
                    ImGui::TextDisabled("Applies to %zu page%s in this change",
                                        view.groupSize,
                                        view.groupSize == 1 ? "" : "s");
                } else if (view.pending.empty())
                    ImGui::TextDisabled("Local review    No pending changes");
                else {
                    ImGui::BeginDisabled(!online());
                    if (ImGui::Button("Shelve"))
                        invoke(command(Op::Shelve, f.attempt));
                    ImGui::SameLine();
                    if (ImGui::Button("Submit..."))
                        confirm = command(Op::Submit, f.attempt);
                    ImGui::EndDisabled();
                    if (!online()) {
                        ImGui::SameLine();
                        ImGui::TextDisabled("Connect to a local service to publish.");
                    }
                }
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Asset updates")) {
                if (const auto* node = placement(selected);
                    view.checkoutAvailable && node && !node->asset.empty()) {
                    ImGui::TextUnformatted(node->name.c_str());
                    button("Check cached streams", Op::Refresh);
                    if (view.inspectedAsset == node->asset) {
                        for (const auto& line : view.streamSummary)
                            ImGui::TextWrapped("%s", line.c_str());
                    }
                    ImGui::Separator();
                }
#ifdef TOURMALINE_WORLD_SERVICE
                if (f.watch) {
                    ImGui::Text("Watching %s at snapshot %lld",
                                cell(f.watch->scope).c_str(),
                                (long long)f.watch->snapshot);
                    ImGui::SameLine();
                    button("Stop watching", Op::Unwatch);
                } else {
                    ImGui::BeginDisabled(!online() || !view.local);
                    ImGui::SetNextItemWidth(180);
                    ImGui::Combo("##policy", &policy, "Notify\0Refresh preview\0Ignore\0");
                    ImGui::SameLine();
                    if (ImGui::Button("Watch this snapshot"))
                        invoke(
                            command(Op::Watch, std::array{"notify", "refresh", "ignore"}[policy]));
                    ImGui::EndDisabled();
                    if (!online())
                        ImGui::TextDisabled("Connect on the Reservations tab to follow changes.");
                }
#endif
                ImGui::Separator();
                if (view.notices.empty())
                    ImGui::TextDisabled("No pending asset updates");
                for (auto& notice : view.notices) {
                    const auto& state = notice.event.state;
                    ImGui::PushID(std::to_string(notice.id).c_str());
                    const auto& row = view.inbox.at(state.guid);
                    bool newest = row.newest == notice.id;
                    const bool live = state.availability == pages::Availability::Available;
                    ImGui::TextColored(live ? ui::changeColors.pending : ui::changeColors.conflict,
                                       "%s",
                                       live ? "Updated"
                                       : state.availability == pages::Availability::Retired
                                           ? "Retired"
                                           : "Missing");
                    ImGui::SameLine();
                    ImGui::TextUnformatted(row.path.empty() ? state.guid.c_str()
                                                            : row.path.c_str());
                    ImGui::TextDisabled("%s    %zu affected page%s",
                                        shortId(state.guid).c_str(),
                                        notice.event.affected.size(),
                                        notice.event.affected.size() == 1 ? "" : "s");
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s\nPrevious  %s\nCurrent  %s",
                                          state.guid.c_str(),
                                          notice.event.previous.c_str(),
                                          state.version.c_str());
                    ImGui::SameLine();
                    if (newest && live) {
                        if (ImGui::SmallButton("Preview")) {
                            auto c = command(Op::Preview);
                            c.token = notice.id;
                            invoke(c);
                        }
                        ImGui::SameLine();
                    }
                    if (ImGui::SmallButton("Dismiss")) {
                        auto c = command(Op::Dismiss);
                        c.token = notice.id;
                        invoke(c);
                    }
                    if (!newest) {
                        ImGui::TextDisabled("Superseded by a newer notice");
                    } else {
                        if (!row.issue.empty())
                            ImGui::TextColored(ui::changeColors.conflict, "%s", row.issue.c_str());
                        if (row.preview) {
                            auto& preview = *row.preview;
                            bool current = preview.version == state.version && row.issue.empty();
                            ImGui::TextDisabled("%s    %s    %llu bytes",
                                                current ? "Read-only preview" : "Last good preview",
                                                preview.summary.c_str(),
                                                (unsigned long long)preview.source.fileSize);
                            if (preview.source.isText && ImGui::TreeNode("Source preview")) {
                                if (preview.source.truncated)
                                    ImGui::TextDisabled("First 64 KiB");
                                ImGui::BeginChild("source",
                                                  {0, 158},
                                                  ImGuiChildFlags_Borders,
                                                  ImGuiWindowFlags_HorizontalScrollbar);
                                ImGui::TextUnformatted(preview.source.text.c_str());
                                ImGui::EndChild();
                                ImGui::TreePop();
                            }
                        }
                    }
                    ImGui::Separator();
                    ImGui::PopID();
                }
                ImGui::EndTabItem();
            }
#ifdef TOURMALINE_WORLD_SERVICE
            if (ImGui::BeginTabItem("Reservations")) {
                if (online()) {
                    ImGui::Text("%s     Revision %lld", f.service.c_str(), (long long)view.head);
                    ImGui::SameLine();
                    button("Disconnect", Op::Disconnect);
                } else {
                    ImGui::SetNextItemWidth(240);
                    ImGui::InputTextWithHint(
                        "##endpoint", "Local service name", endpoint, sizeof(endpoint));
                    ImGui::SameLine();
                    ImGui::BeginDisabled(!endpoint[0]);
                    if (ImGui::Button("Connect"))
                        invoke(command(Op::Connect, endpoint));
                    ImGui::EndDisabled();
                }
                ImGui::Spacing();
                ImGui::TextWrapped(
                    "Advisory reservations show intent. An exclusive reservation requires its "
                    "current fence on submission. You can always keep editing offline.");
                ImGui::Spacing();
                ImGui::Separator();
                if (online() && view.leases.empty())
                    ImGui::TextDisabled("No active reservation at last refresh");
                for (auto& l : view.leases) {
                    ImGui::Text("%s    %s    Fence %lld",
                                l.exclusive ? "Exclusive" : "Advisory",
                                l.workspace == f.id ? "You" : shortId(l.workspace).c_str(),
                                (long long)l.fence);
                    ImGui::TextWrapped("%s", l.reason.c_str());
                    auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::system_clock::now().time_since_epoch())
                                   .count();
                    if (now < l.expires)
                        ImGui::TextDisabled("Expires in %lld s",
                                            (long long)((l.expires - now - 1) / 1000 + 1));
                    else
                        ImGui::TextDisabled("Expired locally. Refresh to check the service.");
                    if (ImGui::IsItemHovered()) {
                        const std::time_t expiry = l.expires / 1000;
                        std::tm utc{};
#ifdef _WIN32
                        bool ok = gmtime_s(&utc, &expiry) == 0;
#else
                        bool ok = gmtime_r(&expiry, &utc) != nullptr;
#endif
                        char text[48]{};
                        if (ok && std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S UTC", &utc))
                            ImGui::SetTooltip("%s", text);
                    }
                }
                ImGui::Spacing();
                ImGui::BeginDisabled(!view.local || !online());
                ImGui::SetNextItemWidth(220);
                ImGui::SliderInt("Duration", &ttl, 1, 3600, "%d s", ImGuiSliderFlags_AlwaysClamp);
                if (owned(view)) {
                    if (hold) {
                        if (ImGui::Button("Stop auto-renew"))
                            hold.reset();
                    } else {
                        button("Renew", Op::Renew);
                        ImGui::SameLine();
                        if (ImGui::Button("Auto-renew"))
                            invoke(command(Op::Renew, "hold"));
                    }
                    ImGui::SameLine();
                    button("Release", Op::Release);
                    if (hold)
                        ImGui::TextDisabled("Auto-renewing this page every %.1f s",
                                            hold->seconds / 3.f);
                } else {
                    ImGui::SetNextItemWidth(280);
                    ImGui::InputText("Reason", reason, sizeof(reason));
                    ImGui::BeginDisabled(!reason[0]);
                    button("Reserve", Op::Reserve);
                    ImGui::SameLine();
                    button("Reserve exclusive", Op::Exclusive);
                    ImGui::EndDisabled();
                }
                ImGui::EndDisabled();
                ImGui::EndTabItem();
            }
#endif
            if (ImGui::BeginTabItem("Workspace")) {
                ImGui::TextUnformatted("Working copy");
                ImGui::BeginDisabled(!view.canUndo);
                button("Undo edit", Op::Undo);
                ImGui::EndDisabled();
                ImGui::SameLine();
                ImGui::BeginDisabled(!view.canRedo);
                button("Redo edit", Op::Redo);
                ImGui::EndDisabled();
                ImGui::TextDisabled("Undo and redo apply to the entire workspace.");
                ImGui::Spacing();
                ImGui::Separator();
                ImGui::TextUnformatted(view.review ? "Commit linked pages"
                                                   : "Commit selected page");
                ImGui::Checkbox("Light mode", &light);
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip(
                        "Checkout is advisory. Submit merges independent edits.\n"
                        "Conflicts keep both versions for review. Exclusive locks still apply.");
                ImGui::SetNextItemWidth(-1);
                if (light)
                    ImGui::InputTextWithHint(
                        "##goal", "Goal for collaborators", goal, sizeof(goal));
                else
                    ImGui::InputTextWithHint(
                        "##description", "Describe the change", description, sizeof(description));
                const bool missingGoal = light ? std::string_view(goal).find_first_not_of(" \t") ==
                                                     std::string_view::npos
                                               : !description[0];
                if (view.review) {
                    const auto& group = *view.review;
                    ImGui::TextWrapped("%zu of %zu pages changed     %zu to %zu nodes",
                                       group.changed,
                                       group.pages.size(),
                                       group.before,
                                       group.after);
                    reviewRows("linked", group.pages.size(), "Before", "After", [&](size_t i) {
                        const auto& row = group.pages[i];
                        reviewBase(row.version, row.snapshot, row.changed);
                        ImGui::TableNextColumn();
                        ImGui::Text("%zu", row.beforeCount);
                        ImGui::TableNextColumn();
                        if (row.beforeCount && !row.afterCount)
                            ImGui::TextColored(ui::changeColors.conflict, "0   Removed");
                        else
                            ImGui::Text("%zu", row.afterCount);
                    });
                    ImGui::BeginDisabled(!group.changed || missingGoal);
                    button("Commit group locally", Op::CommitGroup);
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                    button("Cancel review", Op::Refresh);
                } else {
                    ImGui::BeginDisabled(!view.dirty || view.member || missingGoal);
                    button("Commit locally", Op::Commit);
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                    ImGui::BeginDisabled(!view.local || view.member);
                    button("Review linked pages", Op::ReviewGroup);
                    ImGui::EndDisabled();
                    if (view.member)
                        ImGui::TextDisabled("This page is already in the selected pending change.");
                    else if (!view.dirty)
                        ImGui::TextDisabled("The selected page has no local edits.");
                    else
                        ImGui::TextWrapped("Review linked pages for a multi-page move. Commit "
                                           "stays local until you submit from Compare.");
                }
#ifdef TOURMALINE_WORLD_SERVICE
                ImGui::Spacing();
                ImGui::Separator();
                ImGui::TextUnformatted("Fetch a page");
                ImGui::BeginDisabled(!online());
                ImGui::SetNextItemWidth(125);
                ImGui::InputScalar("X", ImGuiDataType_S64, &syncPage.x);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(125);
                ImGui::InputScalar("Z", ImGuiDataType_S64, &syncPage.z);
                ImGui::SameLine();
                if (ImGui::Button("Sync page")) {
                    auto c = command(Op::Sync);
                    c.x = syncPage.x;
                    c.z = syncPage.z;
                    c.token = view.head;
                    invoke(c);
                }
                if (checkoutScript()) {
                    ImGui::SameLine();
                    ImGui::BeginDisabled(!view.modified.empty() || !view.pending.empty() ||
                                         owned(view));
                    if (ImGui::Button(light ? "Light checkout with assets"
                                            : "Check out with assets")) {
                        auto c = command(Op::Sync, "checkout");
                        c.x = syncPage.x;
                        c.z = syncPage.z;
                        c.token = view.head;
                        invoke(c);
                    }
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                        ImGui::SetTooltip(
                            "Download pinned assets, sync manifest pages and reserve X, Z for 120 "
                            "s.\n"
                            "Finish pending edits and release any current reservation first.");
                    ImGui::EndDisabled();
                }
                ImGui::EndDisabled();
                if (online())
                    ImGui::TextWrapped(
                        "Fetch revision %lld. Pages with local changes keep their working copies.",
                        (long long)view.head);
                else
                    ImGui::TextDisabled("Connect on the Reservations tab to fetch a page.");
#endif
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem(draft ? "Placement *###placementPage"
                                          : "Placement###placementPage")) {
                if (!view.local || view.local->working.empty()) {
                    ImGui::TextDisabled("No placements in this working page.");
                } else {
                    const auto& nodes = view.local->working;
                    auto* current = placement(selected);
                    if (!current) {
                        selectPlacement(nodes.front().id);
                        current = &nodes.front();
                    }
                    auto label = [](const pages::Node& node) {
                        return (node.name.empty() ? std::string("Transform") : node.name) + "    " +
                               shortId(node.id);
                    };
                    ImGui::BeginDisabled(draft.has_value());
                    ImGui::SetNextItemWidth(-1);
                    if (ImGui::BeginCombo("##workingPlacement", label(*current).c_str())) {
                        ImGuiListClipper items;
                        items.Begin(int(nodes.size()));
                        if (ImGui::IsWindowAppearing())
                            items.IncludeItemByIndex(int(current - nodes.data()));
                        while (items.Step())
                            for (int i = items.DisplayStart; i < items.DisplayEnd; ++i) {
                                const auto& node = nodes[i];
                                ImGui::PushID(node.id.c_str());
                                if (ImGui::Selectable(label(node).c_str(), current == &node)) {
                                    selectPlacement(node.id);
                                    current = &node;
                                }
                                if (current == &node)
                                    ImGui::SetItemDefaultFocus();
                                if (ImGui::IsItemHovered())
                                    ImGui::SetTooltip("%s", node.id.c_str());
                                ImGui::PopID();
                            }
                        ImGui::EndCombo();
                    }
                    ImGui::EndDisabled();
                    const auto& n = *current;
                    const bool root = n.parent.empty();
                    ImGui::TextDisabled("Node    %s", n.id.c_str());
                    if (!n.asset.empty())
                        ImGui::TextDisabled("Asset   %s", n.asset.c_str());
                    if (!root)
                        ImGui::TextDisabled("Parent  %s", n.parent.c_str());
                    ImGui::Spacing();
                    ImGui::SeparatorText(root ? "World position (m)" : "Parent-local position (m)");
                    auto position = draft.value_or(n.position);
                    if (ImGui::BeginTable("position", 3, ImGuiTableFlags_SizingStretchSame)) {
                        for (int i = 0; i < 3; i++) {
                            ImGui::TableNextColumn();
                            ImGui::TextDisabled("%c", char('X' + i));
                            ImGui::SameLine();
                            ImGui::SetNextItemWidth(-1);
                            if (ImGui::InputScalar(std::array{"##x", "##y", "##z"}[i],
                                                   ImGuiDataType_Double,
                                                   &position[i],
                                                   nullptr,
                                                   nullptr,
                                                   "%.12g")) {
                                if (position == n.position)
                                    draft.reset();
                                else
                                    draft = position;
                            }
                            ui::PendingBar(position[i] != n.position[i]);
                        }
                        ImGui::EndTable();
                    }
                    bool ready = std::all_of(position.begin(), position.end(), [](double x) {
                        return std::isfinite(x);
                    });
                    if (root && ready) {
                        auto next = n;
                        next.position = position;
                        try {
                            const auto dest = pages::RootScope(view.observerLevel, next);
                            if (dest != f.page) {
                                ready =
                                    std::binary_search(view.keys.begin(), view.keys.end(), dest);
                                if (ready)
                                    ImGui::TextWrapped(
                                        "Moves this root and all descendants to page %s.",
                                        cell(dest).c_str());
                                else
                                    ImGui::TextColored(
                                        ui::changeColors.conflict,
                                        "Page %s is offline. Reset and sync it first.",
                                        cell(dest).c_str());
                            } else
                                ImGui::TextDisabled("Root stays on page %s.", cell(dest).c_str());
                        } catch (const std::exception& e) {
                            ready = false;
                            ImGui::TextColored(ui::changeColors.conflict, "%s", e.what());
                        }
                    } else if (!ready)
                        ImGui::TextColored(ui::changeColors.conflict, "Enter finite coordinates.");
                    else
                        ImGui::TextDisabled("Children stay on their root's page.");
                    ImGui::Spacing();
                    ImGui::BeginDisabled(!draft);
                    ImGui::BeginDisabled(!ready);
                    if (ImGui::Button("Apply position")) {
                        auto c = command(Op::Position);
                        c.position = position;
                        invoke(c);
                    }
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                    if (ImGui::Button("Reset position"))
                        draft.reset();
                    ImGui::EndDisabled();
                    ImGui::Spacing();
                    ImGui::TextWrapped("Apply writes one undoable edit to the private workspace. "
                                       "Review and commit it on the Workspace tab.");
                }
                ImGui::EndTabItem();
            }
#ifdef TOURMALINE_WORLD_SERVICE
            if (ImGui::BeginTabItem("Shelves")) {
                drawShelves(invoke);
                ImGui::EndTabItem();
            }
#endif
            ImGui::EndTabBar();
        }
        ImGui::EndChild();
    }
    ImGui::EndDisabled();
    if (confirm.op != Op::Status)
        ImGui::OpenPopup("Confirm change");
    if (ImGui::BeginPopupModal("Confirm change", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const bool share = confirm.op == Op::ShareShelf;
        const bool access = share || confirm.op == Op::UnshareShelf;
        const bool submit = confirm.op == Op::Submit;
        const bool merge = confirm.op == Op::Merge;
        if (access) {
            ImGui::TextUnformatted(share ? "Share this shelf with another workspace?"
                                         : "Revoke access to this shelf?");
            ImGui::Text("Shelf        %s", view.shelves.change->attempt.c_str());
            ImGui::Text("Recipient    %s", confirm.target.data());
            ImGui::TextDisabled(share ? "The recipient can read and apply all pages."
                                      : "Existing local copies will remain available.");
        } else {
            ImGui::Text("%s %zu page%s in %s?",
                        submit  ? "Publish"
                        : merge ? "Merge"
                                : "Replace",
                        view.groupSize,
                        view.groupSize == 1 ? "" : "s",
                        view.name.c_str());
            ImGui::TextUnformatted(
                submit && view.pendingLight
                    ? "Merge independent edits. Keep conflicting pages on a private shelf."
                : submit ? "This submits the frozen change to the shared ledger."
                : merge  ? "Combine the reviewed fields locally in one undoable edit."
                         : "This replaces the whole local group with the incoming pages.");
        }
        if (ImGui::Button("Cancel")) {
            confirm = {};
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(access   ? (share ? "Share shelf" : "Revoke access")
                          : submit ? "Submit"
                          : merge  ? "Merge locally"
                                   : "Take incoming")) {
            invoke(confirm);
            confirm = {};
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::Separator();
    if (busy())
        ImGui::TextDisabled("Reading workspace...");
    else if (!message.empty()) {
        if (outcome == std::string_view("failed") || outcome == std::string_view("offline"))
            ImGui::TextColored(ui::changeColors.conflict, "%s", message.c_str());
        else
            ImGui::TextUnformatted(message.c_str());
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s", message.c_str());
    } else if (online())
        ImGui::TextDisabled(
            "Connected    %s    Published revision %lld", f.service.c_str(), (long long)view.head);
    else
        ImGui::TextDisabled("Offline    Changes stay in this workspace until submission");
    ImGui::End();
}
#endif
} // namespace editor
