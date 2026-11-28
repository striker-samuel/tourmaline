// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/WorldPartition/WorldPartition.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

namespace engine::worldpartition {

enum class SceneChangeKind : uint8_t {
    Created, Removed, Transform, Geometry, Material, Light, Environment,
    RepresentationDefinition
};
enum class SceneSourceKind : uint8_t { Instance, Asset, World, Representation };

struct SceneChangeSource {
    WorldId world = 0;
    SceneSourceKind kind = SceneSourceKind::Instance;
    uint64_t id = 0; // stable source ID in the specified domain
    uint64_t generation = 0;
};

struct SceneChangeBounds {
    std::array<double, 3> min{}, max{};
    bool Valid() const {
        for (size_t i = 0; i < 3; ++i)
            if (!std::isfinite(min[i]) || !std::isfinite(max[i]) || min[i] > max[i])
                return false;
        return true;
    }
};

struct SceneChange {
    SceneChangeKind kind = SceneChangeKind::Transform;
    SceneChangeSource source;
    // Missing bounds mean unknown or non-spatial, never an empty edit.
    // A move can include both bounds; consumers expand by their own reach.
    std::optional<SceneChangeBounds> oldBounds, newBounds;
    uint64_t sourceRevision = 0;
};

// Bounded multi-reader, render-thread-only journal. Providers retain their
// own cursors and acknowledge by adopting Batch::next after processing.
// A reader that falls behind MUST reconcile from an authoritative snapshot.
// No scene producer or dependency algorithm is wired by this header.
class SceneChangeJournal {
public:
    struct Cursor {
        uint64_t epoch = 0;
        uint64_t nextSequence = 0;
    };
    enum class ReadStatus { Ready, ResnapshotRequired, InvalidCursor };
    struct Batch {
        ReadStatus status = ReadStatus::InvalidCursor;
        Cursor next{};
        std::vector<SceneChange> changes;
    };

    explicit SceneChangeJournal(size_t capacity) : ring_(capacity) {}
    SceneChangeJournal(const SceneChangeJournal&) = delete;
    SceneChangeJournal& operator=(const SceneChangeJournal&) = delete;

    // Take the authoritative snapshot and cursor on the same serialized
    // boundary. The cursor begins after all changes represented by snapshot.
    Cursor SnapshotCursor() const { return {epoch_, next_}; }

    bool Append(const SceneChange& change) {
        if (ring_.empty() || next_ == std::numeric_limits<uint64_t>::max() ||
            !change.source.world || !change.source.id || !change.sourceRevision ||
            (change.oldBounds && !change.oldBounds->Valid()) ||
            (change.newBounds && !change.newBounds->Valid()))
            return false;
        ring_[Index(next_)] = change;
        ++next_;
        if (count_ < ring_.size())
            ++count_;
        return true;
    }

    Batch Read(Cursor cursor, size_t maxChanges) const {
        Batch batch;
        batch.next = cursor;
        if (cursor.epoch != epoch_) {
            batch.status = ReadStatus::ResnapshotRequired;
            return batch;
        }
        if (!cursor.nextSequence || cursor.nextSequence > next_)
            return batch;
        const uint64_t oldest = next_ - count_;
        if (cursor.nextSequence < oldest) {
            batch.status = ReadStatus::ResnapshotRequired;
            return batch;
        }
        batch.status = ReadStatus::Ready;
        const size_t n = static_cast<size_t>(std::min<uint64_t>(
            next_ - cursor.nextSequence, maxChanges));
        batch.changes.reserve(n);
        for (size_t i = 0; i < n; ++i)
            batch.changes.push_back(ring_[Index(cursor.nextSequence + i)]);
        batch.next.nextSequence += n;
        return batch;
    }

    bool Reset() {
        if (epoch_ == std::numeric_limits<uint64_t>::max())
            return false;
        ++epoch_;
        next_ = 1;
        count_ = 0;
        return true;
    }
    size_t Capacity() const { return ring_.size(); }

private:
    size_t Index(uint64_t sequence) const {
        return static_cast<size_t>((sequence - 1) % ring_.size());
    }
    std::vector<SceneChange> ring_;
    size_t count_ = 0;
    uint64_t epoch_ = 1, next_ = 1;
};

} // namespace engine::worldpartition
