// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "GameModuleLoader.h"
#include "GameBindings.h"
#include <SDL3/SDL_error.h>
#include <SDL3/SDL_loadso.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <utility>

namespace app::reload {
namespace fs = std::filesystem;
namespace {
using Clock = std::chrono::steady_clock;
double Milliseconds(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

bool Generation(const std::string& id) {
    return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == std::string::npos;
}

// The root is a trusted local development tree. Require ordinary files at
// their exact expected locations, including on Windows with junctions.
bool DirectFile(const fs::path& path, std::string& error) {
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(path, ec)) || fs::canonical(path, ec) != path ||
        ec) {
        error = "missing or redirected file " + path.generic_string();
        return false;
    }
    return true;
}
} // namespace

Image::Image(Image&& other) noexcept
    : m_object(std::exchange(other.m_object, nullptr)),
      m_api(std::exchange(other.m_api, TourGameApiV1{})) {}

Image& Image::operator=(Image&& other) noexcept {
    if (this != &other) {
        Close();
        m_object = std::exchange(other.m_object, nullptr);
        m_api = std::exchange(other.m_api, TourGameApiV1{});
    }
    return *this;
}

Image::~Image() {
    Close();
}

void Image::Close() noexcept {
    m_api = {};
    if (m_object)
        SDL_UnloadObject(std::exchange(m_object, nullptr));
}

bool Image::Open(const fs::path& path,
                 const TourGameContractV1& expected,
                 Timing& time,
                 std::string& error) {
    if (m_object || !path.is_absolute()) {
        error = "an empty owner and an absolute module path are required";
        return false;
    }
    const auto name = path.u8string();
    auto begin = Clock::now();
    m_object = SDL_LoadObject(reinterpret_cast<const char*>(name.c_str()));
    time.loadMs = Milliseconds(begin);
    if (!m_object) {
        error = std::string("SDL_LoadObject: ") + SDL_GetError();
        return false;
    }
    begin = Clock::now();
    auto query =
        reinterpret_cast<TourGameQueryV1>(SDL_LoadFunction(m_object, "tour_game_query_v1"));
    if (!query)
        error = std::string("missing tour_game_query_v1: ") + SDL_GetError();
    const bool success = query && QueryGame(query, expected, m_api, error);
    time.queryMs = Milliseconds(begin);
    return success;
}

Publication::Publication(fs::path root, std::string name) : m_name(std::move(name)) {
    if (!root.is_absolute() || m_name.empty() || m_name == "." || m_name == ".." ||
        m_name.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") !=
            std::string::npos)
        return;
    std::error_code ec;
    m_root = fs::canonical(root, ec);
    if (!ec)
        m_manifest = m_root / "current.json";
}

bool Publication::Read(std::string& id, std::string& error) const {
    if (m_manifest.empty()) {
        error = "expected a local absolute publication directory and a fixed library basename";
        return false;
    }
    if (!DirectFile(m_manifest, error))
        return false;
    std::array<char, 513> bytes{};
    std::ifstream in(m_manifest, std::ios::binary);
    in.read(bytes.data(), bytes.size());
    const auto count = in.gcount();
    if (!in.eof() || in.bad() || count == 0 || count == std::streamsize(bytes.size()) ||
        std::find(bytes.data(), bytes.data() + count, '\0') != bytes.data() + count) {
        error = "unreadable, empty or oversized current.json";
        return false;
    }
    using Json = nlohmann::json;
    unsigned keys = 0;
    auto manifest = Json::parse(
        bytes.data(),
        bytes.data() + count,
        [&](int, Json::parse_event_t event, Json&) {
            if (event == Json::parse_event_t::key)
                ++keys;
            return true;
        },
        false);
    if (keys != 3 || !manifest.is_object() || manifest.size() != 3 ||
        !manifest.contains("format") || !manifest["format"].is_number_unsigned() ||
        manifest["format"] != 1 || !manifest.contains("file") || manifest["file"] != m_name ||
        !manifest.contains("generation") || !manifest["generation"].is_string() ||
        !Generation(manifest["generation"].get_ref<const std::string&>())) {
        error = "invalid current.json format, generation or filename";
        return false;
    }
    id = manifest["generation"].get<std::string>();
    return true;
}

bool Publication::Resolve(const std::string& id, fs::path& file, std::string& error) const {
    if (m_manifest.empty() || !Generation(id)) {
        error = "invalid generation or publication root";
        return false;
    }
    const auto path = m_root / "images" / id / m_name;
    if (!DirectFile(path, error))
        return false;
    file = path;
    return true;
}

Outcome TryGeneration(const Publication& publication,
                      const std::string& observed,
                      const TourGameContractV1& expected,
                      Image& active,
                      Timing& timing,
                      std::string& error) {
    fs::path file;
    if (!publication.Resolve(observed, file, error))
        return Outcome::Unavailable;
    Image image;
    const auto finish = [&](Outcome result) {
        const auto start = Clock::now();
        image.Close();
        timing.unloadMs = Milliseconds(start);
        return result;
    };
    if (!image.Open(file, expected, timing, error))
        return finish(Outcome::Rejected);
    std::string latest;
    if (!publication.Read(latest, error))
        return finish(Outcome::Unavailable);
    if (latest != observed) {
        error = "superseded by " + latest;
        return finish(Outcome::Superseded);
    }
    const auto start = Clock::now();
    std::swap(image, active);
    timing.swapMs = Milliseconds(start);
    return finish(Outcome::Accepted);
}
} // namespace app::reload
