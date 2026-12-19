// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Scene/contact_events.h>
#include <Jolt/Jolt.h>

#include <Jolt/Geometry/RayTriangle.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>

namespace tour {
namespace {
JPH::Vec3 J(glm::vec3 p) {
    return {p.x, p.y, p.z};
}
bool Finite(glm::vec3 p) {
    return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
}

bool CastBody(const ScenePhysicsBody& body,
              const glm::mat4& model,
              glm::vec3 origin,
              ContactEvent& hit) {
    const auto inv = glm::inverse(model);
    glm::vec3 p(inv * glm::vec4(origin, 1)), v = glm::mat3(inv) * hit.direction;
    if (!Finite(p) || !Finite(v) || !Finite(v * hit.distance))
        return false;
    const JPH::RayCast ray(J(p), J(v * hit.distance));
    auto cast = [&](const JPH::Shape& shape) {
        JPH::RayCastResult result;
        if (!shape.CastRay(ray, JPH::SubShapeIDCreator{}, result) || result.mFraction < 0 ||
            result.mFraction > 1)
            return false;
        glm::vec3 n = -hit.direction;
        if (result.mFraction > 0) {
            auto normal =
                shape.GetSurfaceNormal(result.mSubShapeID2, ray.GetPointOnRay(result.mFraction));
            n = glm::normalize(glm::transpose(glm::mat3(inv)) *
                               glm::vec3(normal.GetX(), normal.GetY(), normal.GetZ()));
            if (!Finite(n))
                return false;
        }
        hit.normal = n;
        hit.distance *= result.mFraction;
        return true;
    };
    if (body.shape == 0 && Finite(body.halfExtents) &&
        glm::all(glm::greaterThan(body.halfExtents, glm::vec3(0))))
        return cast(JPH::BoxShape(J(body.halfExtents), 0));
    if (!std::isfinite(body.radius) || body.radius <= 0)
        return false;
    if (body.shape == 1 || (body.shape == 2 && body.height == 0))
        return cast(JPH::SphereShape(body.radius));
    return body.shape == 2 && std::isfinite(body.height) && body.height > 0 &&
           cast(JPH::CapsuleShape(.5f * body.height, body.radius));
}

bool CastPatch(const SurfaceCompression& patch, glm::vec3 origin, ContactEvent& hit) {
    const auto& d = patch.Surface();
    if (!d.collision)
        return false;
    glm::vec3 p(patch.Local(origin)), v = glm::inverse(d.rotation) * hit.direction;
    if (!Finite(p) || !Finite(v))
        return false;
    // Clip to the compression volume, then traverse crossed cells only.
    float lo = 0, hi = hit.distance;
    const glm::vec3 min(0, -d.maxDepth, 0), max(d.width, d.maxRise, d.width);
    for (int a = 0; a < 3; ++a) {
        if (v[a] == 0) {
            if (p[a] < min[a] || p[a] > max[a])
                return false;
            continue;
        }
        const float t0 = (min[a] - p[a]) / v[a], t1 = (max[a] - p[a]) / v[a];
        lo = std::max(lo, std::min(t0, t1));
        hi = std::min(hi, std::max(t0, t1));
        if (lo > hi)
            return false;
    }
    const int n = int(d.texels);
    const float step = d.width / n;
    auto cell = [&](int a) {
        return int(std::clamp((p[a] + lo * v[a]) / step + .5f, 0.f, float(n)));
    };
    int x = cell(0), z = cell(2);
    auto boundary = [&](int i, int a) {
        if (v[a] == 0)
            return std::numeric_limits<float>::infinity();
        return (std::clamp(i + (v[a] > 0 ? .5f : -.5f), 0.f, float(n)) * step - p[a]) / v[a];
    };
    auto triangle = [&](glm::vec3 a, glm::vec3 b, glm::vec3 c) {
        const float t = JPH::RayTriangle(J(p), J(v), J(a), J(b), J(c));
        if (t == FLT_MAX || !(t >= 0 && t <= hit.distance))
            return false;
        hit.normal = d.rotation * glm::normalize(glm::cross(b - a, c - a));
        hit.distance = t;
        return true;
    };
    while (x >= 0 && x <= n && z >= 0 && z <= n) {
        auto a = patch.LocalVertex(x, z), b = patch.LocalVertex(x, z + 1);
        auto c = patch.LocalVertex(x + 1, z), e = patch.LocalVertex(x + 1, z + 1);
        bool found = triangle(a, b, c);
        if (triangle(c, b, e) || found)
            return true;
        const float tx = boundary(x, 0), tz = boundary(z, 2);
        if (std::min(tx, tz) > hi)
            break;
        if (tx <= tz)
            x += v.x > 0 ? 1 : -1;
        if (tz <= tx)
            z += v.z > 0 ? 1 : -1;
    }
    return false;
}
} // namespace

bool ContactEvent::Stamp(worldchannels::WorldChannels& channels, float radius, float depth) const {
    auto* patch = channels.Get<SurfaceCompression>(surface);
    return phase != Phase::End && patch && patch->Instance() == instance &&
           patch->StampAt(point, radius, depth);
}
bool ContactEvent::Stamp(worldchannels::WorldChannels& channels,
                         StampPalette::Id mask,
                         glm::vec3 forward,
                         glm::vec2 size,
                         float depth,
                         bool mirror) const {
    auto* patch = channels.Get<SurfaceCompression>(surface);
    return phase != Phase::End && patch && patch->Instance() == instance &&
           patch->StampTexture(mask, point, forward, size, depth, mirror);
}

std::optional<ContactEvent> ContactEvents::Probe(glm::vec3 origin,
                                                 glm::vec3 direction,
                                                 float reach,
                                                 NodeHandle source) const {
    const float len = glm::length(direction);
    if (!Finite(origin) || !std::isfinite(len) || len <= 0 || !std::isfinite(reach) || reach <= 0)
        return {};
    ContactEvent hit;
    hit.source = source;
    hit.distance = reach;
    hit.direction = direction / len;
    if (targets_) {
        const auto& scene = targets_->Scene();
        targets_->ForEach([&](NodeHandle h) {
            const auto node = NodeHandleSlot(h);
            if (source == h || node >= scene.globalTransform.size() || hit.distance <= 0)
                return;
            auto* row = FindPhysicsBody(scene, node);
            if (row && CastBody(row->body, scene.globalTransform[node], origin, hit))
                hit.target = h;
        });
    }
    if (channels_)
        channels_->ForEach<SurfaceCompression>([&](const SurfaceCompression& patch) {
            if (CastPatch(patch, origin, hit)) {
                hit.surface = patch.Descriptor().id;
                hit.instance = patch.Instance();
                hit.target = kNodeInvalidHandle;
            }
        });
    if (!hit.surface && hit.target == kNodeInvalidHandle)
        return {};
    hit.point = origin + hit.direction * hit.distance;
    return hit;
}

std::span<const ContactEvent> ContactEvents::Update(const NodeSet& locators,
                                                    float reach,
                                                    float moveThreshold,
                                                    glm::vec3 localDirection) {
    events_.clear();
    next_.clear();
    const auto& scene = locators.Scene();
    if ((targets_ && &targets_->Scene() != &scene) || !std::isfinite(moveThreshold) ||
        moveThreshold < 0)
        return {};
    if (scene_ != &scene)
        active_.clear();
    scene_ = &scene;
    size_t i = 0;
    auto end = [&] {
        events_.push_back(active_[i++]);
        events_.back().phase = ContactEvent::Phase::End;
    };
    // Merge the packed sorted handles. No per-frame hash table or polling
    // of untagged nodes. Retire previously touching locators on removal.
    locators.ForEach([&](NodeHandle h) {
        const auto node = NodeHandleSlot(h);
        if (node >= scene.globalTransform.size())
            return;
        const auto& m = scene.globalTransform[node];
        auto hit = Probe(glm::vec3(m[3]), glm::mat3(m) * localDirection, reach, h);
        if (!hit)
            return;
        while (i < active_.size() && active_[i].source < h)
            end();
        if (i < active_.size() && active_[i].source == h) {
            const auto& old = active_[i];
            if (old.target == hit->target && old.instance == hit->instance) {
                ++i;
                const auto delta = hit->point - old.point;
                if (glm::dot(delta, delta) <= moveThreshold * moveThreshold) {
                    next_.push_back(old);
                    return;
                }
                hit->phase = ContactEvent::Phase::Move;
            } else
                end();
        }
        next_.push_back(*hit);
        events_.push_back(*hit);
    });
    while (i < active_.size())
        end();
    next_.swap(active_);
    return events_;
}
} // namespace tour
