// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Protobuf is an authoring tool dependency only. Level identity is anchored
// by the ledger, and every user operation is scoped to its enrolled workspace.
#include "rpc.h"
#include "local.pb.h"
#include <limits>
#include <stdexcept>
#include <utility>
namespace tour::authoring::ipc {
namespace {
namespace wire = ::tourmaline::repository::v1;
using Request = wire::LocalRequest;
using Reply = wire::LocalReply;
void require(bool ok, const char* why = "Invalid Level request") {
    if (!ok)
        throw std::runtime_error(why);
}
int64_t number(uint64_t n) {
    require(n <= INT64_MAX, "Counter outside supported range");
    return static_cast<int64_t>(n);
}
int duration(uint32_t seconds) {
    require(seconds > 0 && seconds <= 3600, "Invalid lease duration");
    return static_cast<int>(seconds);
}
constexpr std::string_view Hex = "0123456789abcdef";
std::string bytes(const std::string& text, size_t size = 16) {
    require(text.size() == 2 * size, "Invalid identity length");
    std::string result(size, '\0');
    for (size_t i = 0; i < size; i++) {
        auto hi = Hex.find(text[2 * i]), lo = Hex.find(text[2 * i + 1]);
        require(hi != Hex.npos && lo != Hex.npos, "Invalid identity");
        result[i] = char(hi * 16 + lo);
    }
    return result;
}
std::string hex(const std::string& binary, size_t size = 16) {
    require(binary.size() == size, "Invalid binary identifier");
    std::string result;
    result.reserve(size * 2);
    for (unsigned char b : binary) {
        result += Hex[b >> 4];
        result += Hex[b & 15];
    }
    return result;
}
void put(wire::LocalShelfLink* p, const ShelfLink& row) {
    if (row == ShelfLink{})
        return;
    p->set_owner(bytes(row.owner));
    p->set_attempt(bytes(row.attempt));
    if (!row.recipient.empty())
        p->set_recipient(bytes(row.recipient));
}
ShelfLink get(const wire::LocalShelfLink& row) {
    if (row.owner().empty() && row.attempt().empty() && row.recipient().empty())
        return {};
    return {
        hex(row.owner()), hex(row.attempt()), row.recipient().empty() ? "" : hex(row.recipient())};
}
void put(wire::Page* page, Scope s) {
    page->set_x(s.x);
    page->set_z(s.z);
}
Scope get(const wire::Page& p) {
    return {p.x(), p.z()};
}
void put(wire::Region* r, Scope low, Scope high) {
    put(r->mutable_minimum(), low);
    put(r->mutable_maximum(), high);
}
void check(const wire::Region& r) {
    require(r.has_minimum() && r.has_maximum());
}
void put(wire::Scope* p, Scope s) {
    put(p->mutable_page(), s);
}
Scope get(const wire::Scope& p) {
    require(p.has_page(), "Expected a page");
    return get(p.page());
}
bool exclusive(wire::Mode mode) {
    require(mode == wire::ADVISORY || mode == wire::EXCLUSIVE, "Unknown lease mode");
    return mode == wire::EXCLUSIVE;
}

struct Codec {
    Level level;
    std::string who;
    void putLevel(wire::Level* l) const {
        l->set_project_guid(bytes(level.project));
        l->set_level_guid(bytes(level.level));
    }
    void verify(const wire::Level& l) const {
        require(l.project_guid() == bytes(level.project) && l.level_guid() == bytes(level.level),
                "Foreign Level");
    }
    void snapshot(wire::Snapshot* p, int64_t n) const {
        putLevel(p->mutable_level());
        p->set_revision(n);
    }
    int64_t snapshot(const wire::Snapshot& p) const {
        verify(p.level());
        return number(p.revision());
    }
    void hint(wire::VersionHint* p, Hint h) const {
        snapshot(p->mutable_snapshot(), h.snapshot);
        put(p->mutable_scope(), h.scope);
    }
    Hint hint(const wire::VersionHint& h) const {
        return {get(h.scope()), snapshot(h.snapshot())};
    }
    void attempt(wire::Attempt* p, const std::string& id) const {
        putLevel(p->mutable_level());
        p->set_workspace(bytes(who));
        p->set_request_id(bytes(id));
    }
    std::string attempt(const wire::Attempt& p) const {
        verify(p.level());
        require(hex(p.workspace()) == who, "Foreign workspace");
        return hex(p.request_id());
    }
    void version(wire::Version* p, const Version& v) const {
        put(p->mutable_scope(), v.scope);
        p->set_generation(v.generation);
        p->set_changed_at(v.changedAt);
        if (!v.digest.empty()) {
            putLevel(p->mutable_content()->mutable_level());
            p->mutable_content()->set_digest(bytes(v.digest, 32));
        } else if (v.generation)
            p->mutable_deleted();
        else
            p->mutable_absent();
    }
    Version version(const wire::Version& v) const {
        Version result{get(v.scope()), number(v.generation()), number(v.changed_at()), {}};
        if (v.has_content()) {
            require(result.generation && result.changedAt);
            verify(v.content().level());
            result.digest = hex(v.content().digest(), 32);
        } else
            require((v.has_deleted() && result.generation && result.changedAt) ||
                        (v.has_absent() && !result.generation && !result.changedAt),
                    "Bad page version");
        return result;
    }
    std::vector<Version> versions(const auto& rows) const {
        std::vector<Version> result;
        for (const auto& item : rows)
            result.push_back(version(item));
        return result;
    }
    void change(wire::LocalChange* out, const Change& c) const {
        require(c.level == level && c.workspace == who, "Foreign change");
        out->set_light(c.light);
        auto* p = out->mutable_change();
        attempt(p->mutable_attempt(), c.attempt);
        p->set_changelist_id(bytes(c.attempt));
        p->set_description(c.description);
        for (const auto& e : c.edits) {
            auto* edit = p->add_edits();
            snapshot(edit->mutable_base(), e.snapshot);
            version(edit->mutable_before(), e.before);
            if (e.fence)
                edit->set_fence(e.fence);
            if (e.desired.empty()) {
                edit->mutable_remove();
                out->add_bodies("");
            } else {
                auto data = EncodePage(level, e.before.scope, e.desired);
                auto* ref = edit->mutable_replacement();
                putLevel(ref->mutable_level());
                ref->set_size(data.size());
                ref->set_digest(bytes(ObjectDigest(data), 32));
                out->add_bodies(std::move(data));
            }
        }
        for (const auto& g : c.guards)
            version(p->add_read_guards(), g);
    }
    Change change(const wire::LocalChange& frame) const {
        const auto& c = frame.change();
        require(c.edits_size() == frame.bodies_size() && c.edits_size() <= 1024 &&
                c.read_guards_size() <= 1024 && c.changelist_id() == c.attempt().request_id());
        Change result{level,
                      who,
                      attempt(c.attempt()),
                      c.description(),
                      {},
                      versions(c.read_guards()),
                      frame.light()};
        for (int i = 0; i < c.edits_size(); i++) {
            const auto& item = c.edits(i);
            const auto& data = frame.bodies(i);
            Edit e{version(item.before()), snapshot(item.base()), {}, number(item.fence())};
            require(!item.has_fence() || e.fence > 0, "Invalid fence");
            if (item.has_replacement()) {
                const auto& ref = item.replacement();
                verify(ref.level());
                require(ref.size() == data.size() && hex(ref.digest(), 32) == ObjectDigest(data),
                        "Corrupt edit");
                e.desired = DecodePage(level, e.before.scope, data);
                require(!e.desired.empty(), "Use an explicit removal");
            } else
                require(item.has_remove() && data.empty(), "Missing edit payload");
            result.edits.push_back(std::move(e));
        }
        return result;
    }
    void receipt(wire::Result* p, const Receipt& r) const {
        switch (r.status) {
        case Status::Published:
            p->set_status(wire::Result::PUBLISHED);
            break;
        case Status::Blocked:
            p->set_status(wire::Result::BLOCKED);
            break;
        case Status::Ready:
            p->set_status(wire::Result::READY);
            break;
        case Status::Unchanged:
            p->set_status(wire::Result::UNCHANGED);
            break;
        }
        snapshot(p->mutable_at(), r.revision);
        for (auto& v : r.versions)
            version(p->add_versions(), v);
        for (auto& i : r.issues) {
            auto* issue = p->add_issues();
            put(issue->mutable_scope(), i.current.scope);
            version(issue->mutable_current(), i.current);
            issue->set_reason(i.reason);
        }
    }
    Receipt receipt(const wire::Result& p) const {
        Receipt r;
        switch (p.status()) {
        case wire::Result::PUBLISHED:
            r.status = Status::Published;
            break;
        case wire::Result::BLOCKED:
            r.status = Status::Blocked;
            break;
        case wire::Result::READY:
            r.status = Status::Ready;
            break;
        case wire::Result::UNCHANGED:
            r.status = Status::Unchanged;
            break;
        default:
            throw std::runtime_error("Invalid service outcome");
        }
        r.revision = snapshot(p.at());
        r.versions = versions(p.versions());
        for (auto& i : p.issues())
            r.issues.push_back({version(i.current()), i.reason()});
        return r;
    }
    void grant(wire::LocalGrant* p, const Grant& g) const {
        p->set_granted(g.granted);
        for (const auto& l : g.leases) {
            auto* dst = p->add_leases();
            putLevel(dst->mutable_level());
            dst->set_workspace(bytes(l.workspace));
            put(dst->mutable_scope(), l.scope);
            dst->set_mode(l.exclusive ? wire::EXCLUSIVE : wire::ADVISORY);
            dst->set_fence(l.fence);
            dst->set_expires_unix_ms(l.expires);
            dst->set_reason(l.reason);
        }
    }
    Grant grant(const wire::LocalGrant& p) const {
        Grant g{p.granted()};
        for (auto& l : p.leases()) {
            verify(l.level());
            g.leases.push_back({get(l.scope()),
                                hex(l.workspace()),
                                l.reason(),
                                exclusive(l.mode()),
                                number(l.fence()),
                                l.expires_unix_ms()});
        }
        return g;
    }
    void tokens(wire::LocalAmend* p, const std::vector<Fence>& list, int ttl) const {
        p->set_ttl_seconds(ttl);
        for (auto& f : list) {
            auto* entry = p->add_tokens();
            putLevel(entry->mutable_level());
            entry->set_workspace(bytes(who));
            put(entry->mutable_scope(), f.scope);
            entry->set_fence(f.fence);
        }
    }
    std::vector<Fence> tokens(const wire::LocalAmend& p) const {
        require(p.tokens_size() <= 1024);
        std::vector<Fence> out;
        for (auto& token : p.tokens()) {
            verify(token.level());
            require(hex(token.workspace()) == who, "Foreign lease");
            out.push_back({get(token.scope()), number(token.fence())});
        }
        return out;
    }
    void batch(wire::LocalBatch* dst, const Batch& b) const {
        dst->set_cursor(b.cursor);
        dst->set_baseline(b.baseline);
        dst->set_reset(b.reset);
        for (auto& e : b.events) {
            auto* event = dst->add_events();
            auto* state = event->mutable_current();
            state->set_guid(bytes(e.state.guid));
            state->set_version(e.state.version);
            state->set_availability(
                static_cast<wire::AssetState::Availability>(e.state.availability));
            event->set_previous_version(e.previous);
            for (auto& h : e.affected)
                hint(event->add_affected(), h);
        }
    }
    Batch batch(const wire::LocalBatch& p) const {
        Batch out{p.cursor(), p.baseline(), p.reset()};
        for (auto& e : p.events()) {
            const auto& a = e.current();
            require(wire::AssetState::Availability_IsValid(a.availability()));
            Event event{{hex(a.guid()), a.version(), static_cast<Availability>(a.availability())},
                        e.previous_version()};
            for (auto& affected : e.affected())
                event.affected.push_back(hint(affected));
            out.events.push_back(std::move(event));
        }
        return out;
    }
};

Reply dispatch(Ledger& db, const std::string& registry, const Request& req) {
    Codec io{db.identity(), hex(req.workspace())};
    require(db.authorized(io.who, hex(req.credential(), 32)), "Workspace access denied");
    io.verify(req.level());
    require(io.level.world == req.world(), "World ID mismatch");
    Reply reply;
    switch (req.operation_case()) {
    case Request::kHead:
        io.snapshot(reply.mutable_head(), db.head());
        break;
    case Request::kRead: {
        auto h = io.hint(req.read());
        auto rows = db.readBytes({h.scope}, h.snapshot);
        io.version(reply.mutable_record()->mutable_version(), rows.front().version);
        reply.mutable_record()->set_body(std::move(rows.front().body));
        break;
    }
    case Request::kManifest:
    case Request::kBatch: {
        const auto& q = req.has_manifest() ? req.manifest() : req.batch();
        require(!q.regions_size() && q.exact_size() <= 1024 && !q.include_globals() &&
                !q.allow_summaries());
        std::vector<Scope> pages;
        for (auto& key : q.exact())
            pages.push_back(get(key));
        const auto at = io.snapshot(q.at());
        if (req.has_manifest()) {
            auto* index = reply.mutable_manifest();
            for (auto& row : db.manifest(pages, at).entries) {
                auto* v = index->add_versions();
                io.version(v, row.version);
                if (row.bytes)
                    v->mutable_content()->set_size(row.bytes);
            }
            break;
        }
        // The ledger already validated each canonical object digest. The
        // client decodes once at the destination, never on this service thread.
        for (auto& r : db.readBytes(pages, at)) {
            auto* record = reply.mutable_records()->add_pages();
            io.version(record->mutable_version(), r.version);
            record->set_body(std::move(r.body));
        }
        break;
    }
    case Request::kScan: {
        auto& q = req.scan();
        require(q.regions_size() == 1 && !q.exact_size() && !q.include_globals());
        auto& bounds = q.regions(0);
        check(bounds);
        if (q.allow_summaries()) {
            auto result =
                db.coverage({get(bounds.minimum()), get(bounds.maximum())}, io.snapshot(q.at()));
            auto* out = reply.mutable_coverage();
            io.snapshot(out->mutable_at(), result.at);
            for (auto& s : result.covered) {
                auto* item = out->add_covered();
                put(item->mutable_bounds(), s.bounds.min, s.bounds.max);
                item->set_format(s.format);
                item->set_content_digest(bytes(s.digest, 32));
            }
            for (auto& r : result.unindexed)
                put(out->add_unindexed(), r.min, r.max);
            break;
        }
        auto* scan = reply.mutable_scan();
        for (auto& row : db.scan(get(bounds.minimum()), get(bounds.maximum()), io.snapshot(q.at())))
            io.version(scan->add_versions(), row);
        break;
    }
    case Request::kHistory: {
        auto& q = req.history();
        std::optional<Scope> page;
        if (q.has_filter())
            page = get(q.filter());
        auto* history = reply.mutable_history();
        for (auto& row : db.history(number(q.after_revision()), io.snapshot(q.through()), page)) {
            auto* p = history->add_commits();
            io.snapshot(p->mutable_at(), row.revision);
            p->set_author(row.workspace);
            p->set_description(row.description);
            p->set_changelist_id(bytes(row.attempt));
            for (auto& v : row.versions)
                io.version(p->add_changed(), v);
        }
        break;
    }
    case Request::kLightPrepare:
    case Request::kLightSubmit: {
        const auto c =
            io.change(req.has_light_prepare() ? req.light_prepare() : req.light_submit());
        require(c.light, "Missing light mode");
        io.receipt(reply.mutable_receipt(), req.has_light_prepare() ? db.prepare(c) : db.submit(c));
        break;
    }
    case Request::kPrepare:
        require(!req.prepare().light());
        io.receipt(reply.mutable_receipt(), db.prepare(io.change(req.prepare())));
        break;
    case Request::kSubmit:
        require(!req.submit().light());
        io.receipt(reply.mutable_receipt(), db.submit(io.change(req.submit())));
        break;
    case Request::kLookup: {
        auto r = db.lookup(io.who, hex(req.lookup()));
        if (r)
            io.receipt(reply.mutable_receipt(), *r);
        else
            reply.mutable_receipt()->set_status(wire::Result::UNKNOWN_ATTEMPT);
        break;
    }
    case Request::kReserve: {
        auto& r = req.reserve();
        require(r.scopes_size() <= 1024);
        Reservation v{io.who,
                      io.attempt(r.attempt()),
                      r.reason(),
                      {},
                      exclusive(r.mode()),
                      duration(r.ttl_seconds())};
        for (auto& item : r.scopes())
            v.pages.push_back(get(item));
        io.grant(reply.mutable_grant(), db.reserve(std::move(v)));
        break;
    }
    case Request::kRenew: {
        auto& r = req.renew();
        io.grant(reply.mutable_grant(),
                 {true, db.renew(io.who, io.tokens(r), duration(r.ttl_seconds()))});
        break;
    }
    case Request::kRelease: {
        require(!req.release().ttl_seconds());
        db.release(io.who, io.tokens(req.release()));
        reply.set_ok(true);
        break;
    }
    case Request::kLeases: {
        auto& r = req.leases();
        check(r);
        io.grant(reply.mutable_grant(), {true, db.leases(get(r.minimum()), get(r.maximum()))});
        break;
    }
    case Request::kWatch: {
        const auto& q = req.watch();
        io.verify(q.level());
        require(q.hints_size() <= 256 && q.extra_asset_guids_size() <= 512 &&
                q.resume_cursor().size() <= 128);
        Interest interest{io.who};
        for (auto& h : q.hints())
            interest.hints.push_back(io.hint(h));
        for (auto& id : q.extra_asset_guids())
            interest.extra.push_back(hex(id));
        if (!registry.empty())
            db.reconcile(registry);
        io.batch(reply.mutable_batch(), db.watch(std::move(interest), q.resume_cursor()));
        break;
    }
    case Request::kShelve:
        db.shelve(io.change(req.shelve()));
        reply.set_ok(true);
        break;
    case Request::kShelf:
        io.change(reply.mutable_shelf(), db.shelf(io.who, hex(req.shelf())));
        break;
    case Request::kShelfConflict: {
        const auto& id = req.shelf_conflict();
        Codec owner{io.level, hex(id.workspace())};
        io.receipt(reply.mutable_receipt(), db.shelfConflict(io.who, owner.who, owner.attempt(id)));
        break;
    }
    case Request::kSharedShelf: {
        const auto& id = req.shared_shelf();
        Codec owner{io.level, hex(id.workspace())};
        const auto attempt = owner.attempt(id);
        owner.change(reply.mutable_shelf(), db.shelf(io.who, attempt, owner.who));
        break;
    }
    case Request::kShelves: {
        auto* list = reply.mutable_shelves();
        for (auto& row : db.shelves(io.who, get(req.shelves())))
            put(list->add_entries(), row);
        break;
    }
    case Request::kShareShelf: {
        const auto& acl = req.share_shelf();
        require(acl.has_grant());
        db.shareShelf(io.who, hex(acl.attempt()), hex(acl.recipient()), acl.grant());
        reply.set_ok(true);
        break;
    }
    default:
        throw std::runtime_error("Unsupported Level service request");
    }
    return reply;
}
struct Client final : Repository {
    std::string name;
    Codec io;
    std::string credential;
    Client(std::string endpoint, WorkspaceInfo info, std::string secret)
        : name(std::move(endpoint)), io{std::move(info.level), std::move(info.id)},
          credential(bytes(secret, 32)) {}
    void own(const std::string& who) const {
        require(io.who == who, "Foreign workspace");
    }
    Request start() const {
        Request r;
        io.putLevel(r.mutable_level());
        r.set_world(io.level.world);
        r.set_workspace(bytes(io.who));
        r.set_credential(credential);
        return r;
    }
    Reply call(const Request& r, Reply::ResultCase expected) const {
        Reply reply;
        require(reply.ParseFromString(Call(name, r.SerializeAsString())), "Corrupt reply");
        if (reply.has_error())
            throw std::runtime_error(reply.error());
        require(reply.result_case() == expected && (!reply.has_ok() || reply.ok()),
                "Unexpected reply type");
        return reply;
    }
    const Level& identity() const override {
        return io.level;
    }
    int64_t head() const override {
        auto q = start();
        q.mutable_head();
        return io.snapshot(call(q, Reply::kHead).head());
    }
    Record read(Scope s, int64_t at) const override {
        auto q = start();
        io.hint(q.mutable_read(), {s, at});
        auto response = call(q, Reply::kRecord);
        auto item = decode(*response.mutable_record(), s, at);
        Record result{std::move(item.version), {}};
        if (!item.body.empty())
            result.nodes = DecodePage(io.level, s, item.body);
        return result;
    }
    PageManifest manifest(const std::vector<Scope>& pages, int64_t at) const override {
        require(!pages.empty() && pages.size() <= 1024, "Invalid manifest size");
        auto q = start();
        auto* query = q.mutable_manifest();
        io.snapshot(query->mutable_at(), at);
        for (auto s : pages)
            put(query->add_exact(), s);
        auto response = call(q, Reply::kManifest);
        std::vector<PageEntry> entries;
        require(response.manifest().versions_size() == int(pages.size()), "Incomplete manifest");
        entries.reserve(pages.size());
        for (auto& v : response.manifest().versions()) {
            const auto size = v.has_content() ? v.content().size() : 0;
            require(size <= UINT32_MAX, "Oversized object");
            entries.push_back({io.version(v), uint32_t(size)});
        }
        return PlanPageReads(io.level, pages, at, std::move(entries));
    }
    std::vector<PageBytes> readBytes(const std::vector<Scope>& scopes, int64_t at) const override {
        require(!scopes.empty() && scopes.size() <= 1024, "Invalid fetch size");
        auto q = start();
        auto* query = q.mutable_batch();
        io.snapshot(query->mutable_at(), at);
        for (auto s : scopes)
            put(query->add_exact(), s);
        auto response = call(q, Reply::kRecords);
        std::vector<PageBytes> rows;
        require(response.records().pages_size() == int(scopes.size()), "Incomplete page batch");
        rows.reserve(scopes.size());
        for (auto& row : *response.mutable_records()->mutable_pages())
            rows.push_back(decode(row, scopes[rows.size()], at));
        return rows;
    }
    PageBytes decode(wire::LocalRecord& r, Scope s, int64_t at) const {
        PageBytes result{io.version(r.version()), {}};
        require(result.version.scope == s && result.version.changedAt <= at, "Wrong snapshot");
        if (!result.version.digest.empty()) {
            require(!r.body().empty() && r.body().size() <= (8u << 20) &&
                        result.version.digest == ObjectDigest(r.body()),
                    "Corrupt page reply");
            result.body = std::move(*r.mutable_body());
        } else
            require(r.body().empty(), "Unexpected page bytes");
        return result;
    }
    Coverage coverage(Region region, int64_t at) const override {
        auto q = start();
        auto* scan = q.mutable_scan();
        io.snapshot(scan->mutable_at(), at);
        put(scan->add_regions(), region.min, region.max);
        scan->set_allow_summaries(true);
        const auto response = call(q, Reply::kCoverage);
        const auto& data = response.coverage();
        require(io.snapshot(data.at()) == at && data.covered_size() <= 1024 &&
                data.unindexed_size() <= 4096);
        Coverage result{at, {}, {}};
        for (auto& row : data.covered()) {
            const auto& r = row.bounds();
            check(r);
            result.covered.push_back({{get(r.minimum()), get(r.maximum())},
                                      hex(row.content_digest(), 32),
                                      row.format()});
        }
        for (auto& r : data.unindexed()) {
            check(r);
            result.unindexed.push_back({get(r.minimum()), get(r.maximum())});
        }
        ValidateCoverage(region, result);
        return result;
    }
    std::vector<Version> scan(Scope low, Scope high, int64_t at) const override {
        auto q = start();
        io.snapshot(q.mutable_scan()->mutable_at(), at);
        put(q.mutable_scan()->add_regions(), low, high);
        return io.versions(call(q, Reply::kScan).scan().versions());
    }
    std::vector<Commit> history(int64_t after,
                                int64_t through,
                                std::optional<Scope> page) const override {
        auto q = start();
        if (page)
            put(q.mutable_history()->mutable_filter(), *page);
        io.snapshot(q.mutable_history()->mutable_through(), through);
        q.mutable_history()->set_after_revision(after);
        auto r = call(q, Reply::kHistory);
        std::vector<Commit> out;
        for (auto& c : r.history().commits())
            out.push_back({io.snapshot(c.at()),
                           c.author(),
                           hex(c.changelist_id()),
                           c.description(),
                           io.versions(c.changed())});
        return out;
    }
    Receipt prepare(const Change& c) const override {
        auto q = start();
        io.change(c.light ? q.mutable_light_prepare() : q.mutable_prepare(), c);
        return io.receipt(call(q, Reply::kReceipt).receipt());
    }
    Receipt submit(const Change& c) override {
        auto q = start();
        io.change(c.light ? q.mutable_light_submit() : q.mutable_submit(), c);
        return io.receipt(call(q, Reply::kReceipt).receipt());
    }
    std::optional<Receipt> lookup(const std::string& who, const std::string& id) const override {
        own(who);
        auto q = start();
        q.set_lookup(bytes(id));
        auto r = call(q, Reply::kReceipt);
        if (r.receipt().status() == wire::Result::UNKNOWN_ATTEMPT)
            return std::nullopt;
        return io.receipt(r.receipt());
    }
    Grant reserve(Reservation r) override {
        own(r.workspace);
        auto q = start();
        auto* p = q.mutable_reserve();
        io.attempt(p->mutable_attempt(), r.attempt);
        p->set_reason(r.reason);
        p->set_mode(r.exclusive ? wire::EXCLUSIVE : wire::ADVISORY);
        p->set_ttl_seconds(r.ttl);
        for (auto& s : r.pages)
            put(p->add_scopes(), s);
        return io.grant(call(q, Reply::kGrant).grant());
    }
    std::vector<Lease> renew(const std::string& who,
                             const std::vector<Fence>& list,
                             int ttl) override {
        own(who);
        auto q = start();
        io.tokens(q.mutable_renew(), list, ttl);
        return io.grant(call(q, Reply::kGrant).grant()).leases;
    }
    void release(const std::string& who, const std::vector<Fence>& list) override {
        own(who);
        auto q = start();
        io.tokens(q.mutable_release(), list, 0);
        call(q, Reply::kOk);
    }
    std::vector<Lease> leases(Scope low, Scope high) const override {
        auto q = start();
        put(q.mutable_leases(), low, high);
        return io.grant(call(q, Reply::kGrant).grant()).leases;
    }
    Batch watch(Interest interest, const std::string& cursor) const override {
        own(interest.workspace);
        auto q = start();
        auto* w = q.mutable_watch();
        io.putLevel(w->mutable_level());
        w->set_resume_cursor(cursor);
        for (auto& h : interest.hints)
            io.hint(w->add_hints(), h);
        for (auto& id : interest.extra)
            w->add_extra_asset_guids(bytes(id));
        return io.batch(call(q, Reply::kBatch).batch());
    }
    void shelve(const Change& c) override {
        auto q = start();
        io.change(q.mutable_shelve(), c);
        call(q, Reply::kOk);
    }
    Change shelf(const std::string& who,
                 const std::string& attempt,
                 const std::string& origin) const override {
        own(who);
        auto q = start();
        Codec owner{io.level, origin.empty() ? io.who : origin};
        if (owner.who == io.who)
            q.set_shelf(bytes(attempt));
        else
            owner.attempt(q.mutable_shared_shelf(), attempt);
        auto change = owner.change(call(q, Reply::kShelf).shelf());
        require(change.attempt == attempt, "Unexpected shelf");
        return change;
    }
    Receipt shelfConflict(const std::string& viewer,
                          const std::string& owner,
                          const std::string& attempt) const override {
        own(viewer);
        auto q = start();
        Codec{io.level, owner}.attempt(q.mutable_shelf_conflict(), attempt);
        return io.receipt(call(q, Reply::kReceipt).receipt());
    }
    std::vector<ShelfLink> shelves(const std::string& who, const ShelfLink& after) const override {
        own(who);
        auto q = start();
        put(q.mutable_shelves(), after);
        auto reply = call(q, Reply::kShelves);
        require(reply.shelves().entries_size() <= int(ShelfListLimit));
        std::vector<ShelfLink> result;
        for (auto& row : reply.shelves().entries()) {
            auto entry = get(row);
            require((entry.owner == who || entry.recipient == who) &&
                        (result.empty() ? after : result.back()) < entry,
                    "Invalid shelf list");
            result.push_back(std::move(entry));
        }
        return result;
    }
    void shareShelf(const std::string& owner,
                    const std::string& attempt,
                    const std::string& recipient,
                    bool grant) override {
        own(owner);
        auto q = start();
        auto* acl = q.mutable_share_shelf();
        acl->set_attempt(bytes(attempt));
        acl->set_recipient(bytes(recipient));
        acl->set_grant(grant);
        call(q, Reply::kOk);
    }
};
} // namespace
std::unique_ptr<Repository> Connect(std::string name, WorkspaceInfo info, std::string credential) {
    return std::make_unique<Client>(std::move(name), std::move(info), std::move(credential));
}
void Serve(const std::string& name, Ledger& ledger, const std::string& registry) {
    if (!registry.empty())
        ledger.reconcile(registry);
    Listen(name, [&](const std::string& data) {
        try {
            Request req;
            require(req.ParseFromString(data), "Malformed request");
            auto reply = dispatch(ledger, registry, req);
            require(reply.ByteSizeLong() <= (48u << 20), "Narrow the requested range");
            return reply.SerializeAsString();
        } catch (const std::exception& e) {
            Reply failure;
            failure.set_error(e.what());
            return failure.SerializeAsString();
        }
    });
}
} // namespace tour::authoring::ipc
