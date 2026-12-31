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
#include <span>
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
Level InspectLedger(const std::string& path);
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
// Inclusive, signed page bounds. Coverage is a read optimization only.
// Unindexed regions require exact scans. A digest says nothing about
// generations, tombstones, lease fences or asset versions.
struct Region {
    Scope min, max;
    bool operator==(const Region&) const = default;
};
struct Summary {
    Region bounds;
    std::string digest;
    uint32_t format{1};
    bool operator==(const Summary&) const = default;
};
struct Coverage {
    int64_t at{};
    std::vector<Summary> covered;
    std::vector<Region> unindexed;
    bool operator==(const Coverage&) const = default;
};
// Calculate the same content digest from a COMPLETE exact scan of an
// aligned square. The caller must know the entire region at one snapshot.
Summary Summarize(const Level&, Region, std::span<const Version>);
void ValidateCoverage(Region requested, const Coverage&);

// Exact object sizes let readers pack adjacent requests without loading
// page bodies or assuming that all pages are at the 8 MiB maximum.
struct PageEntry {
    Version version;
    uint32_t bytes{};
};
struct PageRange {
    uint32_t first{}, count{}, bytes{};
    bool operator==(const PageRange&) const = default;
};
struct PageManifest {
    Level level;
    int64_t at{};
    std::vector<PageEntry> entries;
    std::vector<PageRange> ranges;
};
struct PageBytes {
    Version version;
    std::string body;
};
PageManifest PlanPageReads(const Level&,
                           std::span<const Scope> requested,
                           int64_t snapshot,
                           std::vector<PageEntry> entries,
                           uint32_t budget = 32u << 20);

struct Record {
    Version version;
    Page nodes;
};
struct Edit {
    Version before;
    int64_t snapshot{};
    Page desired; // Empty removes the page. History retains the tombstone.
    int64_t fence{};
    bool operator==(const Edit&) const = default;
};
struct Change {
    Level level;
    std::string workspace, attempt, description;
    std::vector<Edit> edits;
    std::vector<Version> guards;
    // Opt in per immutable attempt. The description records the author's goal.
    bool light{};
    bool operator==(const Change&) const = default;
};
// An empty recipient is the owner's private entry. Each explicit grant
// contributes another row visible only to the two parties.
struct ShelfLink {
    std::string owner, attempt, recipient;
    auto operator<=>(const ShelfLink&) const = default;
};
inline constexpr size_t ShelfListLimit = 256;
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
std::string NewAttempt();
std::string ObjectDigest(const std::string& bytes);
Scope RootScope(const Level&, const Node&);
std::string EncodePage(const Level&, Scope, Page);
Page DecodePage(const Level&, Scope, const std::string&);

struct Fence {
    Scope scope;
    int64_t fence{};
};
struct Lease {
    Scope scope;
    std::string workspace, reason;
    bool exclusive{};
    int64_t fence{}, expires{};
};
struct Reservation {
    std::string workspace, attempt, reason;
    std::vector<Scope> pages;
    bool exclusive{};
    int ttl{};
};
struct Grant {
    bool granted{};
    std::vector<Lease> leases;
};
struct Hint {
    Scope scope;
    int64_t snapshot{};
    auto operator<=>(const Hint&) const = default;
};
struct Interest {
    std::string workspace;
    std::vector<Hint> hints;
    std::vector<std::string> extra;
};
enum class Availability { Unknown, Available, Missing, Retired };
struct AssetState {
    std::string guid, version;
    Availability availability{};
    bool operator==(const AssetState&) const = default;
};
// Local, read-only view of the same committed registry metadata and artifact
// tokens used by reconcile(). Stored paths are untrusted metadata. Clients
// must restrict previews to their own project content.
struct RegistryAsset {
    AssetState state;
    std::string path, kind;
    int64_t size{}, mtime{};
    bool operator==(const RegistryAsset&) const = default;
};
std::string RegistryProjectGuid(const std::string& root);
std::vector<RegistryAsset> ReadRegistryAssets(const std::string& root,
                                              const std::string& project,
                                              const std::vector<std::string>& ids);
struct Event {
    AssetState state;
    std::string previous;
    std::vector<Hint> affected;
};
struct Batch {
    std::string cursor;
    bool baseline{}, reset{};
    std::vector<Event> events;
};
enum class Policy { Notify, Refresh, Ignore };
struct Notice {
    int64_t id{};
    Policy policy{};
    Event event;
};

struct ContentDelta {
    std::vector<Version> changed;
    uint64_t matched{}, scanned{};
};
class Repository {
  public:
    virtual ~Repository() = default;
    virtual const Level& identity() const = 0;
    virtual int64_t head() const = 0;
    virtual Record read(Scope, int64_t snapshot) const = 0;
    virtual PageManifest manifest(const std::vector<Scope>& pages, int64_t snapshot) const = 0;
    virtual std::vector<PageBytes> readBytes(const std::vector<Scope>& pages,
                                             int64_t snapshot) const = 0;
    std::vector<Record> readBatch(const std::vector<Scope>& pages, int64_t snapshot) const;
    std::vector<Record> readRange(const PageManifest&, size_t rangeIndex) const;
    // Versions at 'to' whose CONTENT differs from 'from', including
    // removals. Never use this to advance base versions for publication.
    ContentDelta compareContent(Region, int64_t from, int64_t to) const;
    virtual Coverage coverage(Region, int64_t snapshot) const = 0;
    virtual std::vector<Version> scan(Scope min, Scope max, int64_t snapshot) const = 0;
    virtual std::vector<Commit> history(int64_t after,
                                        int64_t through,
                                        std::optional<Scope> page = {}) const = 0;
    virtual Receipt prepare(const Change&) const = 0;
    virtual Receipt submit(const Change&) = 0;
    virtual std::optional<Receipt> lookup(const std::string& workspace,
                                          const std::string& attempt) const = 0;
    virtual Grant reserve(Reservation request) = 0;
    virtual std::vector<Lease> renew(const std::string& workspace,
                                     const std::vector<Fence>&,
                                     int ttl) = 0;
    virtual void release(const std::string& workspace, const std::vector<Fence>&) = 0;
    virtual std::vector<Lease> leases(Scope min, Scope max) const = 0;
    virtual Batch watch(Interest interest, const std::string& cursor) const = 0;
    virtual void shelve(const Change&) = 0;
    // The viewer is always the authenticated workspace. An explicit
    // different owner requires a grant for this exact immutable shelf.
    virtual Change shelf(const std::string& viewer,
                         const std::string& attempt,
                         const std::string& owner = {}) const = 0;
    // Only the owner or an explicit shelf recipient may read the pinned conflict.
    virtual Receipt shelfConflict(const std::string& viewer,
                                  const std::string& owner,
                                  const std::string& attempt) const = 0;
    virtual std::vector<ShelfLink> shelves(const std::string& viewer,
                                           const ShelfLink& after = {}) const = 0;
    virtual void shareShelf(const std::string& owner,
                            const std::string& attempt,
                            const std::string& recipient,
                            bool grant) = 0;
};

class Ledger final : public Repository {
  public:
    enum class Access { CreateOrOpen, Inspect };
    // Inspection opens an existing ledger read-only and never runs schema setup.
    Ledger(std::string path, Level level);
    Ledger(std::string path, Level level, Access access);
    ~Ledger() override;
    // Explicit, persistent service option for ledgers on a local disk.
    void enableWriteAheadLog();

    const Level& identity() const override;
    int64_t head() const override;
    Record read(Scope, int64_t snapshot) const override;
    PageManifest manifest(const std::vector<Scope>& pages, int64_t snapshot) const override;
    std::vector<PageBytes> readBytes(const std::vector<Scope>& pages,
                                     int64_t snapshot) const override;
    // Explicit, local maintenance off the client request path. Publishing a
    // summary for an older revision cannot affect any other snapshot.
    Summary indexRegion(Region, int64_t snapshot);
    Coverage coverage(Region, int64_t snapshot) const override;
    std::vector<Version> scan(Scope min, Scope max, int64_t snapshot) const override;
    std::vector<Commit> history(int64_t after,
                                int64_t through,
                                std::optional<Scope> page = {}) const override;
    Receipt prepare(const Change&) const override;
    Receipt submit(const Change&) override;
    std::optional<Receipt> lookup(const std::string& workspace,
                                  const std::string& attempt) const override;
    Grant reserve(Reservation request) override;
    std::vector<Lease> renew(const std::string& workspace,
                             const std::vector<Fence>&,
                             int ttl) override;
    void release(const std::string& workspace, const std::vector<Fence>&) override;
    std::vector<Lease> leases(Scope min, Scope max) const override;
    Batch watch(Interest interest, const std::string& cursor) const override;
    void shelve(const Change&) override;
    Change shelf(const std::string& viewer,
                 const std::string& attempt,
                 const std::string& owner = {}) const override;
    Receipt shelfConflict(const std::string& viewer,
                          const std::string& owner,
                          const std::string& attempt) const override;
    std::vector<ShelfLink> shelves(const std::string& viewer,
                                   const ShelfLink& after = {}) const override;
    void shareShelf(const std::string& owner,
                    const std::string& attempt,
                    const std::string& recipient,
                    bool grant) override;

    // Trusted local maintenance only. Clients cannot inject registry events.
    void observe(const std::vector<AssetState>& settled);
    void reconcile(const std::string& projectRoot);
    void revoke(Fence, const std::string& reason);
    void authorize(const std::string& workspace, const std::string& credential);
    void deauthorize(const std::string& workspace);
    bool authorized(const std::string& workspace, const std::string& credential) const;

  private:
    struct Store;
    std::unique_ptr<Store> db;
};

// A commit guard for a reviewed group. The preview holds no copies of
// the page bodies. Recheck every row inside the final write transaction.
struct PageReview {
    Version version;
    int64_t snapshot{};
    std::string workingDigest;
    size_t beforeCount{}, afterCount{};
    bool changed{};
    bool operator==(const PageReview&) const = default;
};
struct Local {
    PageReview review() const;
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
// Blocked comparisons pin the local variants before fetching the incoming
// snapshot. If the transfer is interrupted, retry the same attempt.
struct Comparison {
    size_t pages{};
    uint64_t bytes{};
    bool incomplete{};
    bool wholeGroup() const {
        return !incomplete && bytes <= (32u << 20);
    }
};
struct MergePlan {
    std::vector<Write> edits;
    std::string node, reason;
    bool ready() const {
        return reason.empty() && !edits.empty();
    }
};
// Preview the complete group against the recorded working copy. A proposal
// is never published here. The ledger validates current ownership on submit.
MergePlan ReviewMerge(const Level& level, std::span<const Conflict> review);
enum class Resolution { KeepLocal, TakeIncoming, Manual, Merge };

// The workspace owns its own database. Only sync, submit and reconciliation
// contact a ledger. A missing read is a cold page, never an empty page.
class Workspace {
  public:
    enum class Access { CreateOrOpen, Inspect, Update };
    Workspace(std::string path, Level level, std::string id, Access access = Access::CreateOrOpen);
    ~Workspace();
    // A same-connection change detector for editor views. Never a ledger revision.
    int64_t externalRevision() const;
    std::optional<Receipt> receipt(const std::string& attempt) const;
    std::optional<Local> read(Scope) const;
    std::optional<Local> incoming(Scope) const;
    std::vector<Scope> pages() const;
    std::vector<Scope> changedPages() const;
    void sync(const Repository&,
              std::vector<Scope>,
              int64_t snapshot,
              uint32_t rangeBytes = 32u << 20);
    void edit(std::vector<Write>);
    // Roots use world metres. Moving one across a page boundary transfers
    // its complete subtree. Children retain parent-local coordinates.
    // The destination must already be cached. Return the new owning page.
    Scope setPosition(const Local& reviewed,
                      const std::string& node,
                      std::array<double, 3> position);
    // All pages connected by applied undo groups, ordered by scope.
    std::vector<Scope> linkedPages(Scope page) const;
    std::vector<PageReview> reviewGroup(Scope page) const;
    bool canUndo() const;
    bool canRedo() const;
    bool undo();
    bool redo();
    // Supply reviewed pages in scope-list order to reject stale values under
    // the same writer lock as the local commit.
    Change freeze(std::string attempt,
                  std::string description,
                  std::vector<Scope> scopes,
                  std::vector<Fence> fences = {},
                  std::span<const PageReview> reviewed = {},
                  bool light = false);
    std::string credential() const;
    Batch poll(const Repository&, Interest, Policy);
    std::vector<Notice> notices() const;
    void dismiss(int64_t notice);
    // Fetch any missing historical bases and replay a shelf as one ordinary
    // working edit. Never copy the author's lease or submit on their behalf.
    void applyShelf(const Repository&,
                    const std::string& owner,
                    const std::string& attempt,
                    const Change* reviewed = nullptr,
                    uint32_t rangeBytes = 32u << 20);
    Change frozen(const std::string& attempt) const;
    std::vector<std::string> pending() const;
    // Replaying the same frozen change after a lost reply is safe.
    Receipt submit(Repository&, const std::string& attempt);
    Comparison comparison(const std::string& attempt) const;
    Conflict conflict(const std::string& attempt, Scope page) const;
    // Bounded convenience for automatic merging. Use conflict() for large groups.
    std::vector<Conflict> conflicts(const std::string& attempt) const;
    // Resolve the complete blocked change against the reviewed snapshot.
    // The old attempt remains immutable. Publish with a fresh attempt.
    void resolve(const std::string& attempt, Resolution choice, std::vector<Write> manual = {});

  private:
    struct Store;
    std::unique_ptr<Store> db;
};

} // namespace tour::authoring
