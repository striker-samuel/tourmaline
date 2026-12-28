// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Opt-in authoring data for a single Level. No editor globals, sockets,
// runtime handles or lookups by filename. See docs/world_repository.md.
#include <array>
#include <compare>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace tour::authoring {

// The caller resolves the complete GUID pair to a WorldId through its project.
// Opening a database with a different mapping is an error.
struct Level {
    std::string project, level;
    uint64_t world{};
    bool operator==(const Level&) const = default;
};
struct WorkspaceInfo {
    Level level;
    std::string id;
};
// Read metadata without creating a database or opening it for writing.
WorkspaceInfo InspectWorkspace(const std::string& path);

struct Scope {
    int64_t x{}, z{};
    auto operator<=>(const Scope&) const = default;
};

// Version 1 accepts transform and shallow placement nodes. Root translation
// is in world metres. Descendants stay in their parent's page. An empty
// parent means root, an empty asset means a plain transform.
struct Node {
    std::string id, parent, asset, name;
    std::array<double, 3> position{};
    std::array<double, 4> rotation{0, 0, 0, 1};
    std::array<double, 3> scale{1, 1, 1};
    bool operator==(const Node&) const = default;
};
using Page = std::vector<Node>;
struct Version {
    Scope scope;
    int64_t generation{}, changedAt{};
    std::string digest;
    bool operator==(const Version&) const = default;
};
struct Record {
    Version version;
    Page nodes;
};
struct Edit {
    Version before;
    int64_t snapshot{};
    Page desired; // Empty removes the page. History retains the tombstone.
};
struct Change {
    Level level;
    std::string workspace, attempt, description;
    std::vector<Edit> edits;
    std::vector<Version> guards;
};
enum class Status { Ready, Published, Unchanged, Blocked };
struct Issue {
    Version current;
    std::string reason;
};
struct Receipt {
    Status status{};
    int64_t revision{};
    std::vector<Version> versions;
    std::vector<Issue> issues;
    bool published() const {
        return status == Status::Published || status == Status::Unchanged;
    }
};
struct Commit {
    int64_t revision{};
    std::string workspace, attempt, description;
    std::vector<Version> versions;
};

// Canonical authoring interchange. Invalid input throws, including an
// unresolved local parent, a foreign root, duplicate ID or unknown schema.
Scope RootScope(const Level&, const Node&);
std::string EncodePage(const Level&, Scope, Page);
Page DecodePage(const Level&, Scope, const std::string&);

class Ledger {
  public:
    Ledger(std::string path, Level level);
    ~Ledger();
    const Level& identity() const;
    int64_t head() const;
    Record read(Scope, int64_t snapshot) const;
    std::vector<Version> scan(Scope min, Scope max, int64_t snapshot) const;
    std::vector<Commit> history(int64_t after, int64_t through) const;
    Receipt prepare(const Change&) const;
    Receipt submit(const Change&);
    std::optional<Receipt> lookup(const std::string& workspace, const std::string& attempt) const;

  private:
    struct Store;
    std::unique_ptr<Store> db;
};

struct Local {
    int64_t snapshot{};
    Record base;
    Page working;
    bool dirty() const {
        return working != base.nodes;
    }
};
struct Write {
    Scope scope;
    Page nodes;
};
struct Conflict {
    Record base;
    Page frozen;
    Record incoming;
    Page working;
};
enum class Resolution { KeepLocal, TakeIncoming, Manual };

// The workspace owns its own database. Only sync, submit and reconciliation
// contact a ledger. A missing read is a cold page, never an empty page.
class Workspace {
  public:
    Workspace(std::string path, Level level, std::string id);
    ~Workspace();
    std::optional<Local> read(Scope) const;
    std::optional<Local> incoming(Scope) const;
    std::vector<Scope> pages() const;
    void sync(const Ledger&, std::vector<Scope>, int64_t snapshot);
    void edit(std::vector<Write>);
    bool undo();
    bool redo();
    Change freeze(std::string attempt, std::string description, std::vector<Scope> scopes);
    Change frozen(const std::string& attempt) const;
    std::vector<std::string> pending() const;
    // Replaying the same frozen change after a lost reply is safe.
    Receipt submit(Ledger&, const std::string& attempt);
    std::vector<Conflict> conflicts(const std::string& attempt) const;
    // Resolve the complete blocked change against the reviewed snapshot.
    // The old attempt remains immutable. Publish with a fresh attempt.
    void resolve(const std::string& attempt, Resolution choice, std::vector<Write> manual = {});

  private:
    struct Store;
    std::unique_ptr<Store> db;
};

} // namespace tour::authoring
