// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include "GameModule.h"
#include <filesystem>
#include <memory>
#include <string>

namespace app {
// Optional companion to a permanent GameBehaviour. Use on the game thread
// only. The caller owns the state and services from Start through Stop.
class HotReloadGame {
  public:
    HotReloadGame(std::filesystem::path publicationRoot, std::string moduleName);
    ~HotReloadGame();
    HotReloadGame(const HotReloadGame&) = delete;
    HotReloadGame& operator=(const HotReloadGame&) = delete;

    [[nodiscard]] bool Preflight(const TourGameContractV1& expected, std::string& error);
    void Start(void* state, const void* services);
    void Update(float dt);
    void Stop();
    // Schedules one complete reread at the next update, even after rejection.
    void RequestRetry();
    [[nodiscard]] const std::string& Generation() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> m;
};
} // namespace app
