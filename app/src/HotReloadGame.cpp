// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "HotReloadGame.h"
#include "GameModuleLoader.h"
#include <Engine/Utils/file_watcher.h>

#include <chrono>
#include <cstdio>
#include <thread>
#include <utility>

namespace app {
using namespace std::chrono_literals;
struct HotReloadGame::Impl {
    using Clock = std::chrono::steady_clock;
    reload::Publication publication;
    smvk::FileWatcher watcher;
    reload::Image active;
    TourGameContractV1 expected{};
    std::string generation;
    std::string rejected;
    std::string lastError;
    Clock::time_point nextRead{};
    std::thread::id thread;
    void* state = nullptr;
    const void* services = nullptr;
    unsigned misses = 0;
    bool retry = false;
    bool calling = false;

    Impl(std::filesystem::path root, std::string name)
        : publication(std::move(root), std::move(name)) {}

    // Events are hints. One read reconciles the entire burst. Periodic reads
    // also catch editor atomic saves that retained the old size and timestamp.
    bool Due() {
        if (retry) {
            retry = false;
            rejected.clear();
            lastError.clear();
            return true;
        }
        if (watcher.Overflowed()) {
            std::string error;
            (void)watcher.Reconcile(error);
            return true;
        }
        if (!watcher.Poll(5).empty())
            return true;
        return Clock::now() >= nextRead;
    }

    bool Miss(const std::string& error, bool alreadyReported = false) {
        if (error != lastError) {
            if (!alreadyReported)
                std::fprintf(stderr,
                             "[GameCode] active=%s publication unavailable: %s\n",
                             generation.c_str(),
                             error.c_str());
            lastError = error;
        }
        nextRead = Clock::now() + (misses == 0 ? 25ms : misses == 1 ? 100ms : 500ms);
        if (misses < 2)
            ++misses;
        return false;
    }

    bool Refresh(std::string& error) {
        std::string id;
        if (!publication.Read(id, error))
            return Miss(error);
        nextRead = Clock::now() + 500ms;
        if (generation == id || rejected == id) {
            lastError.clear();
            misses = 0;
            return false;
        }
        reload::Timing t;
        const auto result = reload::TryGeneration(publication, id, expected, active, t, error);
        const bool ok = result == reload::Outcome::Accepted;
        if (result != reload::Outcome::Unavailable || lastError != error)
            std::fprintf(
                stderr,
                "[GameCode] old=%s build=%s %s load=%.3f query=%.3f swap=%.3f unload=%.3f ms %s\n",
                generation.empty() ? "-" : generation.c_str(),
                id.c_str(),
                ok ? "accepted" : "skipped",
                t.loadMs,
                t.queryMs,
                t.swapMs,
                t.unloadMs,
                error.c_str());
        if (result == reload::Outcome::Unavailable)
            return Miss(error, true);
        misses = 0;
        lastError.clear();
        if (ok) {
            rejected.clear();
            generation.swap(id);
        } else if (result == reload::Outcome::Superseded) {
            nextRead = {};
        } else {
            rejected.swap(id);
        }
        return ok;
    }
};

HotReloadGame::HotReloadGame(std::filesystem::path root, std::string name)
    : m(std::make_unique<Impl>(std::move(root), std::move(name))) {}
HotReloadGame::~HotReloadGame() {
    Stop();
}

bool HotReloadGame::Preflight(const TourGameContractV1& expected, std::string& error) {
    if (!m->generation.empty() || m->calling) {
        error = "game already loaded";
        return false;
    }
    error.clear();
    m->thread = std::this_thread::get_id();
    m->expected = expected;
    m->rejected.clear();
    return m->Refresh(error);
}

void HotReloadGame::Start(void* state, const void* services) {
    if (!state || !services || m->state || m->generation.empty() || m->calling ||
        m->thread != std::this_thread::get_id())
        return;
    m->calling = true;
    m->state = state;
    m->services = services;
    m->active.Api().start(state, services);
    m->calling = false;

    // AddFile arms the parent directory and tracks only this leaf. Never use
    // the project exclusion policy here, since it filters build outputs.
    std::string error;
    if (!m->watcher.AddFile(m->publication.Manifest().generic_string(), error) ||
        !m->watcher.Start(smvk::FileWatcher::Policy{}, error)) {
        std::fprintf(
            stderr, "[GameCode] watcher unavailable, using periodic reads: %s\n", error.c_str());
    } else {
        (void)m->watcher.Reconcile(error);
    }
    m->nextRead = {}; // bridge the gap from preflight to watcher registration
}

void HotReloadGame::Update(float dt) {
    if (m->thread != std::this_thread::get_id() || !m->state || m->calling)
        return;
    m->calling = true;
    if (m->Due()) {
        std::string error;
        m->Refresh(error);
    }
    m->active.Api().update(m->state, m->services, dt);
    m->calling = false;
}

void HotReloadGame::Stop() {
    if (m->thread != std::this_thread::get_id() || m->calling || m->generation.empty())
        return;
    m->watcher.Stop();
    if (m->state) {
        m->calling = true;
        m->active.Api().stop(m->state, m->services);
        m->calling = false;
        m->state = nullptr;
        m->services = nullptr;
    }
    m->active.Close();
    m->generation.clear();
}

void HotReloadGame::RequestRetry() {
    if (m->thread == std::this_thread::get_id())
        m->retry = true;
}

const std::string& HotReloadGame::Generation() const {
    return m->generation;
}
} // namespace app
