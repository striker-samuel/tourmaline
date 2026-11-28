// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/WorldPartition/StreamTicketLedger.h>
#include <Engine/WorldPartition/WorldChannels.h>

#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <variant>

namespace engine::worldpartition {

// Logical identity only. Native geometry IDs, atlas slots, buffer addresses
// and physical generations are provider-owned. Use the existing channel ID;
// this is not a second channel registry.
struct RepresentationKey {
    WorldId world = 0;
    worldchannels::ChannelId channel = 0;
    uint64_t dataset = 0; // stable logical dataset identity, not a pointer
    auto operator<=>(const RepresentationKey&) const = default;
};

struct ObjectAddress {
    uint64_t object = 0; // stable provider-qualified object/content identity
    uint32_t lod = 0;
    auto operator<=>(const ObjectAddress&) const = default;
};
struct SurfaceAddress {
    int64_t x = 0, z = 0;
    uint32_t lod = 0;
    auto operator<=>(const SurfaceAddress&) const = default;
};
struct VolumeAddress {
    int64_t x = 0, y = 0, z = 0;
    uint32_t lod = 0;
    auto operator<=>(const VolumeAddress&) const = default;
};
using RepresentationAddress = std::variant<ObjectAddress, SurfaceAddress, VolumeAddress>;

struct RepresentationResourceKey {
    RepresentationKey owner;
    RepresentationAddress address;
    auto operator<=>(const RepresentationResourceKey&) const = default;
};

inline bool Valid(const RepresentationResourceKey& key) {
    if (!key.owner.world || !key.owner.channel || !key.owner.dataset ||
        key.address.valueless_by_exception())
        return false;
    const auto* object = std::get_if<ObjectAddress>(&key.address);
    return !object || object->object != 0;
}

// The descriptor's domain must match; the provider chooses the grid and LOD
// semantics. Coordinates are already integer, signed, floor-addressed keys.
inline bool MatchesChannel(const RepresentationResourceKey& key,
                           const worldchannels::ChannelDesc& desc) {
    using worldchannels::Domain;
    if (!Valid(key) || !worldchannels::Valid(desc) ||
        key.owner.world != desc.world || key.owner.channel != desc.id)
        return false;
    switch (desc.domain) {
    case Domain::Surface2D: return std::holds_alternative<SurfaceAddress>(key.address);
    case Domain::Volume3D: return std::holds_alternative<VolumeAddress>(key.address);
    case Domain::SpatialObjects: return std::holds_alternative<ObjectAddress>(key.address);
    }
    return false;
}

struct RepresentationWorkToken {
    RepresentationResourceKey key;
    uint64_t epoch = 0;
    uint64_t revision = 0;
    uint64_t ticket = 0;
};

// Render-thread metadata primitive, intended to be owned by WorldPartition
// when the shared scheduler migrates. Not an IO dispatcher or GPU allocator.
// Revision is monotonic for each demanded key within an epoch; providers map
// dependency fingerprints to revisions. Tickets are attempts, not revisions.
// Old published revision stays visible while replacement work is pending.
// Native payloads, budget reservations and fence retirement remain with owner.
class RepresentationWorkLedger {
public:
    RepresentationWorkLedger() = default;
    RepresentationWorkLedger(const RepresentationWorkLedger&) = delete;
    RepresentationWorkLedger& operator=(const RepresentationWorkLedger&) = delete;

    bool SetDesired(const RepresentationResourceKey& key, uint64_t revision) {
        if (!Valid(key) || !revision)
            return false;
        auto [it, inserted] = entries_.try_emplace(key, Entry{revision, 0});
        if (inserted || revision == it->second.desired)
            return true;
        if (revision < it->second.desired)
            return false;
        tickets_.Cancel(key);
        it->second.desired = revision;
        return true;
    }

    std::optional<RepresentationWorkToken> Issue(const RepresentationResourceKey& key,
                                                uint64_t frame = 0) {
        auto it = entries_.find(key);
        if (it == entries_.end() || it->second.desired == it->second.published)
            return std::nullopt;
        auto ticket = tickets_.Issue(key, frame);
        if (!ticket)
            return std::nullopt;
        return RepresentationWorkToken{key, epoch_, it->second.desired, *ticket};
    }

    bool CanPublish(const RepresentationWorkToken& token) const {
        const auto it = entries_.find(token.key);
        return token.epoch == epoch_ && it != entries_.end() &&
               token.revision == it->second.desired &&
               tickets_.Matches(token.key, token.ticket);
    }

    // Call on the same render-thread boundary as native publication, only
    // after dependency validation and successful synchronized publication.
    // No CPU/GPU resource ownership is transferred by this metadata call.
    bool MarkPublished(const RepresentationWorkToken& token) {
        if (!CanPublish(token) || !tickets_.Accept(token.key, token.ticket))
            return false;
        entries_.find(token.key)->second.published = token.revision;
        return true;
    }

    bool Fail(const RepresentationWorkToken& token, uint64_t frame = 0,
              uint64_t retryDelayFrames = 0) {
        return CanPublish(token) &&
               tickets_.Fail(token.key, token.ticket, frame, retryDelayFrames);
    }

    uint64_t PublishedRevision(const RepresentationResourceKey& key) const {
        const auto it = entries_.find(key);
        return it == entries_.end() ? 0 : it->second.published;
    }
    bool Current(const RepresentationResourceKey& key) const {
        const auto it = entries_.find(key);
        return it != entries_.end() && it->second.published == it->second.desired;
    }

    // Metadata removal only. The caller must release demand and retire native
    // storage and reservations using its own fence-safe retirement contract.
    bool Forget(const RepresentationResourceKey& key) {
        tickets_.Cancel(key);
        return entries_.erase(key) != 0;
    }

    // Epoch change invalidates all previous work. Never wrap or reuse an
    // epoch. Ticket sequence also survives Clear() in StreamTicketLedger.
    bool Reset() {
        if (epoch_ == std::numeric_limits<uint64_t>::max())
            return false;
        ++epoch_;
        tickets_.Clear();
        entries_.clear();
        return true;
    }
    uint64_t Epoch() const { return epoch_; }
    size_t Count() const { return entries_.size(); }
    size_t PendingCount() const { return tickets_.PendingCount(); }

private:
    struct Entry {
        uint64_t desired = 0, published = 0;
    };
    uint64_t epoch_ = 1;
    std::map<RepresentationResourceKey, Entry> entries_;
    StreamTicketLedger<RepresentationResourceKey> tickets_;
};

} // namespace engine::worldpartition
