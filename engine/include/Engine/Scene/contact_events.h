// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Scene/node_collections.h>
#include <Engine/WorldFields/SurfaceCompression.h>
#include <optional>
#include <span>

namespace tour {
// All positions in world metres. Direction points into the contact, normal
// points out of the hit surface. A point query needs no source scene node.
struct ContactEvent {
    enum class Phase : uint8_t { Begin, Move, End };
    glm::vec3 point{}, direction{}, normal{};
    float distance = 0;
    NodeHandle source = kNodeInvalidHandle;
    NodeHandle target = kNodeInvalidHandle;
    worldchannels::ChannelId surface = 0;
    uint64_t instance = 0;
    Phase phase = Phase::Begin;
    bool Stamp(worldchannels::WorldChannels&, float radius, float depth) const;
    bool Stamp(worldchannels::WorldChannels&,
               StampPalette::Id mask,
               glm::vec3 forward,
               glm::vec2 size,
               float depth,
               bool mirror = false) const;
};

// Tagged query geometry only. No rigid body simulation or renderer dependency.
// The optional targets and channels must outlive the query object.
class ContactEvents {
  public:
    explicit ContactEvents(const NodeSet* targets = nullptr,
                           const worldchannels::WorldChannels* channels = nullptr)
        : targets_(targets), channels_(channels) {}
    [[nodiscard]] std::optional<ContactEvent> Probe(glm::vec3 origin,
                                                    glm::vec3 direction,
                                                    float reach,
                                                    NodeHandle source = kNodeInvalidHandle) const;
    // Cast the local -Y axis of each tagged locator after transforms update.
    // The returned span is valid until the next Update. No callback during traversal.
    std::span<const ContactEvent> Update(const NodeSet& locators,
                                         float reach,
                                         float moveThreshold = .025f,
                                         glm::vec3 localDirection = {0, -1, 0});

  private:
    const NodeSet* targets_;
    const worldchannels::WorldChannels* channels_;
    const TransformHierarchy* scene_ = nullptr;
    std::vector<ContactEvent> active_, next_, events_;
};
} // namespace tour
