// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "GameModuleLoader.h"
#include "HotReloadGame.h"
#include "game_module_fixture.h"

#include <cassert>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <thread>
#include <utility>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#elif defined(__linux__)
#include <dlfcn.h>
#endif

namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;
constexpr TourGameContractV1 contract{TOUR_GAME_ABI,
                                      sizeof(TourGameApiV1),
                                      1,
                                      sizeof(FixtureServices),
                                      1,
                                      sizeof(FixtureState),
                                      alignof(FixtureState),
                                      0,
                                      0x1234,
                                      0x5678};

struct Lab {
    fs::path root;
    std::string name;
    char** files;
    unsigned next = 0;
    Lab(char** fixtures)
        : name("GameCode" + fs::path(fixtures[0]).extension().string()), files(fixtures) {
        root = fs::temp_directory_path() /
               ("tour_game_module_" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        assert(fs::create_directory(root));
        root = fs::canonical(root);
    }
    ~Lab() {
        fs::remove_all(root);
    }
    fs::path Path(const std::string& id) const {
        return root / "images" / id / name;
    }

    std::string Stage(int fixture) {
        char id[33]{};
        std::snprintf(id, sizeof(id), "%032x", ++next);
        assert(fs::create_directories(Path(id).parent_path()));
        if (fixture >= 0)
            fs::copy_file(files[fixture], Path(id));
        return id;
    }
    void Manifest(const std::string& bytes) {
        const auto tmp = root / "current.tmp";
        std::ofstream out(tmp, std::ios::binary);
        out << bytes;
        out.close();
        assert(out);
        fs::rename(tmp, root / "current.json");
    }
    void Publish(const std::string& id) {
        Manifest("{\"format\":1,\"generation\":\"" + id + "\",\"file\":\"" + name + "\"}\n");
    }
    void CheckRetired(const std::string& id) const {
        // Windows locks an open DLL. Linux may retain an unused mapping,
        // but the C fixtures have no TLS or GNU-unique static symbols.
#ifdef _WIN32
        assert(GetModuleHandleW(Path(id).c_str()) == nullptr);
#elif defined(__linux__)
        void* resident = dlopen(Path(id).c_str(), RTLD_NOLOAD | RTLD_LAZY);
        if (resident)
            dlclose(resident);
        assert(!resident);
#endif
    }
};

struct Trace {
    app::HotReloadGame* game;
    FixtureState* state;
    unsigned visits = 0;
};
void TOUR_GAME_CALL Visit(void* opaque, void* state) {
    auto& t = *static_cast<Trace*>(opaque);
    assert(t.state == state);
    ++t.visits;
    // A service must not re-enter gameplay or retire the code calling it.
    if (t.visits == 1) {
        t.game->Update(10);
        t.game->Stop();
    }
}

void CheckPublication(Lab& lab) {
    using namespace app::reload;
    std::string id, error;
    Publication pub(lab.root, lab.name);
    assert(!pub.Read(id, error));
    app::HotReloadGame stopped(lab.root, lab.name);
    assert(!stopped.Preflight(contract, error));
    stopped.Stop();
    const auto a = lab.Stage(0);
    const auto b = lab.Stage(1);
    lab.Publish(a);
    assert(pub.Read(id, error) && id == a);
    assert(!Publication(".", lab.name).Read(id, error));
    assert(!Publication(lab.root, "../" + lab.name).Read(id, error));
    fs::path resolved;
    assert(!pub.Resolve("../", resolved, error));
    for (const auto& bad :
         {std::string(32, 'A'), std::string(32, 'g'), std::string(31, '0'), std::string("../")}) {
        lab.Publish(bad);
        assert(!pub.Read(id, error));
    }
    lab.Manifest(std::string(513, 'a'));
    assert(!pub.Read(id, error));
    lab.Manifest("{\"format\":1,\"generation\":\"" + a + "\",\"file\":\"../" + lab.name + "\"}");
    assert(!pub.Read(id, error));
    lab.Manifest("{\"format\":2,\"generation\":\"" + a + "\",\"file\":\"" + lab.name + "\"}");
    assert(!pub.Read(id, error));
    lab.Manifest("{\"format\":1,\"format\":1,\"generation\":\"" + a + "\",\"file\":\"" + lab.name +
                 "\"}");
    assert(!pub.Read(id, error));
    lab.Manifest("{}");
    assert(!pub.Read(id, error));

    const auto link = lab.Stage(-1);
    std::error_code ec;
    fs::create_symlink(lab.Path(a), lab.Path(link), ec);
    if (!ec)
        assert(!pub.Resolve(link, resolved, error));

    lab.Publish(a);
    Image active;
    Timing t;
    assert(TryGeneration(pub, a, contract, active, t, error) == Outcome::Accepted);
    const auto before = active.Api().update;
    // B was observed, then the publisher completed C before B could commit.
    lab.Publish(b);
    assert(pub.Read(id, error) && id == b);
    const auto c = lab.Stage(0);
    lab.Publish(c);
    assert(TryGeneration(pub, id, contract, active, t, error) == Outcome::Superseded);
    assert(before == active.Api().update);
    lab.CheckRetired(b);
    Image moved(std::move(active));
    assert(!active.Api().update && moved.Api().update == before);
    moved.Close();
    moved.Close();
    lab.CheckRetired(a);
    auto stale = contract;
    ++stale.state_version;
    assert(!stopped.Preflight(stale, error));
    assert(error.find("state_version") != std::string::npos);
    lab.CheckRetired(c);
}

void CheckMissedNotification(Lab& lab) {
    std::string error;
    const auto a = lab.Stage(0);
    lab.Publish(a);
    FixtureState state{};
    app::HotReloadGame game(lab.root, lab.name);
    Trace trace{&game, &state};
    FixtureServices services{&trace, Visit};
    assert(game.Preflight(contract, error));
    // The publication temporarily disappears between preflight and attach.
    // Registration fails, forcing recovery from a periodic reread alone.
    fs::remove(lab.root / "current.json");
    game.Start(&state, &services);
    game.Update(1);
    assert(game.Generation() == a && state.total == 1);
    const auto b = lab.Stage(1);
    lab.Publish(b);
    std::this_thread::sleep_for(100ms);
    std::thread wrongThread([&] {
        game.Update(10);
        game.Stop();
    });
    wrongThread.join();
    assert(state.ticks == 1 && state.stops == 0);
    game.Update(1);
    assert(game.Generation() == b && state.total == 11);
    game.Stop();
    assert(state.stops == 1);
    lab.CheckRetired(a);
    lab.CheckRetired(b);
}

void CheckLive(Lab& lab) {
    std::string error;
    const auto a = lab.Stage(0);
    lab.Publish(a);
    app::HotReloadGame game(lab.root, lab.name);
    FixtureState state{};
    Trace trace{&game, &state};
    FixtureServices services{&trace, Visit};
    assert(game.Preflight(contract, error));
    game.Start(&state, &services);
    game.Start(&state, &services);
    for (int i = 0; i < 3; ++i)
        game.Update(1);
    const auto b = lab.Stage(1);
    lab.Publish(b);
    game.RequestRetry();
    game.Update(1);
    game.Update(1);
    assert(state.ticks == 5 && state.total == 23 && state.starts == 1 && state.stops == 0);
    assert(game.Generation() == b);
    lab.CheckRetired(a);

    const auto tick = [&](const std::string& id, uint32_t step) {
        const auto oldId = game.Generation();
        const auto old = state;
        game.RequestRetry();
        game.Update(1);
        assert(game.Generation() == id);
        assert(state.total == old.total + step && state.ticks == old.ticks + 1);
        assert(state.starts == 1 && state.stops == 0 && trace.visits == state.ticks);
        if (oldId != id)
            lab.CheckRetired(oldId);
    };
    for (int i = 2; i <= 10; ++i) {
        auto good = lab.Stage(0);
        lab.Publish(good);
        tick(good, 1);
        auto bad = lab.Stage(i);
        lab.Publish(bad);
        tick(good, 1);
        lab.CheckRetired(bad);
        game.Update(1);
        assert(game.Generation() == good);
        auto recovery = lab.Stage(1);
        lab.Publish(recovery);
        tick(recovery, 10);
    }

    auto previous = game.Generation();
    auto interrupted = lab.Stage(-1);
    tick(previous, 10); // staging alone does not publish
    lab.Publish(interrupted);
    tick(previous, 10);
    fs::copy_file(lab.files[0], lab.Path(interrupted));
    tick(interrupted, 1);
    auto skipped = lab.Stage(0);
    lab.Publish(skipped);
    const auto newest = lab.Stage(1);
    lab.Publish(newest);
    tick(newest, 10);
    lab.Publish(newest);
    tick(newest, 10);

    // Normal notification and periodic fallback must both work without a
    // manual retry. A slow builder must not stall gameplay in the interim.
    const auto next = lab.Stage(0);
    lab.Publish(next);
    for (int tries = 0; game.Generation() != next && tries < 150; ++tries) {
        std::this_thread::sleep_for(10ms);
        game.Update(1);
    }
    assert(game.Generation() == next);
    const auto oldTicks = state.ticks;
    for (int i = 0; i < 100; ++i) {
        const int type = 1 - (i & 1);
        auto nextId = lab.Stage(type);
        lab.Publish(nextId);
        tick(nextId, type ? 10 : 1);
    }
    assert(state.ticks == oldTicks + 100);
    previous = game.Generation();
    game.Stop();
    game.Stop();
    game.Update(1);
    assert(state.stops == 1 && state.starts == 1 && state.ticks == oldTicks + 100);
    lab.CheckRetired(previous);
}
} // namespace

int main(int argc, char** argv) {
    assert(argc == 12);
    Lab lab(argv + 1);
    CheckPublication(lab);
    CheckMissedNotification(lab);
    CheckLive(lab);
}
