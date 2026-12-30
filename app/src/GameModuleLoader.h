// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include "GameModule.h"
#include <filesystem>
#include <string>

struct SDL_SharedObject;

namespace app::reload {
struct Timing {
    double loadMs = 0, queryMs = 0, swapMs = 0, unloadMs = 0;
};

// One handle owns one table. A moved-from owner never retains a callable
// address. The system loader may cache mappings after our reference closes.
class Image {
  public:
    Image() = default;
    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;
    Image(Image&& other) noexcept;
    Image& operator=(Image&& other) noexcept;
    ~Image();
    void Close() noexcept;

    bool Open(const std::filesystem::path& path,
              const TourGameContractV1& expected,
              Timing& time,
              std::string& error);
    const TourGameApiV1& Api() const {
        return m_api;
    }

  private:
    SDL_SharedObject* m_object = nullptr;
    TourGameApiV1 m_api{};
};

class Publication {
  public:
    Publication(std::filesystem::path root, std::string name);
    bool Read(std::string& id, std::string& error) const;
    bool Resolve(const std::string& id, std::filesystem::path& file, std::string& error) const;
    const std::filesystem::path& Manifest() const {
        return m_manifest;
    }

  private:
    std::filesystem::path m_root;
    std::filesystem::path m_manifest;
    std::string m_name;
};

enum class Outcome { Accepted, Rejected, Superseded, Unavailable };

// Load a build observed earlier. Check the publication again after query.
// A rejected or superseded candidate cannot mutate the running game.
Outcome TryGeneration(const Publication& publication,
                      const std::string& observed,
                      const TourGameContractV1& expected,
                      Image& active,
                      Timing& timing,
                      std::string& error);
} // namespace app::reload
