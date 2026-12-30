// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Particles/effect_player.h>
#include <utility>
namespace tour::motion {
struct EffectPlayer::Instance {
    Activation active;
    Launch launch;
    uint64_t sequence{};
    std::map<uint32_t, Burst> bursts;
    bool pending{}, stopped{};
};
EffectPlayer::EffectPlayer(uint64_t worldId,
                           uint64_t generation,
                           CaptureBudget bytes,
                           uint32_t slots)
    : world(worldId), view(generation), captures(std::move(bytes)) {
    // Reserve room for the continuous mesh pool, even when it is first
    // enabled after a burst. This reservation creates no GPU resources.
    budget.continuous = smvk::MeshParticlesDesc{}.maxParticles;
    budget.limit = std::min(slots, budget.continuous + maxSlots);
}
EffectPlayer::~EffectPlayer() = default;
bool EffectPlayer::play(const EffectPlan& plan,
                        const Launch& launch,
                        std::string& error,
                        const SourceProvider& provider,
                        std::span<const Override> overrides) {
    error.clear();
    auto reject = [&](const char* reason) {
        error = reason;
        return false;
    };
    auto id = launch.instance;
    if (!world || !view || !id || !launch.generation || !plan.revision ||
        !std::isfinite(glm::dot(launch.origin, launch.origin)) ||
        !(std::abs(glm::dot(launch.rotation, launch.rotation) - 1.f) < .001f))
        return reject("Invalid particle owner or transform");
    if (auto* prev = inspect(id); prev && launch.generation <= prev->generation)
        return reject("Duplicate or stale particle generation");
    if (!live.contains(id) && live.size() >= 128)
        return reject("Particle instance limit reached");
    auto bound = bindEffect(plan, launch.origin, provider, overrides);
    if (!bound.rows.ok) {
        error = bound.rows.error;
        return false;
    }
    if (launch.strict && !bound.rows.warning.empty()) {
        error = bound.rows.warning;
        return false;
    }
    auto& p = live[id];
    if (!p)
        p = std::make_unique<Instance>();
    p->active = std::move(bound);
    p->launch = launch;
    p->sequence = ++sequence;
    p->pending = true;
    p->stopped = false;
    // A row can change owner on insertion or removal. An exact float
    // generation prevents particles sampling the replacement's settings.
    for (auto& row : p->active.rows.emitters)
        row.tail.x = -float(1u + uint32_t(sequence % 0xffffffu));
    auto& r = reports[id];
    r = {};
    r.revision = plan.revision;
    r.started = clock;
    r.generation = launch.generation;
    r.warning = p->active.rows.warning;
    return true;
}
bool EffectPlayer::stop(uint32_t id, uint32_t generation) {
    auto it = live.find(id);
    if (it == live.end() || it->second->stopped || it->second->launch.generation != generation)
        return false;
    it->second->stopped = true;
    return true;
}
void EffectPlayer::advance(double seconds) {
    if (!(seconds > 0) || !std::isfinite(seconds))
        return;
    const double next = fraction + seconds * hz;
    if (next >= double(UINT64_MAX - clock))
        return;
    clock += uint64_t(next);
    fraction = next - std::floor(next);
}
const Playback* EffectPlayer::inspect(uint32_t id) const {
    auto it = reports.find(id);
    return it == reports.end() ? nullptr : &it->second;
}
bool EffectPlayer::hasSprites() const {
    for (auto& [id, p] : live)
        if (!p->stopped && !p->active.rows.emitters.empty())
            return true;
    return false;
}
bool EffectPlayer::hasMeshes() const {
    for (auto& [id, p] : live)
        if (!p->stopped && !p->active.rows.meshEmitters.empty())
            return true;
    return false;
}
void EffectPlayer::appendSprites(std::vector<smvk::ParticleEmitterGpu>& rows, uint32_t limit) {
    for (auto& [id, p] : live) {
        if (p->stopped)
            continue;
        auto& r = reports.at(id);
        r.sprites = 0;
        for (auto& row : p->active.rows.emitters) {
            if (rows.size() >= limit) {
                r.warning = "No sprite emitter rows free";
                break;
            }
            rows.push_back(row);
            ++r.sprites;
        }
    }
}
void EffectPlayer::appendMeshes(std::vector<smvk::MeshParticleEmitterGpu>& rows,
                                uint32_t limit,
                                uint32_t bins) {
    for (auto& [id, p] : live) {
        if (p->stopped)
            continue;
        auto& r = reports.at(id);
        r.meshes = 0;
        for (auto& row : p->active.rows.meshEmitters) {
            if (rows.size() >= limit) {
                r.warning = "No mesh emitter rows free";
                break;
            }
            if (!(row.life.w >= 0 && row.life.w < float(bins))) {
                r.warning = "Mesh palette bin missing";
                continue;
            }
            rows.push_back(row);
            ++r.meshes;
        }
    }
}

void EffectPlayer::record(smvk::ResourceManager& ctx,
                          smvk::RenderGraph& rg,
                          uint32_t flights,
                          uint32_t flight,
                          const glm::mat4& vp,
                          smvk::Extent2D extent,
                          smvk::LogicalImageViewHandle color,
                          smvk::LogicalImageViewHandle depth,
                          const PieceLighting& light) {
    using namespace smvk;
    if (!flights || flight >= flights)
        return;
    // Release all displaced owners first. Capacity cannot depend on
    // whether an expiring owner is sorted before or after a new one.
    std::erase_if(live, [&](auto& entry) {
        auto& [id, p] = entry;
        if (!p->stopped && !p->pending)
            return false;
        if (id == screenOwner) {
            overlay.cancel(ctx, rg);
            screenOwner = 0;
        }
        for (auto& [sink, b] : p->bursts)
            b.destroy(rg, budget);
        p->bursts.clear();
        if (p->stopped)
            reports.erase(id);
        return p->stopped;
    });
    for (auto& [id, p] : live) {
        auto& r = reports.at(id);
        for (auto& [sink, b] : p->bursts) {
            if (!b.mesh())
                continue;
            if (b.stats().expired) {
                b.collect(ctx, flight);
                r.sinks[sink] = b.stats();
                if (!b.stats().counts.granted ||
                    (b.stats().hasMeasurement && b.stats().measured.expired)) {
                    b.destroy(rg, budget);
                    r.sinks[sink].bytes = r.sinks[sink].poseBytes = 0;
                }
            }
        }
    }
    for (auto& [id, p] : live) {
        auto& r = reports.at(id);
        const auto& launch = p->launch;
        if (p->pending) {
            p->pending = false;
            for (auto& [sink, binding] : p->active.bursts) {
                Event event{
                    world, id, launch.generation, sink, r.started, p->sequence, launch.seed};
                event.model = glm::mat4_cast(glm::normalize(launch.rotation));
                event.model[3] = glm::vec4(p->active.rows.origins.at(sink).position, 1);
                if (binding->plan.kernel == Kernel::Fracture) {
                    if (overlay.request(event, view, binding))
                        screenOwner = id;
                    else
                        r.warning = overlay.stats().warning;
                    continue;
                }
                auto& b = p->bursts[sink];
                if (!b.create(ctx,
                              rg,
                              flights,
                              *binding,
                              budget,
                              launch.strict,
                              binding->plan.kernel == Kernel::Surface ? launch.surfaceVertices
                                                                      : 0)) {
                    auto& info = r.sinks[sink];
                    info = b.stats();
                    info.key = binding->plan.key;
                    info.counts = {binding->plan.params.count, 0, 0, binding->plan.params.count};
                    continue;
                }
                if (!b.trigger(event)) {
                    b.destroy(rg, budget);
                    r.sinks[sink].warning = "Invalid particle trigger";
                }
            }
        }
        for (auto& [sink, b] : p->bursts) {
            if (!b.mesh() || b.stats().expired)
                continue;
            bool show = b.prepare(ctx, rg, flight, clock, vp, launch.pose, light);
            r.sinks[sink] = b.stats();
            if (!show)
                continue;
            auto& pass = rg.AddPass("ParticlePieces");
            pass.SetExtent(extent)
                .SetColor({color}, AttachmentLoadOp::Load, AttachmentStoreOp::Store)
                .SetDepth(depth, AttachmentLoadOp::Load, AttachmentStoreOp::Store);
            b.draw(rg, pass);
        }
    }
}
FrameRoute EffectPlayer::route(smvk::ResourceManager& ctx,
                               smvk::RenderGraph& rg,
                               smvk::LogicalImageViewHandle output,
                               smvk::Extent2D extent,
                               smvk::Format format,
                               uint32_t x,
                               uint32_t y) {
    auto path =
        overlay.route(ctx, rg, captures, {world, view, extent, format, x, y}, clock, output);
    if (screenOwner && overlay.phase() != Phase::Active && overlay.phase() != Phase::Pending) {
        if (!overlay.stats().warning.empty())
            reports.at(screenOwner).warning = overlay.stats().warning;
        screenOwner = 0;
    }
    return path;
}
void EffectPlayer::composite(smvk::RenderGraph& rg) {
    overlay.composite(rg);
}
void EffectPlayer::clear(smvk::ResourceManager& ctx, smvk::RenderGraph& rg) {
    for (auto& [id, p] : live)
        for (auto& [sink, b] : p->bursts)
            b.destroy(rg, budget);
    live.clear();
    reports.clear();
    overlay.cancel(ctx, rg);
    screenOwner = 0;
    clock = 0;
    fraction = 0;
    ++view;
}
} // namespace tour::motion
