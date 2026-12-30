// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// The exact version ledger stays authoritative. This optional index only
// recognizes unchanged *content* in a fully known square at one snapshot.
namespace {
constexpr int64_t MaxSide = int64_t(1) << (63 - kLevelPageShift);
void validateBounds(Region r) {
    valid(r.min);
    valid(r.max);
    require(r.min.x <= r.max.x && r.min.z <= r.max.z, "Reversed region");
}
bool contains(Region outer, Region inner) {
    return outer.min.x <= inner.min.x && outer.min.z <= inner.min.z && outer.max.x >= inner.max.x &&
           outer.max.z >= inner.max.z;
}
bool overlaps(Region a, Region b) {
    return a.min.x <= b.max.x && a.min.z <= b.max.z && b.min.x <= a.max.x && b.min.z <= a.max.z;
}
bool alignedSquare(Region r) {
    // Only call after checking the page domain. The largest signed page
    // difference fits in 64 bits, even at opposite edges of that domain.
    const auto side = r.max.x - r.min.x + 1;
    return side > 0 && side <= MaxSide && !(side & (side - 1)) && r.max.z - r.min.z + 1 == side &&
           r.min.x % side == 0 && r.min.z % side == 0;
}
bool digestText(const std::string& value) {
    return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string::npos;
}

// Fold only nonempty paths. A deleted leaf contributes the same empty
// content as an absent leaf. Its generation is still in the exact scan.
std::string fold(const std::string& prefix, Scope corner, unsigned depth, std::span<Version> rows) {
    auto input = prefix + std::to_string(corner.x) + "/" + std::to_string(corner.z) + "/" +
                 std::to_string(depth) + "/";
    if (rows.empty())
        return hash(input + "empty");
    if (!depth)
        return hash(input + "page/" + rows.front().digest);
    input += "quad";
    const auto half = int64_t(1) << (depth - 1);
    // Canonical order: low Z before high Z, low X before high X within each.
    auto z = std::partition(
        rows.begin(), rows.end(), [&](const Version& v) { return v.scope.z < corner.z + half; });
    auto pair = [&](auto first, auto last, int64_t z0) {
        auto x = std::partition(
            first, last, [&](const Version& v) { return v.scope.x < corner.x + half; });
        input += "/" + fold(prefix, {corner.x, z0}, depth - 1, {first, x});
        input += "/" + fold(prefix, {corner.x + half, z0}, depth - 1, {x, last});
    };
    pair(rows.begin(), z, corner.z);
    pair(z, rows.end(), corner.z + half);
    return hash(input);
}
std::string domain(const Level& level) {
    return "tourmaline/pages/1/" + level.project + "/" + level.level + "/" +
           std::to_string(level.world) + "/";
}
std::string checksum(const Level& level, const Summary& s, int64_t at) {
    return hash(json(Json::array({"covered", level, at, s})));
}

// A square can straddle several fragments left by earlier subtractions.
// Split only intersecting fragments, keeping inclusive signed boundaries.
// Bound fragmentation and fall back to an exact scan for pathological sets.
bool subtractRegion(std::vector<Region>& remainder, Region cut) {
    std::vector<Region> next;
    for (auto r : remainder) {
        if (!overlaps(r, cut)) {
            next.push_back(r);
            continue;
        }
        if (r.min.x < cut.min.x) {
            next.push_back({r.min, {cut.min.x - 1, r.max.z}});
            r.min.x = cut.min.x;
        }
        if (r.max.x > cut.max.x) {
            next.push_back({{cut.max.x + 1, r.min.z}, r.max});
            r.max.x = cut.max.x;
        }
        if (r.min.z < cut.min.z)
            next.push_back({r.min, {r.max.x, cut.min.z - 1}});
        if (r.max.z > cut.max.z)
            next.push_back({{r.min.x, cut.max.z + 1}, r.max});
    }
    if (next.size() > 4 * MaxScopes)
        return false;
    remainder.swap(next);
    return true;
}
} // namespace

Summary Summarize(const Level& level, Region bounds, std::span<const Version> exact) {
    valid(level);
    validateBounds(bounds);
    require(alignedSquare(bounds), "Expected an aligned square of pages");
    std::vector<Version> live;
    std::set<Scope> seen;
    for (const auto& v : exact) {
        require(contains(bounds, {v.scope, v.scope}) && seen.insert(v.scope).second,
                "Invalid summary scan");
        if (v.digest.empty())
            continue;
        require(digestText(v.digest), "Invalid page digest");
        live.push_back(v);
    }
    unsigned depth = 0;
    for (auto side = bounds.max.x - bounds.min.x + 1; side > 1; side >>= 1)
        ++depth;
    return {bounds, fold(domain(level), bounds.min, depth, live)};
}

Summary Ledger::indexRegion(Region region, int64_t snapshot) {
    validateBounds(region);
    require(alignedSquare(region), "Expected an aligned square of pages");
    // All reads use the explicit snapshot, even if another writer publishes
    // while this job is folding. Never hold the write lock during a build.
    auto result = Summarize(identity(), region, scan(region.min, region.max, snapshot));
    run(db->conn,
        "INSERT OR REPLACE INTO summaries(revision,x,z,side,digest,checksum) VALUES(?,?,?,?,?,?)",
        snapshot,
        region.min.x,
        region.min.z,
        region.max.x - region.min.x + 1,
        result.digest,
        checksum(identity(), result, snapshot));
    return result;
}

Coverage Ledger::coverage(Region region, int64_t snapshot) const {
    validateBounds(region);
    db->check(snapshot);
    Coverage result{snapshot, {}, {region}};
    Query q(db->conn,
            "SELECT x,z,side,digest,checksum FROM summaries WHERE revision=? AND x BETWEEN ? AND ? "
            "AND z BETWEEN ? AND ? ORDER BY side DESC,x,z LIMIT ?");
    bindAll(q, snapshot, region.min.x, region.max.x, region.min.z, region.max.z, int(MaxScopes));
    while (q.executeStep()) {
        const Scope low{q.getColumn(0).getInt64(), q.getColumn(1).getInt64()};
        const auto side = q.getColumn(2).getInt64();
        if (side < 1 || side > MaxSide)
            continue;
        const Region bounds{low, {low.x + side - 1, low.z + side - 1}};
        if (!contains(region, bounds) || !alignedSquare(bounds))
            continue;
        // Largest aligned square wins. Descendants stay available for
        // smaller follow-up requests or when a parent row is corrupt.
        if (std::any_of(result.covered.begin(), result.covered.end(), [&](const auto& s) {
                return overlaps(bounds, s.bounds);
            }))
            continue;
        Summary s{bounds, q.getColumn(3).getString()};
        if (!digestText(s.digest) ||
            checksum(identity(), s, snapshot) != q.getColumn(4).getString())
            continue;
        if (!subtractRegion(result.unindexed, bounds))
            return {snapshot, {}, {region}};
        result.covered.push_back(std::move(s));
        if (result.unindexed.empty())
            break;
    }
    return result;
}

void ValidateCoverage(Region requested, const Coverage& c) {
    validateBounds(requested);
    require(c.at >= 0 && c.covered.size() <= MaxScopes && c.unindexed.size() <= 4 * MaxScopes,
            "Invalid summary reply");
    std::vector<Region> remainder{requested};
    for (size_t i = 0; i < c.covered.size(); ++i) {
        auto& s = c.covered[i];
        validateBounds(s.bounds);
        require(s.format == 1 && contains(requested, s.bounds) && alignedSquare(s.bounds) &&
                    digestText(s.digest),
                "Invalid covered region");
        for (size_t j = 0; j < i; ++j)
            require(!overlaps(c.covered[j].bounds, s.bounds), "Overlapping summaries");
        require(subtractRegion(remainder, s.bounds), "Too many fragments");
    }
    require(c.unindexed == remainder, "Incomplete or inconsistent summary reply");
}

// This client-side operation uses the same bounded requests against the
// embedded ledger or local IPC. It deliberately omits generation-only changes.
ContentDelta Repository::compareContent(Region region, int64_t from, int64_t to) const {
    validateBounds(region);
    require(from >= 0 && from <= to, "Invalid comparison range");
    std::vector<Region> remaining{region};
    ContentDelta out;
    auto latest = coverage(region, to);
    if (!latest.covered.empty()) {
        auto earlier = coverage(region, from);
        for (const auto& summary : latest.covered) {
            if (std::find(earlier.covered.begin(), earlier.covered.end(), summary) ==
                earlier.covered.end())
                continue;
            // Do not turn a fragmented index into thousands of IPC calls.
            // Any square left in the remainder will get exact reads.
            auto next = remaining;
            if (subtractRegion(next, summary.bounds) && next.size() <= 32) {
                remaining.swap(next);
                ++out.matched;
            }
        }
    }
    for (auto r : remaining) {
        auto before = scan(r.min, r.max, from);
        auto after = scan(r.min, r.max, to);
        out.scanned += before.size() + after.size();
        require(out.scanned <= 2 * 65536, "Narrow the comparison region");
        auto it = before.begin();
        for (auto& v : after) {
            while (it != before.end() && it->scope < v.scope)
                ++it;
            if (it == before.end() || it->scope != v.scope) {
                if (v.digest.empty())
                    continue;
            } else if (it->digest == v.digest) {
                continue;
            }
            out.changed.push_back(std::move(v));
        }
    }
    std::sort(
        out.changed.begin(), out.changed.end(), [](auto& a, auto& b) { return a.scope < b.scope; });
    return out;
}
