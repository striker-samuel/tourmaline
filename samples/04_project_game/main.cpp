// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// The CONTENT-AS-CODE sample: a standalone project exe. The generated
// project.h (the content ids from the project's asset database —
// samples/04_project_game/project) is a pure constexpr catalog: this
// code programs against stable ids, never paths, never scene indices.
// The GameProject_paks target cooks the paks + the appmanifest next to
// the exe on demand (cmake --build --target GameProject_paks); the
// apphost resolves them exe-relative at run time.
//
//   cmake --build out/build/x64-Release --target GameProject       (exe + project.h)
//   cmake --build out/build/x64-Release --target GameProject_paks  (content)
//   out/build/x64-Release/GameProject.exe                          (runs the entry scene)

#include "AudioRuntime.h"
#ifdef TOUR_GAME_PUBLICATION
#include "HotReloadGame.h"
#else
#include "GameBindings.h"
#endif
#include "Runtime.h"
#include "game/GameContract.h"

// Include the source-tree path explicitly so Visual Studio F12 can
// navigate to the committed header without relying on include-path lookup.
#include "project/project.h"

// project.h includes the optional compiled SPIR-V reflection catalog when
// the shader target generated project_compiled_shaders.h (CMake dependency).
// The path is exe-relative, and the id is NOT an assets.db ShaderKey.
static_assert(project::compiled_shaders::project_lit_frag_hlsl.stage ==
              project::compiled_shaders::Stage::Fragment);
static_assert(!project::compiled_shaders::project_lit_frag_hlsl.path.empty());

#include <Engine/App/world.h>
#include "audio/GraphBackend.h"
#include <memory>

#include <cstddef>
#include <cstdio>
#include <string>
#include <utility>

// ---- THE PROJECT LIT FAMILY DEMO (docs/shader_library_design.md
// Phase B) — AS THE GAME -----------------------------------------
// The two worked-example effects — enemy damage flash (worked example
// A) and runtime wetness (worked example B) — shipped as the sample's
// demonstration material: the scene's first opaque material opts into
// the ProjectLit family (the project-authored lit_hooks_project.hlsli
// compiled into project_lit.*.spv) and a per-frame pulse drives both
// userdata bit fields through the family's hooks. No shader recompile,
// no reupload, no batch split — a family switch is a pipeline pick,
// a userdata change is a CPU write.
//
// THE GAME BEHAVIOUR (app::GameBehaviour — the application-facing
// runtime): onStart adopts the material (the world + the session are
// live by then), the update pulses it. The service elements (the
// scene-aware audio) stack UNDER this through the launch options —
// no nested lifecycle-forwarding wrappers anywhere.
// ---- THE AUTHORED AUDIO-GRAPH DEMO (docs/audio_graph.md) — AS THE
// GAME ------------------------------------------------------------
// Composition root. Only this function maps gameplay names to the
// packaged graph. A middleware backend can supply the same role.
static app::audio::GraphBackend ForestBackend(app::Context& ctx) {
    using namespace app::audio;
    static constexpr const char* calm[] = {"calm"};
    static constexpr const char* storm[] = {"storm"};
    static constexpr Route weather[] = {
        {"WeatherChanged", "Weather", "Clear", calm, 1},
        {"WeatherChanged", "Weather", "Storm", storm, 1, Selection::Sequence, 2.0f},
    };
    static constexpr Point tone[] = {{0, 2000}, {0.5f, 1600}, {1, 900}};
    static constexpr Curve curves[] = {{"CloudCover", "tone", tone, 3}};
    static constexpr Profile forest{"forest", project::audiographs::forest, weather, 2, curves, 1};
    return GraphBackend(ctx.audio(), &forest, 1);
}

class ProjectGame final : public app::GameBehaviour {
  public:
    bool Preflight(std::string& error) {
        static_assert(game::contract.project_id == project::ProjectId);
        return m_code.Preflight(game::contract, error);
    }

    void onStart(app::Context& ctx) override {
        m_context = &ctx;
        m_state = {};
        AdoptMaterial(ctx);
        auto backend = ForestBackend(ctx);
        StartAudio(backend);
        m_code.Start(&m_state, &m_services);
    }
    void onUpdate(app::Context&, float dt) override {
        m_code.Update(dt);
        // Keep the game module in charge of the clock and storm timing.
        if (m_forest && !m_state.storm_requested)
            m_forest->setParameter("CloudCover", m_state.audio_seconds / 10.0f);
    }
    void onStop(app::Context&) override {
        m_code.Stop();
        m_forest.reset();
        m_world = nullptr;
        m_context = nullptr;
    }

  private:
    static void TOUR_GAME_CALL SetMaterial(void* host, uint32_t packed) {
        auto& self = *static_cast<ProjectGame*>(host);
        tour::World* world = self.m_context->world();
        if (self.m_world != world || (world && self.m_topology != world->materialTopologyRevision))
            self.AdoptMaterial(*self.m_context);
        if (world && self.m_material != tour::World::kInvalidIndex &&
            std::as_const(*world).GetMaterial(self.m_material))
            world->SetMaterialUserData(self.m_material, packed);
    }

    static int32_t TOUR_GAME_CALL RequestStorm(void* host, float seconds) {
        auto& self = *static_cast<ProjectGame*>(host);
        if (!self.m_forest || !self.m_forest->setSwitch("Weather", "Storm") ||
            !self.m_forest->post("WeatherChanged", seconds))
            return 0;
        std::printf("[GameProject] audio graph: crossfading to the storm cue (%.1f s)\n", seconds);
        return 1;
    }

    game::State m_state{};
    const game::Services m_services{this, SetMaterial, RequestStorm};
    app::Context* m_context = nullptr;
    tour::World* m_world = nullptr;
    uint64_t m_topology = 0;
    uint32_t m_material = tour::World::kInvalidIndex;
    std::unique_ptr<app::audio::IEmitter> m_forest;
#ifdef TOUR_GAME_PUBLICATION
    app::HotReloadGame m_code{TOUR_GAME_PUBLICATION, TOUR_GAME_FILENAME};
#else
    app::StaticGame m_code;
#endif

    // Picks the scene's first opaque material and opts it into the
    // family. A missing family (engine-only deployment, no
    // project_lit.*.spv) is NOT an error: the renderer's consult
    // reports the StandardLit fallback loudly and the demo simply has
    // no effect to drive.
    void AdoptMaterial(app::Context& ctx) {
        tour::World* world = ctx.world();
        m_world = world;
        m_material = tour::World::kInvalidIndex;
        m_topology = world ? world->materialTopologyRevision : 0;
        if (!world)
            return;
        world->forEachRenderItem(tour::IteratorFlagBit_Renderable | tour::IteratorFlagBit_Opaque |
                                     tour::IteratorFlagBit_StaticVertexFmt,
                                 [&](const tour::World::RenderItem& item) {
                                     if (m_material != tour::World::kInvalidIndex)
                                         return;
                                     if (item.material == tour::World::kInvalidIndex ||
                                         !std::as_const(*world).GetMaterial(item.material))
                                         return;
                                     m_material = item.material;
                                 });
        if (m_material == tour::World::kInvalidIndex)
            return;
        world->SetMaterialShaderFamily(m_material, tour::MaterialShaderFamily::ProjectLit);
        std::printf("[GameProject] ProjectLit family: material %u opts in"
                    " (damage+wetness pulse through the hooks)\n",
                    m_material);
    }

    // Creates the graph instance + starts the authored default cue
    // ("calm" — the bells fade in over four seconds). A missing graph
    // (an engine-only deployment) is NOT an error: the create reports
    // loudly and the demo simply has nothing to drive.
    void StartAudio(app::audio::IBackend& backend) {
        std::string err;
        m_forest = backend.createEmitter("forest", 1, err);
        if (!m_forest) {
            std::printf("[GameProject] audio graph: none (%s)\n", err.c_str());
            return;
        }
        if (!m_forest->setSwitch("Weather", "Clear") || !m_forest->post("WeatherChanged")) {
            std::printf("[GameProject] failed to start clear weather\n");
            m_forest.reset();
            return;
        }
        std::printf("[GameProject] audio graph: forest instance live"
                    " (calm cue, chimes ramps 0 -> 0.6 over 4 s)\n");
    }
};

int main(int argc, const char* argv[]) {
    // COMPILE-TIME content proofs: the catalog is real C++ — the entry
    // scene exists, the pak table is populated, the ids are constexpr.
    static_assert(project::Contains(project::EntryScene), "the catalog must carry the entry scene");
    static_assert(!project::Paks.empty(), "the catalog must carry at least one pak");
    static_assert(project::Contains(project::textures::stone),
                  "the catalog must carry the shared texture");
    // THE QUERY API pins (docs/content_as_code.md): MatchAssets'
    // consteval regex over the generated symbol table. New assets
    // matching a pattern join the result AUTOMATICALLY at the next
    // project.h regeneration + rebuild. (Symbol-name-agnostic by
    // design: the emitted symbol depends on the asset-db history -
    // a fresh checkout derives "game" where a warm tree carries the
    // collision suffix "game_2".)
    static_assert(project::MatchAssets<project::MeshKey, "^game.*$">().size() == 1);
    static_assert(project::Contains(project::MatchAssets<project::MeshKey, "^game.*$">()[0].id));
    static_assert(project::MatchAssets<project::TextureKey, "^stone$">().size() == 1);
    static_assert(project::MatchAssets<project::SoundKey, "^bell.*$">().size() == 1);
    // Kind filtering + empty results + the PATH field.
    static_assert(project::MatchAssets<project::SceneKey, "^game.*$">().size() == 1);
    static_assert(project::MatchAssets<project::ShaderKey, "^.*$">().size() == 0);
    static_assert(project::MatchAssets<project::GiKey, "^.*$">().size() == 0);
    // The authored audio-graph lane (docs/audio_graph.md): the graph
    // is a typed AudioGraphKey like every other asset; the CUES ride
    // the graph asset as generated constants bundling (graph id, cue
    // ordinal).
    static_assert(project::MatchAssets<project::AudioGraphKey, "^forest$">().size() == 1);
    static_assert(project::Contains(project::audiographs::forest));
    static_assert(project::audiocues::forest_storm.cue == 1u);
    static_assert(project::MatchAssets<project::TextureKey,
                                       "^content/models/game/shared/.*\\.png$",
                                       ::project_pipeline::query::MatchField::Path>()
                      .size() == 1);

    // The catalog-driven launch banner (every id the header carries).
    std::printf("[GameProject] content-as-code: project 0x%llX '%s', %zu"
                " catalog asset(s)\n",
                (unsigned long long)project::ProjectId,
                std::string(project::Name).c_str(),
                project::Assets.size());
    for (const auto& pak : project::Paks)
        std::printf("[GameProject] pak '%s' -> %s\n",
                    std::string(pak.name).c_str(),
                    std::string(pak.file).c_str());
    std::printf("[GameProject] entry scene id 0x%llx (identity launch,"
                " never an index)\n",
                (unsigned long long)project::EntryScene);

    // Central run config (the TOURMALINE_* pins): RunGame parses + logs
    // it (the sample's old block, lifted into the runner).

    // ---- THE GAME LAUNCH (app::RunGame — the application boundary) --
    // ONE call: the packaged manifest beside the exe becomes the entry
    // point (unless the caller names one), the session builds before
    // any graphics work, the FATAL compiled-catalog gate proves the
    // game against the deployed content (the typed helper's layout
    // static_asserts at THIS instantiation — the last reinterpret_cast
    // left the tree with it), the SERVICE elements stack under the
    // game element, and the game's own hooks (the ProjectLit demo)
    // carry the gameplay. No viewer config, no manifest rows, no pak
    // filenames in game code.
    app::GameLaunchOptions opts;
    // The service: the scene-aware audio runtime (borrowing the
    // launch's SHARED content session — the same pak images + provider
    // selection the world load resolved through).
    opts.services.push_back([](tour::App& host,
                               tour::WorldRenderer& renderer,
                               std::shared_ptr<tour::World*> worldHandle,
                               const std::shared_ptr<app::ProjectRuntime>& session)
                                -> std::shared_ptr<tour::IAppElement> {
        if (!session)
            return nullptr; // no session (a --pak override): no audio
        return app::MakeAudioRuntime(host, session, std::move(worldHandle), &renderer);
    });
    // The flat table is a first-class compile-time surface: kind-typed
    // queries, no strings (IDENTITY ONLY — the package addressing is
    // selection state, never part of the catalog).
    if (const project::AssetDesc* tex = project::Find(project::textures::stone))
        std::printf("[GameProject] flat table: stone -> kind %u"
                    " '%.*s'\n",
                    unsigned(tex->kind),
                    int(tex->path.size()),
                    tex->path.data());
    ProjectGame game;
    std::string gameError;
    if (!game.Preflight(gameError)) {
#ifdef TOUR_GAME_PUBLICATION
        std::fprintf(stderr,
                     "[GameProject] build GameCode or GameCode_publish before launching.\n");
#endif
        std::fprintf(stderr, "[GameProject] gameplay unavailable: %s\n", gameError.c_str());
        return 1;
    }
    return app::RunGame(&game,
                        argc,
                        argv,
                        project::Assets.data(),
                        project::Assets.size(),
                        project::CatalogFingerprint,
                        std::move(opts));
}
