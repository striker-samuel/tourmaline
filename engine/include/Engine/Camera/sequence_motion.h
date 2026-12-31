// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Camera/cinematic_camera.h>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <variant>

namespace tour {

// In-memory tracks. No live object, world handle or callback in the edit.
struct SequenceMotion {
    struct Role {
        uint32_t id;
        std::string name;
        // Optional entry to drive in the camera's private copy of the subject group.
        uint32_t subject = UINT32_MAX;
    };
    struct Path {
        glm::vec3 from{}, to{};
        double seconds = 1, offset = 0, rate = 1;
        bool loop = false;
    };
    struct LookAt {
        uint32_t target;
    };
    struct Clip {
        uint32_t id, actor;
        double start, duration;
        std::variant<Path, LookAt> source;

        bool TrimLeft(double delta) {
            if (!(delta >= 0 && delta < duration))
                return false;
            if (auto* p = std::get_if<Path>(&source))
                p->offset += delta * p->rate;
            start += delta;
            duration -= delta;
            return true;
        }
    };
    std::vector<Role> roles;
    std::vector<Clip> clips;
};

// Host-owned output. The host may bind several roles to one object. Ownership
// is per channel, and a destroyed binding cannot redirect writes to its replacement.
struct SequenceActor {
    SequenceActor() = default;
    SequenceActor(const SequenceActor&) = delete;
    SequenceActor& operator=(const SequenceActor&) = delete;
    glm::vec3 position{}, forward{0, 0, -1};
    bool PositionOwned() const {
        return moving_;
    }
    bool DirectionOwned() const {
        return aiming_;
    }

  private:
    friend class SequenceMotionPlayer;
    bool moving_ = false, aiming_ = false;
};
struct SequenceActorBinding {
    uint32_t role;
    std::weak_ptr<SequenceActor> object;
};

class SequenceMotionPlayer {
    using Clip = SequenceMotion::Clip;
    using Path = SequenceMotion::Path;
    using Aim = SequenceMotion::LookAt;
    struct Track {
        std::weak_ptr<SequenceActor> object;
        glm::vec3 position{}, forward{};
        std::vector<const Clip*> moves, aims;
        std::shared_ptr<SequenceActor> pinned;
    };

    // Hold targets only for the current host operation. A height callback
    // can release a game object while a chase is evaluating several ticks.
    struct Pins {
        std::vector<Track>& tracks;
        explicit Pins(std::vector<Track>& t) : tracks(t) {
            for (auto& row : tracks)
                row.pinned = row.object.lock();
        }
        Pins(const Pins&) = delete;
        ~Pins() {
            for (auto& row : tracks)
                row.pinned.reset();
        }
    };
    Pins Pin() {
        return Pins(tracks_);
    }
    static bool Finite(glm::vec3 v) {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    }
    static void Add(Track& track, const Clip& c) {
        bool move = std::holds_alternative<Path>(c.source);
        auto& keys = move ? track.moves : track.aims;
        if (!keys.empty() && keys.back()->start + keys.back()->duration > c.start)
            throw std::invalid_argument(
                std::string(move ? "position" : "direction") + " overlap between clips " +
                std::to_string(keys.back()->id) + " and " + std::to_string(c.id));
        keys.push_back(&c);
    }
    static const Clip* At(const std::vector<const Clip*>& keys, double time) {
        const auto it = std::upper_bound(
            keys.begin(), keys.end(), time, [](double t, const Clip* c) { return t < c->start; });
        return it == keys.begin() ? nullptr : *(it - 1);
    }
    static glm::vec3 Position(const Track& track, double time) {
        // An unkeyed role is an anchor captured at Play. Reading its current
        // live position here would change a held look-at during a silent seek.
        if (track.moves.empty())
            return track.position;
        const Clip* c = At(track.moves, time);
        if (!c)
            return track.position;
        const auto& p = std::get<Path>(c->source);
        const double seconds = p.offset + std::min(time - c->start, c->duration) * p.rate;
        const double t = p.loop ? std::fmod(seconds, p.seconds) : std::min(seconds, p.seconds);
        return glm::mix(p.from, p.to, float(t / p.seconds));
    }

    friend class CameraSequencePlayer;
    SequenceMotionPlayer() = default;
    SequenceMotionPlayer(const SequenceMotionPlayer&) = delete;
    SequenceMotionPlayer& operator=(const SequenceMotionPlayer&) = delete;
    ~SequenceMotionPlayer() {
        Release(true);
    }

    static void Validate(SequenceMotion& edit,
                         double duration,
                         std::set<uint32_t>& ids,
                         std::set<uint32_t> roles,
                         std::set<std::string> names) {
        std::map<uint32_t, Track> writers;
        std::set<uint32_t> members;
        for (auto& r : edit.roles) {
            if (!r.id || r.name.empty() || !roles.insert(r.id).second ||
                !names.insert(r.name).second ||
                (r.subject != UINT32_MAX && !members.insert(r.subject).second))
                throw std::invalid_argument("invalid sequence actor " + r.name);
            writers.try_emplace(r.id);
        }
        for (auto& c : edit.clips) {
            if (!c.id || !ids.insert(c.id).second || !writers.contains(c.actor) ||
                !(c.start >= 0 && c.duration > 0 && c.start + c.duration > c.start &&
                  c.start + c.duration <= duration))
                throw std::invalid_argument("invalid motion clip " + std::to_string(c.id));
            if (auto* p = std::get_if<Path>(&c.source)) {
                if (!Finite(p->from) || !Finite(p->to) || !(p->seconds > 0) ||
                    !std::isfinite(p->seconds) || !(p->offset >= 0 && p->rate > 0) ||
                    !std::isfinite(p->offset + p->rate * c.duration))
                    throw std::invalid_argument("invalid path " + std::to_string(c.id));
            } else {
                auto target = std::get<Aim>(c.source).target;
                if (target == c.actor || !writers.contains(target))
                    throw std::invalid_argument("invalid look-at target " + std::to_string(c.id));
            }
        }
        std::stable_sort(edit.clips.begin(), edit.clips.end(), [](const auto& a, const auto& b) {
            return a.start < b.start;
        });
        for (auto& c : edit.clips)
            Add(writers.at(c.actor), c);
    }

    bool Bind(const SequenceMotion& edit,
              const std::vector<SequenceActorBinding>& bindings,
              size_t subjects) {
        error_.clear();
        if (bindings.size() != edit.roles.size() || active_)
            return false;
        tracks_.clear();
        roles_.clear();
        members_.clear();
        std::map<SequenceActor*, size_t> aliases;
        for (const auto& b : bindings) {
            auto object = b.object.lock();
            if (!object || !Finite(object->position) || !Finite(object->forward))
                return false;
            const auto [it, fresh] = aliases.emplace(object.get(), tracks_.size());
            if (fresh)
                tracks_.push_back({object, object->position, object->forward, {}, {}, {}});
            if (!roles_.emplace(b.role, it->second).second)
                return false;
        }
        for (const auto& r : edit.roles) {
            if (!roles_.contains(r.id))
                return false;
            if (r.subject != UINT32_MAX) {
                if (r.subject >= subjects)
                    return false;
                members_.emplace_back(r.subject, roles_.at(r.id));
            }
        }
        try {
            for (const auto& c : edit.clips) {
                auto index = roles_.at(c.actor);
                if (auto* aim = std::get_if<Aim>(&c.source); aim && index == roles_.at(aim->target))
                    throw std::invalid_argument("look-at aliases its target in clip " +
                                                std::to_string(c.id));
                Add(tracks_[index], c);
            }
        } catch (const std::invalid_argument& e) {
            error_ = e.what();
            return false;
        }
        auto pins = Pin();
        for (const auto& t : tracks_) {
            auto& o = t.pinned;
            if (!o || (!t.moves.empty() && o->moving_) || (!t.aims.empty() && o->aiming_))
                return false;
        }
        for (auto& t : tracks_) {
            auto& o = t.pinned;
            o->moving_ |= !t.moves.empty();
            o->aiming_ |= !t.aims.empty();
        }
        active_ = true;
        return true;
    }
    const std::string& Error() const {
        return error_;
    }
    bool Valid(size_t count) const {
        for (const auto& item : members_)
            if (item.first >= count)
                return false;
        for (const auto& t : tracks_)
            if (!t.pinned)
                return false;
        return true;
    }
    std::span<const CinematicSubject> Sample(double time, std::span<const CinematicSubject> group) {
        // All reads are positions and all dependent writes are directions.
        // Evaluate both at the same instant even across an entire skipped clip.
        for (auto& t : tracks_) {
            auto& o = t.pinned;
            if (!t.moves.empty())
                o->position = Position(t, time);
            if (t.aims.empty())
                continue;
            o->forward = t.forward;
            if (const auto* c = At(t.aims, time)) {
                auto dest = roles_.at(std::get<Aim>(c->source).target);
                double at = std::min(time, c->start + c->duration);
                auto delta = glm::dvec3(Position(tracks_[dest], at)) - glm::dvec3(Position(t, at));
                if (glm::dot(delta, delta) > 1e-12)
                    o->forward = glm::vec3(glm::normalize(delta));
            }
        }
        if (members_.empty())
            return group;
        scratch_.assign(group.begin(), group.end());
        for (auto [member, index] : members_)
            scratch_[member].center = Position(tracks_[index], time);
        return scratch_;
    }
    void Release(bool restore) {
        if (!active_)
            return;
        for (auto& t : tracks_) {
            if (auto o = t.object.lock()) {
                if (!t.moves.empty()) {
                    if (restore)
                        o->position = t.position;
                    o->moving_ = false;
                }
                if (!t.aims.empty()) {
                    if (restore)
                        o->forward = t.forward;
                    o->aiming_ = false;
                }
            }
        }
        active_ = false;
    }

  private:
    std::vector<Track> tracks_;
    std::map<uint32_t, size_t> roles_;
    std::vector<std::pair<uint32_t, size_t>> members_;
    std::vector<CinematicSubject> scratch_;
    std::string error_;
    bool active_ = false;
};
} // namespace tour
