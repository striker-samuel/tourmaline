// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "world_repository.h"
#include <nlohmann/json.hpp>

namespace tour::authoring {
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Level, project, level, world)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Scope, x, z)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Region, min, max)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Summary, bounds, digest, format)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Coverage, at, covered, unindexed)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Node, id, parent, asset, name, position, rotation, scale)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Version, scope, generation, changedAt, digest)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(ContentDelta, changed, matched, scanned)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(PageEntry, version, bytes)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(PageRange, first, count, bytes)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(PageManifest, level, at, entries, ranges)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Record, version, nodes)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Edit, before, snapshot, desired, fence)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(ShelfLink, owner, attempt, recipient)
// Leaving the default absent preserves the canonical bytes of frozen attempts,
// private shelves and ledger receipts, including retries after an upgrade.
inline void to_json(nlohmann::json& j, const Change& c) {
    j = {{"level", c.level},
         {"workspace", c.workspace},
         {"attempt", c.attempt},
         {"description", c.description},
         {"edits", c.edits},
         {"guards", c.guards}};
    if (c.light)
        j["light"] = true;
}
inline void from_json(const nlohmann::json& j, Change& c) {
    j.at("level").get_to(c.level);
    j.at("workspace").get_to(c.workspace);
    j.at("attempt").get_to(c.attempt);
    j.at("description").get_to(c.description);
    j.at("edits").get_to(c.edits);
    j.at("guards").get_to(c.guards);
    c.light = j.value("light", false);
}
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Issue, current, reason)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Receipt, status, revision, versions, issues)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Local, snapshot, base, working)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Write, scope, nodes)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Comparison, pages, bytes, incomplete)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Conflict, base, frozen, incoming, working)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(WorkspaceInfo, level, id)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Commit, revision, workspace, attempt, description, versions)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Fence, scope, fence)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Lease, scope, workspace, reason, exclusive, fence, expires)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Reservation, workspace, attempt, reason, pages, exclusive, ttl)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Grant, granted, leases)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Hint, scope, snapshot)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Interest, workspace, hints, extra)
NLOHMANN_JSON_SERIALIZE_ENUM(Availability,
                             {{Availability::Unknown, "unknown"},
                              {Availability::Available, "available"},
                              {Availability::Missing, "missing"},
                              {Availability::Retired, "retired"}})
NLOHMANN_JSON_SERIALIZE_ENUM(Policy,
                             {{Policy::Notify, "notify"},
                              {Policy::Refresh, "refresh"},
                              {Policy::Ignore, "ignore"}})
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(AssetState, guid, version, availability)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Event, state, previous, affected)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Batch, cursor, baseline, reset, events)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Notice, id, policy, event)
} // namespace tour::authoring
