// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// AudioRuntime — see AudioRuntime.h. The spatial reasoning lives HERE
// (the mixer does no 3D positioning — amplitude/pan/reverb only):
// emitter poses from the merged world's global transforms, the listener
// renderer's active camera, linear distance rolloff + right-axis pan
// per voice per frame.

#include "AudioRuntime.h"

#include <Engine/App/app.h> // tour::App (m_audio)
#include <Engine/App/world.h>
#include <Engine/Audio/audio.h>
#include <Engine/Audio/placement_mix.h>
#include <Engine/Camera/camera.h> // tour::CameraPositioner_FirstPerson
#include <Engine/Renderer/WorldRenderer.h>
#include <Engine/Scene/scene.h>
#include <Engine/Scene/scene_tables.h>
#include <Engine/Scene/spatial_volume.h> // the shared room OBB decode
#include <Engine/Vfs/vfs.h>
#include <map>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace app {

namespace {

// The stable emitter key: (owning cluster, cluster-local node). A
// scene rebuild (resolve) remaps MERGED node ids — this pair never
// moves, so emitter states + their voices survive additive loads and
// RemoveScenes of OTHER scenes (the contract: only the OWNED scene's
// voices stop).
struct EmitterKey {
    tour::WorldPage* cluster;
    uint32_t node;
    bool operator==(const EmitterKey& o) const {
        return cluster == o.cluster && node == o.node;
    }
};
struct EmitterKeyHash {
    size_t operator()(const EmitterKey& k) const {
        return std::hash<void*>()(k.cluster) ^ (std::hash<uint32_t>()(k.node) << 1);
    }
};

struct EmitterState {
    bool autoplayed = false; // playOnLoad fired for this scene life
    tour::VoiceHandle autoplayVoice{};
    float lastVolume = -1.0f;      // change detection (mixer commands
    float lastPan = 0.0f;          // only on real changes)
    bool warnedUnresolved = false; // one log per dead sound id
};

struct CachedClip {
    tour::ClipHandle clip{};
    uint32_t pins = 0; // one per successful ProjectScenes::Prefetch
};

struct ActiveVoice {
    tour::VoiceHandle voice{};
    EmitterKey emitter{}; // stops when the emitter dies
    float gainMul = 1.0f; // PlaySound's gain multiplier
    uint64_t soundId = 0;
};

class AudioRuntimeElement final : public tour::IAppElement {
  public:
    // The LAZY lane (no launch session): the runtime façade + the
    // scene layer build at first use from `tappPath`.
    AudioRuntimeElement(tour::App& host,
                        const std::string& tappPath,
                        std::shared_ptr<tour::World*> worldHandle,
                        tour::WorldRenderer* renderer)
        : AudioRuntimeElement(host,
                              std::string(tappPath),
                              nullptr,
                              std::move(worldHandle),
                              renderer) {}
    // The SHARED lane: the host's content session (one registry, one
    // set of pak images — see MakeAudioRuntime's session form).
    AudioRuntimeElement(tour::App& host,
                        std::shared_ptr<ProjectRuntime> session,
                        std::shared_ptr<tour::World*> worldHandle,
                        tour::WorldRenderer* renderer)
        : AudioRuntimeElement(host, {}, std::move(session), std::move(worldHandle), renderer) {}

  private:
    // The delegating base ctor — exactly one of (tappPath, session):
    // the lazy lane loads the manifest at first use, the shared lane
    // borrows the host's session (the same registry + pak images the
    // launch's world load resolved through — no second universe).
    AudioRuntimeElement(tour::App& host,
                        std::string tappPath,
                        std::shared_ptr<ProjectRuntime> session,
                        std::shared_ptr<tour::World*> worldHandle,
                        tour::WorldRenderer* renderer)
        : m_host(host), m_tappPath(std::move(tappPath)), m_session(std::move(session)),
          m_worldHandle(std::move(worldHandle)), m_renderer(renderer) {}

  public:
    static std::shared_ptr<AudioRuntimeElement> Register(
        std::shared_ptr<AudioRuntimeElement> owner) {
        std::lock_guard lock(SingletonMutex());
        if (!Instance().expired()) {
            std::cerr << "[Audio] rejected second runtime. Detach the active audio host first.\n";
            return {};
        }
        Instance() = owner;
        owner->m_registered = true;
        return owner;
    }

    ~AudioRuntimeElement() override {
        ReleaseClips();
    }

    void onDetach() override {
        std::lock_guard lock(SingletonMutex());
        if (Instance().lock().get() == this)
            Instance().reset();
        ReleaseClips();
    }

    bool Owns(const tour::World& world) const {
        return m_worldHandle && *m_worldHandle == &world;
    }

    const char* ElementName() const override {
        return "AudioRuntime";
    }

    // The layer records no passes (pure CPU update; see onUpdate).
    void onRender(tour::ElementFrame&) override {}

    bool onAttach() override {
        if (!m_registered)
            return false;
        if (!m_host.m_audio.IsInitialized())
            std::cerr << "[Audio] runtime layer over a DISABLED mixer ("
                         "no audio device) — bookkeeping only, voices no-op\n";
        return true;
    }

    void onUpdate(float dt) override {
        (void)dt;
        tour::World* world = m_worldHandle ? *m_worldHandle : nullptr;
        if (!m_registered || !world)
            return;
        if (!EnsureScenes())
            return;
        const ListenerPose listener = ResolveListener();
        // The ENVIRONMENTAL ROOM evaluation (docs/audio_graph.md): the
        // listener's coverage over every authored audio room drives the
        // shared world-SFX reverb send. Runs BEFORE the emitter passes
        // (independent state, no ordering coupling).
        UpdateRooms(*world, listener);
        // Pass 1: the authored emitters (the pak clusters' OWN scenes —
        // the durable rows; the dynamic cluster's spawned entities ride
        // pass 2 through their handles).
        std::unordered_set<EmitterKey, EmitterKeyHash> liveEmitters;
        tour::PlacementMix mix;
        const auto right = glm::cross(listener.forward, listener.up);
        for (size_t ci = 0; ci < world->pages.size(); ++ci) {
            tour::WorldPage* cluster = world->pages[ci].get();
            if (!cluster || cluster->isDynamic)
                continue;
            if (ci >= world->pageMergedNodes.size())
                continue;
            const auto& merged = world->pageMergedNodes[ci];
            for (const ::tour::AudioSourceRow& row : cluster->m_hierarchy.tables.audioSources) {
                const EmitterKey key{cluster, row.node};
                const uint32_t mergedNode =
                    row.node < merged.size() ? merged[row.node] : UINT32_MAX;
                const auto& source = row.source;
                if (source.proximity) {
                    if (!source.sounds.empty() &&
                        mergedNode < world->m_hierarchy.globalTransform.size()) {
                        const auto& slot = source.sounds.front();
                        const auto& transform = world->m_hierarchy.globalTransform[mergedNode];
                        auto offer = [&](uint64_t id, glm::vec3 position) {
                            mix.consider(slot.soundId,
                                         id,
                                         source.spatial,
                                         position - listener.position,
                                         right,
                                         source.volume * slot.gain,
                                         source.minDistance,
                                         source.maxDistance);
                        };
                        if (source.placement) {
                            uint64_t ordinal = 0;
                            for (auto v : source.placement->positions)
                                offer((++ordinal << 32) | mergedNode,
                                      glm::vec3(transform * glm::vec4(v, 1)));
                        } else {
                            offer(mergedNode, glm::vec3(transform[3]));
                        }
                    }
                    continue;
                }
                liveEmitters.insert(key);
                UpdateEmitter(*world, key, &row.source, mergedNode, listener);
            }
        }
        UpdatePlacement(mix);
        // Pass 2: the spawned emitters (the gameplay-handle surface).
        for (const tour::World::AudioSourceEntity& e : world->audioEntities) {
            if (!e.alive || !e.owner)
                continue;
            const EmitterKey key{e.owner, e.clusterNode};
            liveEmitters.insert(key);
            const ::tour::AudioSourceRow* row =
                FindAudioSource(e.owner->m_hierarchy, e.clusterNode);
            if (row)
                UpdateEmitter(*world, key, &row->source, e.mergedNode, listener);
        }
        // Drop states whose emitters vanished (a RemoveScene rebuilt
        // the world; a DestroyAudioSource retired the node): their
        // voices stop, everything else survives.
        {
            auto it = m_emitters.begin();
            while (it != m_emitters.end()) {
                if (liveEmitters.count(it->first) == 0) {
                    if (it->second.autoplayVoice.valid())
                        m_host.m_audio.Stop(it->second.autoplayVoice);
                    it = m_emitters.erase(it);
                } else
                    ++it;
            }
        }
        // A one-shot may finish while its emitter is still alive.
        {
            auto it = m_voices.begin();
            while (it != m_voices.end()) {
                if (liveEmitters.count(it->emitter) == 0) {
                    m_host.m_audio.Stop(it->voice);
                    it = m_voices.erase(it);
                } else if (!m_host.m_audio.IsVoicePlaying(it->voice)) {
                    it = m_voices.erase(it);
                } else
                    ++it;
            }
        }
        // The clip-cache eviction: keep clips while ANY live emitter
        // references them or a pin exists; unload the rest (the
        // "ownership-aware" playback half — the byte-side registry is
        // ProjectScenes'; this is the decoded side).
        {
            std::unordered_set<uint64_t> referenced;
            for (const ActiveVoice& voice : m_voices)
                referenced.insert(voice.soundId);
            for (size_t ci = 0; ci < world->pages.size(); ++ci) {
                tour::WorldPage* cluster = world->pages[ci].get();
                if (!cluster)
                    continue;
                for (const ::tour::AudioSourceRow& row : cluster->m_hierarchy.tables.audioSources)
                    for (const ::tour::AudioSoundRef& s : row.source.sounds)
                        if (s.soundId != 0)
                            referenced.insert(s.soundId);
            }
            for (const tour::World::AudioSourceEntity& e : world->audioEntities) {
                if (!e.alive || !e.owner)
                    continue;
                const ::tour::AudioSourceRow* row =
                    FindAudioSource(e.owner->m_hierarchy, e.clusterNode);
                if (row)
                    for (const ::tour::AudioSoundRef& s : row->source.sounds)
                        if (s.soundId != 0)
                            referenced.insert(s.soundId);
            }
            for (auto& [id, cached] : m_clips) {
                if (cached.pins || referenced.count(id) != 0)
                    continue;
                if (cached.clip.valid())
                    m_host.m_audio.UnloadClip(cached.clip);
                cached.clip = {};
                // (the entry stays — a later play re-decodes)
            }
        }
    }

    // ---- the imperative surface --------------------------------------

    bool Prefetch(uint64_t soundId, std::string& err) {
        if (!EnsureScenes()) {
            err = "audio scene service is unavailable";
            return false;
        }
        CachedClip& cached = m_clips[soundId];
        if (!cached.clip.valid() && !DecodeClip(soundId, cached.clip, err))
            return false;
        if (!m_scenes->Prefetch(soundId, err))
            return false;
        ++cached.pins;
        return true;
    }

    bool Release(uint64_t soundId) {
        if (!EnsureScenes())
            return false;
        auto it = m_clips.find(soundId);
        if (it == m_clips.end() || !it->second.pins || !m_scenes->Release(soundId))
            return false;
        --it->second.pins;
        return true;
    }

    tour::VoiceHandle Play(tour::World& world,
                           uint32_t mergedNode,
                           uint64_t soundId,
                           float gain,
                           std::string* err) {
        if (!EnsureScenes()) {
            if (err)
                *err = "audio scene service is unavailable";
            return {};
        }
        // Resolve the emitter: any live row whose merged node matches
        // (authored via pageMergedNodes, spawned via the registry).
        const EmitterKey key = FindEmitterByMergedNode(world, mergedNode);
        if (key.cluster == nullptr) {
            if (err)
                *err = "node " + std::to_string(mergedNode) + " carries no live audio source";
            return {};
        }
        const ::tour::AudioSourceRow* row = FindAudioSource(key.cluster->m_hierarchy, key.node);
        if (!row) {
            if (err)
                *err = "the emitter's durable row vanished (a rebuild"
                       " raced the play — retry next frame)";
            return {};
        }
        CachedClip& cached = m_clips[soundId];
        std::string decodeErr;
        if (!cached.clip.valid() && !DecodeClip(soundId, cached.clip, decodeErr)) {
            if (err)
                *err = decodeErr;
            return {};
        }
        if (err)
            err->clear();
        const float vol = std::clamp(row->source.volume * gain, 0.0f, 1.0f);
        // The ROUTE: spatial emitters ride the environmental bus
        // (listener-driven rooms reverber them); 2D sources stay
        // direct (music/UI never unintentionally reverberate).
        const tour::AudioRoute route =
            row->source.spatial ? tour::AudioRoute::WorldSfx : tour::AudioRoute::Direct;
        tour::VoiceHandle voice = m_host.m_audio.Play(cached.clip, vol, false, 1.0f, route);
        if (voice.valid())
            m_voices.push_back(ActiveVoice{voice, key, std::max(gain, 0.0f), soundId});
        return voice;
    }

    void Stop(tour::VoiceHandle voice) {
        if (!voice.valid())
            return;
        for (auto it = m_voices.begin(); it != m_voices.end(); ++it)
            if (it->voice.id == voice.id) {
                m_host.m_audio.Stop(voice);
                m_voices.erase(it);
                break;
            }
    }

    bool SetVolume(tour::World& world, uint32_t mergedNode, float vol) {
        bool wrote = false;
        if (mergedNode < world.m_hierarchy.hierarchy.size()) {
            ::tour::AudioSourceRow* row = FindAudioSource(world.m_hierarchy, mergedNode);
            if (row) {
                row->source.volume = std::max(vol, 0.0f);
                wrote = true;
            }
        }
        // The durable copy (the owning cluster's row) keeps the edit
        // across resolves.
        const EmitterKey key = FindEmitterByMergedNode(world, mergedNode);
        if (key.cluster) {
            ::tour::AudioSourceRow* row = FindAudioSource(key.cluster->m_hierarchy, key.node);
            if (row) {
                row->source.volume = std::max(vol, 0.0f);
                wrote = true;
            }
        }
        return wrote;
    }

    void SetListener(const glm::vec3& pos, const glm::vec3& fwd, const glm::vec3& up) {
        if (glm::length(fwd) < 1e-6f) {
            m_listenerPinned = false; // the reset form
            return;
        }
        m_listenerPinned = true;
        m_listener.position = pos;
        m_listener.forward = glm::normalize(fwd);
        m_listener.up = glm::length(up) > 1e-6f ? glm::normalize(up) : glm::vec3(0.0f, 1.0f, 0.0f);
    }

  private:
    struct ListenerPose {
        glm::vec3 position{0.0f};
        glm::vec3 forward{0.0f, 0.0f, -1.0f};
        glm::vec3 up{0.0f, 1.0f, 0.0f};
    };

    ListenerPose ResolveListener() const {
        if (m_listenerPinned || !m_renderer)
            return m_listener;
        // Follow the renderer's active camera (the default; explicit
        // selection stays available through SetListener).
        ListenerPose pose;
        const tour::CameraPositioner_FirstPerson& cam = m_renderer->CameraPositioner();
        pose.position = cam.cameraPosition_;
        pose.forward = cam.getForward();
        const glm::quat q = cam.getOrientation();
        pose.up = q * glm::vec3(0.0f, 1.0f, 0.0f);
        return pose;
    }

    // Sound bytes -> a mixer clip (the pak's Sound blob through the
    // runtime façade). Cached by id; failures leave the cache empty so
    // the next play retries.
    bool DecodeClip(uint64_t soundId, tour::ClipHandle& out, std::string& err) {
        std::string rErr;
        auto bytes = m_scenes->Runtime().ReadAsset(soundId, rErr);
        if (!bytes || bytes->empty()) {
            err = rErr.empty() ? ("sound id 0x" + std::to_string(soundId) +
                                  " is not readable through the project")
                               : rErr;
            return false;
        }
        out = m_host.m_audio.LoadWavFromMemory(bytes->data(), bytes->size());
        if (!out.valid()) {
            err = "the sound decode failed (0x" + std::to_string(soundId) +
                  "): " + m_host.m_audio.LastError();
            return false;
        }
        return true;
    }

    EmitterKey FindEmitterByMergedNode(tour::World& world, uint32_t mergedNode) const {
        if (mergedNode >= world.m_hierarchy.hierarchy.size())
            return EmitterKey{nullptr, 0};
        for (size_t ci = 0; ci < world.pages.size(); ++ci) {
            tour::WorldPage* cluster = world.pages[ci].get();
            if (!cluster || cluster->isDynamic || ci >= world.pageMergedNodes.size())
                continue;
            const auto& merged = world.pageMergedNodes[ci];
            for (const ::tour::AudioSourceRow& row : cluster->m_hierarchy.tables.audioSources) {
                const uint32_t m = row.node < merged.size() ? merged[row.node] : UINT32_MAX;
                if (m == mergedNode)
                    return EmitterKey{cluster, row.node};
            }
        }
        for (const tour::World::AudioSourceEntity& e : world.audioEntities)
            if (e.alive && e.mergedNode == mergedNode && e.owner)
                return EmitterKey{e.owner, e.clusterNode};
        return EmitterKey{nullptr, 0};
    }

    // One emitter's per-frame advance: autoplay (once), attenuation +
    // pan for the autoplay voice, per-voice updates for PlaySound's
    // actives on the same emitter.
    void UpdateEmitter(tour::World& world,
                       const EmitterKey& key,
                       const ::tour::SceneAudioSource* def,
                       uint32_t mergedNode,
                       const ListenerPose& listener) {
        if (!def || mergedNode == UINT32_MAX ||
            mergedNode >= world.m_hierarchy.globalTransform.size())
            return;
        EmitterState& state = m_emitters[key];
        const glm::vec3 pos = glm::vec3(world.m_hierarchy.globalTransform[mergedNode][3]);
        // Autoplay: the authored playOnLoad fires ONCE per scene life
        // (a rebuild drops the state, a fresh scene re-fires — the
        // authored intent).
        if (!state.autoplayed && def->playOnLoad && !def->sounds.empty()) {
            state.autoplayed = true;
            const ::tour::AudioSoundRef& slot = def->sounds.front();
            if (slot.soundId != 0) {
                std::string err;
                CachedClip& cached = m_clips[slot.soundId];
                if (cached.clip.valid() || DecodeClip(slot.soundId, cached.clip, err)) {
                    // Spatial emitters ride the environmental bus (the
                    // listener's room coverage reverber them).
                    state.autoplayVoice = m_host.m_audio.Play(
                        cached.clip,
                        std::clamp(def->volume * slot.gain, 0.0f, 1.0f),
                        slot.loop,
                        1.0f,
                        def->spatial ? tour::AudioRoute::WorldSfx : tour::AudioRoute::Direct);
                    if (state.autoplayVoice.valid())
                        std::cerr << "[Audio] autoplay: node " << mergedNode << " -> sound 0x"
                                  << std::hex << slot.soundId << std::dec
                                  << (slot.loop ? " (loop)" : "") << "\n";
                } else if (!state.warnedUnresolved) {
                    state.warnedUnresolved = true;
                    std::cerr << "[Audio] autoplay failed (sound 0x" +
                                     std::to_string(slot.soundId) + "): " + err + "\n";
                }
            } else if (!state.warnedUnresolved) {
                state.warnedUnresolved = true;
                std::cerr << "[Audio] autoplay skipped: the emitter's"
                             " first slot carries no cooked sound id (a bare"
                             " cook? rebuild with the project ids)\n";
            }
        }
        // Spatialization: linear rolloff between min/max distance, a
        // right-axis pan (the listener-relative direction clamped —
        // the v1 curve), 2D sources bypass both.
        float vol = std::clamp(def->volume, 0.0f, 1.0f);
        float pan = 0.0f;
        if (def->spatial) {
            const glm::vec3 toEmitter = pos - listener.position;
            const float dist = glm::length(toEmitter);
            const float minD = std::max(def->minDistance, 0.0f);
            const float maxD = std::max(def->maxDistance, minD + 1e-3f);
            const float atten = dist <= minD   ? 1.0f
                                : dist >= maxD ? 0.0f
                                               : (maxD - dist) / (maxD - minD);
            vol = std::clamp(vol * atten, 0.0f, 1.0f);
            if (dist > 1e-4f) {
                const glm::vec3 right = glm::normalize(glm::cross(listener.forward, listener.up));
                pan = std::clamp(glm::dot(toEmitter / dist, right), -1.0f, 1.0f);
            }
        }
        // Change-detected mixer commands (no per-frame command spam
        // when nothing moved).
        auto apply = [&](tour::VoiceHandle voice, float mul) {
            if (!voice.valid())
                return;
            const float v = std::clamp(vol * mul, 0.0f, 1.0f);
            m_host.m_audio.SetVoiceSpatial(voice, v, pan);
        };
        if (state.autoplayVoice.valid()) {
            const ::tour::AudioSoundRef* slot =
                !def->sounds.empty() ? &def->sounds.front() : nullptr;
            apply(state.autoplayVoice, slot ? slot->gain : 1.0f);
            // Retire a finished one-shot autoplay (looping ones stay).
            if (!m_host.m_audio.IsVoicePlaying(state.autoplayVoice))
                state.autoplayVoice = {};
        }
        for (ActiveVoice& v : m_voices)
            if (v.emitter == key)
                apply(v.voice, v.gainMul);
    }

    // ---- the environmental room evaluation (docs/audio_graph.md) --
    // The listener's coverage over every AUTHORED audio room (the
    // durable pak clusters' rows — exactly the emitter walk's shape),
    // blended by the ordered-coverage rule: rooms sorted by descending
    // audio priority (stable cluster/node tie-breaks), each
    // contributing remaining*w(room) — the nearest face dominates the
    // weight (spatial_volume.h, the GI placement convention). The
    // leftover coverage stays at the OUTDOOR baseline (wet 0, a short
    // rt60), so rt60/damping stay meaningful with no room winning.
    // Changes push ONE mixer command, change-detected — the smoothing
    // is entirely mixer-thread-side (the wet gainer + the reverb's
    // coefficient glide), immune to frame stalls.
    void UpdateRooms(tour::World& world, const ListenerPose& listener) {
        struct RoomRef {
            tour::WorldPage* cluster;
            size_t clusterIndex;  // world.pages slot (the map key)
            uint32_t clusterNode; // the durable (cluster, node) key
            const tour::SceneAudioRoom* def;
        };
        std::vector<RoomRef> rooms;
        for (size_t ci = 0; ci < world.pages.size(); ++ci) {
            tour::WorldPage* cluster = world.pages[ci].get();
            if (!cluster || cluster->isDynamic)
                continue; // authored rooms only (v1)
            for (const tour::AudioRoomRow& row : cluster->m_hierarchy.tables.audioRooms)
                if (row.room.enabled)
                    rooms.push_back({cluster, ci, row.node, &row.room});
        }
        // Descending audio priority; stable ties (cluster pointer,
        // then node) keep the blend deterministic across frames.
        std::stable_sort(rooms.begin(), rooms.end(), [](const RoomRef& a, const RoomRef& b) {
            if (a.def->priority != b.def->priority)
                return a.def->priority > b.def->priority;
            if (a.cluster != b.cluster)
                return a.cluster < b.cluster;
            return a.clusterNode < b.clusterNode;
        });
        // The ordered-coverage blend.
        constexpr float kOutdoorRt60 = 0.35f;
        constexpr float kOutdoorDamping = 0.5f;
        float remaining = 1.0f;
        float wet = 0.0f, rt60 = 0.0f, damping = 0.0f;
        bool anyShape = false;
        for (const RoomRef& r : rooms) {
            if (remaining <= 0.0f)
                break;
            // Resolve the room's shape against the MERGED transform
            // (never a cached merged id — the map is rebuilt per
            // resolve; the durable key is the cluster + its node).
            const auto& merged = r.clusterIndex < world.pageMergedNodes.size()
                                     ? world.pageMergedNodes[r.clusterIndex]
                                     : std::vector<uint32_t>{};
            const uint32_t m = r.clusterNode < merged.size() ? merged[r.clusterNode] : UINT32_MAX;
            if (m == UINT32_MAX || m >= world.m_hierarchy.globalTransform.size())
                continue;
            const tour::SpatialVolumeBox box =
                tour::VolumeBoxFromGlobalTransform(world.m_hierarchy.globalTransform[m]);
            if (!box.Valid())
                continue; // degenerate/flat: covers nothing
            anyShape = true;
            const float w = tour::SpatialVolumeWeight(
                box, listener.position, r.def->insideFade, r.def->outsideFade);
            if (w <= 0.0f)
                continue;
            const float c = remaining * w;
            wet += c * r.def->wet;
            rt60 += c * r.def->rt60;
            damping += c * r.def->damping;
            remaining *= (1.0f - w);
        }
        (void)anyShape; // (an empty room table keeps the dry default)
        // The leftover coverage: the outdoor baseline.
        rt60 += remaining * kOutdoorRt60;
        damping += remaining * kOutdoorDamping;
        // Change-detected push (no per-frame command spam).
        constexpr float kEps = 1e-3f;
        if (std::fabs(wet - m_envTarget.wet) > kEps || std::fabs(rt60 - m_envTarget.rt60) > kEps ||
            std::fabs(damping - m_envTarget.damping) > kEps) {
            m_envTarget = tour::EnvironmentReverb{wet, rt60, damping};
            m_host.m_audio.SetEnvironmentReverb(m_envTarget);
        }
    }

    // The last-applied environmental target (change detection).
    tour::EnvironmentReverb m_envTarget{};

    // The content session this layer resolves through. THE SHARED LANE (the consolidated
    // content architecture): a --project launch builds ONE session up front (RunPakApp — the
    // manifest adopted into the registry, every listed pak's backend adopted as the preloads
    // resolve, the loose discovery tree registered as an override) and hands it to the element here
    // — the SAME images + provider selection the world load used, no re-read of the archives, no
    // divergent override state. THE LAZY LANE (a host with no launch session): the façade + the
    // scene layer build at FIRST USE from the manifest path.
    std::string m_tappPath; // the lazy lane's manifest (empty on the shared lane)
    std::shared_ptr<ProjectRuntime> m_session; // the SHARED session (null on the lazy lane)
    std::shared_ptr<ProjectRuntime> m_rt;      // the built session (shared or lazily loaded)
    std::unique_ptr<ProjectScenes> m_scenes;
    smvk::OverlayVfs m_vfs;
    // Builds the session + the scene layer on first use; false (once,
    // loud) when the manifest or the paks fail — the layer then no-ops
    // instead of retry-spamming.
    bool EnsureScenes() {
        if (m_scenes)
            return true;
        if (m_sceneInitFailed)
            return false;
        if (!m_rt) {
            if (m_session) {
                // The shared lane: the host's session, verbatim.
                m_rt = m_session;
            } else {
                std::string err;
                auto rt = ProjectRuntime::Load(m_tappPath, err);
                if (!rt) {
                    m_sceneInitFailed = true;
                    std::cerr << "[Audio] the project manifest failed: " << err << " ("
                              << m_tappPath << ") - the audio layer no-ops\n";
                    return false;
                }
                m_rt = std::make_shared<ProjectRuntime>(std::move(*rt));
            }
        }
        auto scenes = std::make_unique<ProjectScenes>(*m_rt, m_vfs);
        if (!scenes->Valid()) {
            m_sceneInitFailed = true;
            std::cerr << "[Audio] the project's paks did not open: " << scenes->OpenError()
                      << " - the audio layer no-ops\n";
            return false;
        }
        m_scenes = std::move(scenes);
        if (m_session)
            std::cerr << "[Audio] session shared with the launch (" << m_rt->PakNames().size()
                      << " pak provider(s),"
                         " the same images + selection)\n";
        return true;
    }
    bool m_sceneInitFailed = false;
    // Detach runs before the host shuts down the mixer. Standalone users
    // can instead drop their element while the host is still alive.
    void ReleaseClips() {
        if (!m_registered)
            return;
        m_registered = false;
        for (const auto& [key, voice] : m_placementVoices)
            m_host.m_audio.Stop(voice.handle);
        m_placementVoices.clear();
        for (const auto& [id, cached] : m_clips)
            if (cached.clip.valid())
                m_host.m_audio.UnloadClip(cached.clip);
        m_clips.clear();
        m_emitters.clear();
        m_voices.clear();
        m_scenes.reset();
    }

    struct AmbientLoop {
        tour::VoiceHandle handle{};
        std::chrono::steady_clock::time_point check{};
        float gain = -1, pan = 0;
    };
    std::map<tour::PlacementMix::Key, AmbientLoop> m_placementVoices;
    std::unordered_set<uint64_t> m_failedLoops;
    void UpdatePlacement(tour::PlacementMix& mix) {
        if ((!mix.count && m_placementVoices.empty()) || !m_host.m_audio.IsInitialized())
            return;
        const auto now = std::chrono::steady_clock::now();
        mix.normalize();
        for (auto it = m_placementVoices.begin(); it != m_placementVoices.end();) {
            if (std::none_of(mix.entries.begin(),
                             mix.entries.begin() + mix.count,
                             [&](const auto& item) { return item.key == it->first; })) {
                m_host.m_audio.Stop(it->second.handle);
                it = m_placementVoices.erase(it);
            } else
                ++it;
        }
        for (size_t i = 0; i < mix.count; ++i) {
            const auto& item = mix.entries[i];
            const uint64_t id = item.key.first;
            if (m_failedLoops.contains(id))
                continue;
            auto& loop = m_placementVoices[item.key];
            auto& voice = loop.handle;
            // Playback state is published asynchronously. Never enqueue another
            // loop just because the mixer has not drained Play yet.
            if (voice.valid() && now >= loop.check) {
                loop.check = now + std::chrono::milliseconds(250);
                if (!m_host.m_audio.IsVoicePlaying(voice)) {
                    m_host.m_audio.Stop(voice);
                    voice = {};
                }
            }
            if (!voice.valid()) {
                auto& cached = m_clips[id];
                std::string err;
                if (!cached.clip.valid() && !DecodeClip(id, cached.clip, err)) {
                    std::cerr << "[Audio] placement sound " << id << ": " << err << "\n";
                    m_failedLoops.insert(id);
                    m_placementVoices.erase(item.key);
                    continue;
                }
                voice = m_host.m_audio.Play(
                    cached.clip, item.gain, true, 1.f, tour::AudioRoute::WorldSfx);
                loop.check = now + std::chrono::milliseconds(250);
                loop.gain = -1;
            }
            if (voice.valid() && (loop.gain != item.gain || loop.pan != item.pan)) {
                m_host.m_audio.SetVoiceSpatial(voice, item.gain, item.pan);
                loop.gain = item.gain;
                loop.pan = item.pan;
            }
        }
    }
    bool m_registered = false;
    tour::App& m_host;
    std::shared_ptr<tour::World*> m_worldHandle;
    tour::WorldRenderer* m_renderer;
    std::unordered_map<EmitterKey, EmitterState, EmitterKeyHash> m_emitters;
    std::unordered_map<uint64_t, CachedClip> m_clips;
    std::vector<ActiveVoice> m_voices;
    bool m_listenerPinned = false;
    ListenerPose m_listener{};

  public:
    // The singleton plumbing (the free functions below).
    static std::weak_ptr<AudioRuntimeElement>& Instance() {
        static std::weak_ptr<AudioRuntimeElement> inst;
        return inst;
    }
    static std::mutex& SingletonMutex() {
        static std::mutex m;
        return m;
    }
};

} // namespace

std::shared_ptr<tour::IAppElement> MakeAudioRuntime(tour::App& host,
                                                    const std::string& tappPath,
                                                    std::shared_ptr<tour::World*> worldHandle,
                                                    tour::WorldRenderer* renderer) {
    return AudioRuntimeElement::Register(
        std::make_shared<AudioRuntimeElement>(host, tappPath, std::move(worldHandle), renderer));
}

std::shared_ptr<tour::IAppElement> MakeAudioRuntime(tour::App& host,
                                                    std::shared_ptr<ProjectRuntime> session,
                                                    std::shared_ptr<tour::World*> worldHandle,
                                                    tour::WorldRenderer* renderer) {
    return AudioRuntimeElement::Register(std::make_shared<AudioRuntimeElement>(
        host, std::move(session), std::move(worldHandle), renderer));
}

// ---- the imperative surface (the singleton forwarders) ----------------

bool PrefetchSound(uint64_t soundId, std::string& err) {
    std::lock_guard<std::mutex> lock(AudioRuntimeElement::SingletonMutex());
    auto inst = AudioRuntimeElement::Instance().lock();
    return inst ? inst->Prefetch(soundId, err) : false;
}

bool ReleaseSound(uint64_t soundId) {
    std::lock_guard<std::mutex> lock(AudioRuntimeElement::SingletonMutex());
    auto inst = AudioRuntimeElement::Instance().lock();
    return inst ? inst->Release(soundId) : false;
}

tour::VoiceHandle PlaySound(tour::World& world,
                            uint32_t emitterNode,
                            uint64_t soundId,
                            float gain,
                            std::string* err) {
    std::lock_guard<std::mutex> lock(AudioRuntimeElement::SingletonMutex());
    auto inst = AudioRuntimeElement::Instance().lock();
    if (!inst || !inst->Owns(world)) {
        if (err)
            *err = "no active audio host for this world";
        return {};
    }
    return inst->Play(world, emitterNode, soundId, gain, err);
}

void StopSound(tour::VoiceHandle voice) {
    std::lock_guard<std::mutex> lock(AudioRuntimeElement::SingletonMutex());
    auto inst = AudioRuntimeElement::Instance().lock();
    if (inst)
        inst->Stop(voice);
}

bool SetAudioSourceVolume(tour::World& world, uint32_t emitterNode, float volume) {
    std::lock_guard<std::mutex> lock(AudioRuntimeElement::SingletonMutex());
    auto inst = AudioRuntimeElement::Instance().lock();
    return inst && inst->Owns(world) && inst->SetVolume(world, emitterNode, volume);
}

void SetListener(const glm::vec3& position, const glm::vec3& forward, const glm::vec3& up) {
    std::lock_guard<std::mutex> lock(AudioRuntimeElement::SingletonMutex());
    auto inst = AudioRuntimeElement::Instance().lock();
    if (inst)
        inst->SetListener(position, forward, up);
}

} // namespace app
