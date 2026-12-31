// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Asset/state_machine.h>
#include <Engine/Camera/camera.h>
#include <Engine/Camera/cinematic_lens.h>
#include <algorithm>
#include <cmath>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

namespace tour {

// Keep the subject centroid at a viewport coordinate, measured from the
// top left. Padding is the fraction reserved at EACH edge for the entire
// group. This replaces world-space lead without changing the dolly path.
struct ScreenSpaceFollow {
    glm::vec2 anchor{1.f / 3, 2.f / 3};
    float padding = .08f;
};

// Offsets in metres in the moving subject's frame (right, up, behind).
// A negative Z puts a tracking camera ahead, looking back at the subject.
struct CinematicShot {
    glm::vec3 offset{3, 5, 14};
    float fovY = 45;
    float lead = 2;        // look ahead, metres
    float response = 5;    // heading response in inverse seconds
    glm::vec3 endOffset{}; // smooth dolly in subject space when moveSeconds > 0
    float moveSeconds = 0;
    float speedPullback = .04f; // extra boom length per m/s
    float minHold = 1;          // ignore transient events on entry
    std::optional<ScreenSpaceFollow> screenFollow;
    std::vector<CinematicLensKey> lensKeys{};
};
struct CinematicCameraAsset {
    StateMachineAsset machine;
    std::vector<CinematicShot> shots; // state ordinal
    float clearance = 1.5f;
    float distanceScale = 1; // tune the whole rig without changing its lenses or cuts
    std::vector<CinematicShot> alternateShots; // optional lens and boom for each state
};
struct CinematicSubject {
    glm::vec3 center{};
    float radius = 1;
};
struct CinematicMotion {
    glm::vec3 direction{0, 0, -1};
    float speed = 0;
    float airHeight = 0;
    float remaining = 1.e9f;
    bool arrived = false;
};
struct CinematicFrame {
    glm::vec3 eye{}, target{};
    float fovY = 45;
    bool cut = false;
    std::optional<CinematicLens> lens{};
};

// One instance per view. The validated state machine and shot table are
// immutable and must outlive the instance. No renderer or scene dependency.
class CinematicCamera {
  public:
    explicit CinematicCamera(const CinematicCameraAsset& asset)
        : asset_(asset), machine_(asset.machine) {
        if (asset.machine.entry >= asset.shots.size() ||
            asset.machine.states.size() != asset.shots.size() || !std::isfinite(asset.clearance) ||
            asset.clearance < 0 || !(asset.distanceScale > 0 && asset.distanceScale <= 100))
            throw std::invalid_argument("invalid cinematic camera state table");
        ValidateShots(asset.shots);
        if (!asset.alternateShots.empty())
            ValidateShots(asset.alternateShots);
    }
    void SetAlternate(bool enabled) {
        if (enabled && asset_.alternateShots.empty())
            throw std::invalid_argument("missing alternate cinematic shots");
        if (alternate_ != enabled) {
            alternate_ = enabled;
            first_ = true; // cut without resetting the current state or its age
        }
    }

  private:
    void ValidateShots(const std::vector<CinematicShot>& shots) const {
        if (shots.size() != asset_.machine.states.size())
            throw std::invalid_argument("incomplete cinematic shot table");
        for (const auto& shot : shots) {
            const float length = glm::length(shot.offset);
            if (!ValidLensTrack(shot.lensKeys))
                throw std::invalid_argument("invalid cinematic lens track");
            if (!(length >= .1f && length < 10000 && shot.fovY >= 10 && shot.fovY <= 120 &&
                  shot.response > 0 && shot.response <= 100 && shot.minHold >= 0 &&
                  std::isfinite(shot.minHold) && std::isfinite(shot.lead) &&
                  shot.moveSeconds >= 0 && std::isfinite(shot.moveSeconds) &&
                  glm::length(shot.endOffset) < 10000 && shot.speedPullback >= 0 &&
                  std::isfinite(shot.speedPullback)))
                throw std::invalid_argument("invalid cinematic shot");
            if (shot.screenFollow) {
                const auto& [anchor, padding] = *shot.screenFollow;
                if (!(padding >= 0 && anchor.x > padding && anchor.x < 1 - padding &&
                      anchor.y > padding && anchor.y < 1 - padding))
                    throw std::invalid_argument("cinematic anchor outside the padded frame");
            }
        }
    }

    // Inverse perspective with a level horizon. First turn the horizontal
    // bearing to account for the ray's right component, then solve pitch
    // in the resulting vertical plane. Use the actual, terrain-corrected eye.
    static glm::vec3 AimAtAnchor(glm::vec3 eye, glm::vec3 center, glm::vec2 ray) {
        const auto delta = center - eye;
        const float distance = glm::length(delta);
        const auto direction = delta / distance;
        const glm::vec3 up{0, 1, 0};
        const auto flat = glm::vec3(direction.x, 0, direction.z);
        const float horizontal = glm::length(flat);
        // At the poles there is no stable azimuth. Ease back to centre
        // before the requested offset would require rolling the camera.
        if (horizontal <= .05f)
            return center;
        const float extent = glm::length(ray);
        if (extent > 0)
            ray *= std::min(1.f, .85f * (horizontal - .05f) / extent);
        const float length = std::sqrt(1 + glm::dot(ray, ray));
        const float sine = ray.x / (horizontal * length);
        const auto bearing = flat / horizontal;
        const float cosine = std::sqrt(1 - sine * sine);
        const auto heading = bearing * cosine - glm::cross(bearing, up) * sine;
        const float pitch = std::atan2(direction.y, horizontal * cosine) - std::atan(ray.y);
        return eye + distance * (heading * std::cos(pitch) + up * std::sin(pitch));
    }

  public:
    CinematicCamera(CinematicCameraAsset&&) = delete;
    std::string_view Shot() const {
        return machine_.CurrentName();
    }
    void Reset() {
        machine_ = StateMachineInstance(asset_.machine);
        forward_ = {0, 0, -1};
        age_ = lift_ = 0;
        first_ = true;
        arrived_ = false;
    }

    // Height(x,z) is the highest allowed occluder, including water. Camera
    // transitions are evaluated once per view update, independently of physics.
    template <class Height>
    CinematicFrame Update(float dt,
                          std::span<const CinematicSubject> subjects,
                          const CinematicMotion& motion,
                          float aspect,
                          Height&& height) {
        if (subjects.empty() || !(aspect > 0) || !std::isfinite(aspect))
            throw std::invalid_argument("cinematic camera needs subjects and a viewport");
        dt = std::clamp(dt, 0.f, .25f);
        age_ += dt;
        const bool landed = motion.arrived && !arrived_;
        arrived_ = motion.arrived;
        bool cut = first_;
        const auto& shots = alternate_ ? asset_.alternateShots : asset_.shots;
        if (landed || age_ >= shots[machine_.Current()].minHold) {
            (void)machine_.SetFloat("age", age_);
            (void)machine_.SetFloat("speed", motion.speed);
            (void)machine_.SetFloat("airHeight", motion.airHeight);
            (void)machine_.SetFloat("remaining", motion.remaining);
            if (landed)
                (void)machine_.Fire("arrived");
            if (machine_.Tick()) {
                cut = true;
                age_ = 0;
            }
        }
        const auto& shot = shots[machine_.Current()];
        auto frame =
            Compose(shot, age_, dt, cut, forward_, lift_, subjects, motion, aspect, height);
        first_ = false;
        return frame;
    }

    // An authored shot is an absolute sample. It cannot change the graph,
    // the heading filter or terrain clearance history of a live chase.
    template <class Height>
    CinematicFrame SampleShot(uint32_t state,
                              float seconds,
                              std::span<const CinematicSubject> subjects,
                              const CinematicMotion& motion,
                              float aspect,
                              Height&& height) const {
        if (state >= asset_.shots.size() || !(seconds >= 0) || !std::isfinite(seconds) ||
            subjects.empty() || !(aspect > 0) || !std::isfinite(aspect))
            throw std::invalid_argument("invalid cinematic shot sample");
        const auto& shot = (alternate_ ? asset_.alternateShots : asset_.shots)[state];
        glm::vec3 forward(0, 0, -1);
        float lift = 0;
        auto frame =
            Compose(shot, seconds, 0, true, forward, lift, subjects, motion, aspect, height);
        frame.cut = false;
        return frame;
    }

  private:
    template <class Height>
    CinematicFrame Compose(const CinematicShot& shot,
                           float age,
                           float dt,
                           bool cut,
                           glm::vec3& forward,
                           float& lastLift,
                           std::span<const CinematicSubject> subjects,
                           const CinematicMotion& motion,
                           float aspect,
                           Height& height) const {
        const auto key = SampleLensTrack(shot.lensKeys, age);
        const float fovY = key ? key->fovY : shot.fovY;
        const auto optics = key ? std::optional{key->lens} : std::nullopt;
        glm::vec3 center(0);
        for (const auto& s : subjects)
            center += s.center;
        center /= float(subjects.size());
        float radius = .1f;
        for (const auto& s : subjects)
            radius = std::max(radius, glm::distance(center, s.center) + s.radius);

        // Smooth relative to the moving target. Filtering absolute positions
        // would put a fast-moving subject outside the frame after a turn.
        const float k = cut ? 1.f : 1.f - std::exp(-shot.response * dt);
        if (glm::length(motion.direction) > .001f) {
            const auto desired = glm::normalize(motion.direction);
            const auto mixed = glm::mix(forward, desired, k);
            forward = glm::length(mixed) > .001f ? glm::normalize(mixed) : desired;
        }
        const auto right = glm::normalize(glm::cross(forward, ResolveLookAtUp({}, forward)));
        const auto up = glm::cross(right, forward);
        const auto local =
            shot.moveSeconds > 0
                ? glm::mix(shot.offset, shot.endOffset, glm::smoothstep(0.f, shot.moveSeconds, age))
                : shot.offset;
        glm::vec3 offset = right * local.x + up * local.y - forward * local.z;
        if (glm::length(offset) < .1f)
            offset = up;
        const float halfAngle =
            std::atan(std::tan(glm::radians(.5f * fovY)) * std::min(aspect, 1.f));
        float fit = std::sin(halfAngle * .84f);
        glm::vec2 ray{};
        if (shot.screenFollow) {
            const auto& [anchor, padding] = *shot.screenFollow;
            const auto lens = glm::vec2(aspect, 1) * std::tan(glm::radians(.5f * fovY));
            ray = (anchor - .5f) * glm::vec2(2, -2) * lens;
            // Distance to the closest padded frustum plane per metre along
            // the subject ray. A circle in image space underestimates this
            // clearance for a sphere far from the optical axis.
            const auto edge = (1 - 2 * padding) * lens;
            const auto gap = glm::min(anchor, 1.f - anchor) - padding;
            const auto clearance = (2.f * gap * lens) / glm::sqrt(1.f + edge * edge);
            fit = std::min(clearance.x, clearance.y) / std::sqrt(1 + glm::dot(ray, ray));
        }
        const float minDistance = radius / fit;
        const float distance =
            std::max(minDistance,
                     asset_.distanceScale *
                         (glm::length(offset) + shot.speedPullback * std::max(motion.speed, 0.f)));
        auto eye = center + glm::normalize(offset) * distance;
        // Lift the whole sight line over terrain. Respond immediately to
        // obstacles but damp the descent after a ridge has passed.
        float lift = 0;
        const int probes = int(std::clamp(std::ceil(distance / 3.f), 4.f, 64.f));
        for (int i = 1; i <= probes; ++i) {
            const float t = float(i) / probes;
            const auto p = glm::mix(center, eye, t);
            lift = std::max(lift, (height(p.x, p.z) + t * asset_.clearance - p.y) / t);
        }
        lastLift = std::max(lift, glm::mix(lastLift, lift, k));
        // A downhill reverse shot can start below the subjects. Raising
        // that eye toward them must not push the camera inside the framing sphere.
        if (lastLift > 0 && glm::distance(center, eye + glm::vec3(0, lastLift, 0)) < minDistance) {
            const auto delta = eye - center;
            const float horizontal2 = delta.x * delta.x + delta.z * delta.z;
            lastLift = std::sqrt(std::max(0.f, minDistance * minDistance - horizontal2)) - delta.y;
        }
        eye.y += lastLift;
        if (shot.screenFollow)
            return {eye, AimAtAnchor(eye, center, ray), fovY, cut, optics};
        // Use only spare frame space for lead. Keep the whole bounding
        // sphere visible, including in narrow viewports or on an ascent.
        const float margin = std::max(0.f, glm::distance(center, eye) * fit - radius);
        const auto target =
            center + forward * std::clamp(shot.lead * asset_.distanceScale, -margin, margin);
        return {eye, target, fovY, cut, optics};
    }

    const CinematicCameraAsset& asset_;
    StateMachineInstance machine_;
    glm::vec3 forward_{0, 0, -1};
    float age_ = 0, lift_ = 0;
    bool first_ = true, arrived_ = false, alternate_ = false;
};

} // namespace tour
