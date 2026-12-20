// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Graph/procedural_program.h>
#include <Engine/Rendergraph/particles.h>

namespace tour {

// Shared by the game and the editor's live viewport. Allocate slots by
// compiled route, including zero-weight sites, so fades never rebind
// surviving particles to a different producer.
struct ProceduralFrame {
    struct Body {
        glm::vec3 center, velocity;
        float radius;
    };
    struct Contact {
        std::string surface;
        glm::vec3 point{}, velocity{};
        float distance = 0, impact = 0;
    };
    // Each material has a stable emitter. Per-body spawns share its draw
    // and simulation state, even after the contact leaves the frame.
    std::array<smvk::ParticleContactGpu, smvk::kParticleMaxContacts> spawns{};
    uint32_t spawnCount = 0;
    struct Site {
        glm::vec3 center;
        ProceduralProgram::Inputs inputs;
    };
    std::array<smvk::ParticleEmitterGpu, ProceduralProgram::MaxSprites> sprites{};
    // Average wave producers by active ecotope weight. A second renderer
    // of the same producer contributes more sprites but no extra swell.
    glm::vec4 waveSum{};
    float waveWeight = 0.f;
    glm::vec4 Waves() const {
        return waveSum / std::max(1.f, waveWeight) + glm::vec4(std::max(0.f, 1.f - waveWeight));
    }
    WindLayers wind{};
    ProceduralSurfaces surfaces{};
    size_t spriteCount = 0;

    void Clear() {
        spriteCount = 0;
        spawnCount = 0;
        waveSum = {};
        waveWeight = 0;
        wind.Clear();
        surfaces = {};
    }
    std::span<const smvk::ParticleEmitterGpu> Emitters() const {
        return {sprites.data(), spriteCount};
    }
    bool Append(const ProceduralProgram& program,
                const Site& camera,
                const Site& motion,
                std::span<const Body> bodies,
                unsigned paletteSlot = 4,
                std::span<const Contact> contacts = {}) {
        if (spriteCount + program.SpriteCount() > sprites.size() ||
            wind.Count() + program.FieldCount() > WindLayers::Capacity ||
            surfaces.meshCount + program.MeshCount() > ProceduralSurfaces::MaxMeshes ||
            surfaces.foamCount + program.FoamCount() > ProceduralSurfaces::MaxFoam ||
            paletteSlot > 4 || bodies.size() > WindVolumes::Capacity)
            return false;
        auto moving = motion.inputs;
        if (bodies.empty())
            moving.weight = 0;
        const auto evaluated = program.Evaluate(camera.inputs, moving);
        std::array<uint32_t, ProceduralProgram::MaxSprites> waveSources{};
        size_t waveCount = 0;
        size_t index = 0;
        for (const auto& route : program.Routes()) {
            const auto& out = evaluated.outputs[index++];
            if (route.Surface()) {
                auto layer = out.surface;
                layer.channels.w = float(paletteSlot);
                if (route.producer == ProceduralProgram::Op::TerrainScatter)
                    surfaces.meshes[surfaces.meshCount++] = {layer, route.mesh};
                else
                    surfaces.foam[surfaces.foamCount++] = layer;
                continue;
            }
            if (route.producer == ProceduralProgram::Op::BodyMotion) {
                if (moving.weight <= 0)
                    continue;
                std::array<WindVolume, WindVolumes::Capacity> sources;
                for (size_t i = 0; i < bodies.size(); ++i) {
                    const auto& b = bodies[i];
                    auto& s = sources[i];
                    s = out.field.Sweep(b.center, b.radius, b.velocity);
                    s.flow *= moving.weight;
                    s.lift *= moving.weight;
                }
                wind.Append({sources.data(), bodies.size()}, out.field.grassBend);
                continue;
            }
            const auto& p = out.box;
            const auto& sprite = out.sprites;
            const bool attached = route.Moving();
            const auto center = attached ? motion.center : camera.center;
            const float weight = attached ? moving.weight : camera.inputs.weight;
            auto& row = sprites[spriteCount];
            const float length = glm::length(p.velocity);
            row.color = {sprite.tint, sprite.intensity};
            row.size = {sprite.size, sprite.size * sprite.endRatio, 1.f, float(6101 + spriteCount)};
            row.life = {
                p.life, p.life + p.lifeRange, p.rate * weight, float(smvk::kParticleShape_Box)};
            row.fade = {.12f, .26f, .16f, attached ? 0.f : p.radius};
            row.direction = glm::vec4(length > 0 ? p.velocity : glm::vec3(0, -1, 0), p.spread);
            row.velocity = {.75f * length, 1.25f * length, p.drag, p.gravity};
            row.position = glm::vec4(center, p.radius);
            if (route.producer == ProceduralProgram::Op::WaveSpray) {
                auto end = waveSources.begin() + waveCount;
                if (std::find(waveSources.begin(), end, route.producerId) == end) {
                    waveSources[waveCount++] = route.producerId;
                    waveSum += weight * out.waves;
                    waveWeight += weight;
                }
                row.life.w = float(smvk::kParticleShape_Shore);
                row.fade.w = 0.f;
            }
            row.tail = {0.f, sprite.aspect > 1.f ? -sprite.aspect : 0.f, weight, p.response};
            if (route.producer == ProceduralProgram::Op::SurfaceContact) {
                // Spawn from traveled distance and discrete landing impulses.
                // Neither quantity depends on render dt or camera velocity.
                row.life.w = float(smvk::kParticleShape_Cone);
                row.fade = {.025f, .36f, .22f, 0.f};
                row.tail.y = smvk::kParticleRender_Dust;
                if (route.renderer == ProceduralProgram::Op::GpuSprites)
                    row.color = glm::vec4(sprite.tint * sprite.intensity, 1.f);
                const auto& c = out.contact;
                for (const auto& hit : contacts) {
                    if (spawnCount >= spawns.size())
                        break;
                    if (hit.surface != route.surface ||
                        glm::dot(hit.velocity, hit.velocity) < c.minSpeed * c.minSpeed)
                        continue;
                    const float n =
                        weight * (c.perMeter * hit.distance +
                                  (hit.impact >= c.minImpact && hit.impact > 0 ? c.burst : 0.f));
                    if (n > 0)
                        spawns[spawnCount++] = {hit.point,
                                                uint32_t(spriteCount),
                                                hit.velocity * c.inherit,
                                                std::min(n, 256.f)};
                }
            }
            if (route.renderer == ProceduralProgram::Op::GpuLeaves) {
                row.tail.y = smvk::kParticleRender_Leaf;
                row.size.z = sprite.aspect;
            } else if (route.renderer == ProceduralProgram::Op::GpuLitSprites) {
                if (route.producer == ProceduralProgram::Op::SurfaceContact)
                    row.tail.y = smvk::kParticleRender_Powder;
                else if (sprite.aspect > 1.f) {
                    row.tail.y = smvk::kParticleRender_Strands;
                    row.size.z = sprite.aspect;
                } else
                    row.tail.y = smvk::kParticleRender_Flake;
            }
            ++spriteCount;
        }
        return true;
    }
};
} // namespace tour
