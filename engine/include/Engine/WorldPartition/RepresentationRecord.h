// SPDX-License-Identifier: MIT
#pragma once

// Persistence (RFC "persistence and editor" §9) + GPU publication (§8)
// metadata. A persistent record is keyed by a representation-qualified
// address plus a source/dependency fingerprint, a producer algorithm/config
// version and a payload schema; immutable candidate blobs are written first,
// then a validated index transaction publishes them. The publication record is
// the control-plane side of a GPU binding — kind, schema, logical generation,
// completion fence and a provider-owned typed binding (BDA/slot) — not a
// per-primitive shader lookup.
//
// Lean: header-only POD contracts; no IO, no allocation, no shader ABI.

#include <cstdint>

#include <Engine/WorldPartition/RepresentationWorkLedger.h>

namespace engine::worldpartition {

// Representation-qualified persistent record key (RFC §9): stable across
// sessions, distinct for different source content, producer config or schema.
struct RepresentationRecordKey {
    RepresentationResourceKey resource;
    uint64_t sourceHash = 0;     // source/dependency fingerprint
    uint64_t producerConfig = 0; // producer algorithm/config version
    uint32_t schema = 0;         // payload schema/version
    uint32_t pad = 0;
    auto operator<=>(const RepresentationRecordKey&) const = default;
};

// Control-plane publication record (RFC §8): what a consumer resolves once per
// view/pass/dispatch. The binding is provider-owned and must reference only a
// complete, fence-synchronized resource.
struct RepresentationPublication {
    RepresentationResourceKey key;
    uint64_t generation = 0; // logical generation (monotonic per key)
    uint64_t fenceValue = 0; // fence-safe completion generation
    uint64_t binding = 0;    // provider-owned typed binding (BDA/slot/index)
    uint32_t schema = 0;     // payload schema/version
    uint32_t pad = 0;
};

// A durable candidate + its validity: the cook/export accepts only a current,
// complete hash, never an arbitrary screenshot of in-flight state.
struct RepresentationRecord {
    RepresentationRecordKey key;
    uint64_t contentHash = 0; // hash of the immutable payload bytes
    bool complete = false;    // fully decoded + dependency-validated

    // A record is fresh when its content hash matches a recomputed hash and it
    // is complete (no stale/incomplete dependency may publish).
    bool Fresh(uint64_t recomputedHash) const {
        return complete && contentHash == recomputedHash;
    }
};

} // namespace engine::worldpartition
