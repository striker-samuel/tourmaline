// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace tour {

// A group owns its defaults. Selecting a different preset never inherits values
// from the previously selected group. No scene or GPU dependencies here.
struct SettingsRegistry {
    enum class GiSource { Automatic, Hybrid, Pages, Live, Baked, Sky, Off };
    struct Gi {
        GiSource source = GiSource::Automatic;
        float intensity = 1.f;
        bool lightmaps = false;
        bool probes = true;
        bool volumes = true;
    };
    struct Shadows {
        unsigned resolution = 1024;
        float distance = 0.f;
        bool contacts = false;
        bool rayTracedSun = false;
    };
    struct Display {
        float scale = 1.f;
    };
    struct Reflections {
        int steps = 32;
        int refine = 4;
    };
    struct Quality {
        std::string gi, shadows, display, reflections;
    };

    std::map<std::string, Gi> gi;
    std::map<std::string, Shadows> shadows;
    std::map<std::string, Display> display;
    std::map<std::string, Reflections> reflections;
    std::map<std::string, Quality> quality;
    std::string active;
    std::string source = "defaults";
    std::string digest = "defaults";
    std::vector<std::string> giCycle, qualityCycle;

    static std::string Next(const std::vector<std::string>& cycle, const std::string& current) {
        if (cycle.empty())
            return {};
        auto it = std::find(cycle.begin(), cycle.end(), current);
        return it == cycle.end() || ++it == cycle.end() ? cycle.front() : *it;
    }

    // Parse into a fresh registry. Validate forward references before publishing.
    static SettingsRegistry Parse(std::istream& input) {
        SettingsRegistry result;
        std::map<std::string, Section> sections;
        Section* section = nullptr;
        std::string line;
        unsigned number = 0;
        while (std::getline(input, line)) {
            if (++number == 1 && line.starts_with("\xEF\xBB\xBF"))
                line.erase(0, 3);
            auto text = Trim(line.substr(0, line.find_first_of(";#")));
            if (text.empty())
                continue;
            const auto where = "line " + std::to_string(number) + ": ";
            if (text.front() == '[' && text.back() == ']') {
                auto name = Trim(text.substr(1, text.size() - 2));
                auto [it, added] = sections.try_emplace(name);
                if (!added || name.empty())
                    throw std::runtime_error(where + "duplicate or empty section " + name);
                section = &it->second;
                continue;
            }
            auto split = text.find('=');
            if (!section || split == std::string::npos)
                throw std::runtime_error(where + "expected section and key=value");
            auto key = Trim(text.substr(0, split));
            auto value = Trim(text.substr(split + 1));
            if (key.empty() || value.empty() || !section->emplace(key, value).second)
                throw std::runtime_error(where + "duplicate or empty setting " + key);
        }
        if (input.bad() || !input.eof())
            throw std::runtime_error("settings read failed");

        for (const auto& [id, values] : sections) {
            auto dot = id.find('.');
            auto kind = id.substr(0, dot);
            auto name = dot == std::string::npos ? std::string{} : id.substr(dot + 1);
            if (id != "settings" && (name.empty() || name.find(',') != std::string::npos))
                throw std::runtime_error("expected group.name in [" + id + "]");
            if (values.empty())
                throw std::runtime_error("empty section [" + id + "]");
            for (const auto& [key, value] : values) {
                const auto error = "[" + id + "] " + key + "=" + value;
                if (id == "settings") {
                    if (key == "active")
                        result.active = value;
                    else if (key == "gi_cycle")
                        result.giCycle = List(value, error);
                    else if (key == "quality_cycle")
                        result.qualityCycle = List(value, error);
                    else
                        throw std::runtime_error(error);
                } else if (kind == "quality") {
                    auto& q = result.quality[name];
                    if (key == "gi")
                        q.gi = value;
                    else if (key == "display")
                        q.display = value;
                    else if (key == "shadows")
                        q.shadows = value;
                    else if (key == "reflections")
                        q.reflections = value;
                    else
                        throw std::runtime_error(error);
                } else if (kind == "gi") {
                    auto& g = result.gi[name];
                    if (key == "source") {
                        static const std::map<std::string, GiSource> modes{
                            {"auto", GiSource::Automatic},
                            {"hybrid", GiSource::Hybrid},
                            {"pages", GiSource::Pages},
                            {"live", GiSource::Live},
                            {"baked", GiSource::Baked},
                            {"sky", GiSource::Sky},
                            {"off", GiSource::Off}};
                        auto it = modes.find(value);
                        if (it == modes.end())
                            throw std::runtime_error(error);
                        g.source = it->second;
                    } else if (key == "intensity")
                        g.intensity = Number(value, 0.f, 2.f, error);
                    else if (key == "lightmaps")
                        g.lightmaps = Boolean(value, error);
                    else if (key == "probes")
                        g.probes = Boolean(value, error);
                    else if (key == "volumes")
                        g.volumes = Boolean(value, error);
                    else
                        throw std::runtime_error(error);
                } else if (kind == "shadows") {
                    auto& s = result.shadows[name];
                    if (key == "resolution") {
                        s.resolution = Number(value, 512u, 4096u, error);
                        if (s.resolution & (s.resolution - 1))
                            throw std::runtime_error(error);
                    } else if (key == "distance")
                        s.distance = Number(value, 0.f, 1200.f, error);
                    else if (key == "contacts")
                        s.contacts = Boolean(value, error);
                    else if (key == "ray_traced_sun")
                        s.rayTracedSun = Boolean(value, error);
                    else
                        throw std::runtime_error(error);
                } else if (kind == "display" && key == "scale") {
                    result.display[name].scale = Number(value, 0.25f, 2.f, error);
                } else if (kind == "reflections") {
                    auto& r = result.reflections[name];
                    if (key == "steps")
                        r.steps = Number(value, 1, 128, error);
                    else if (key == "refine")
                        r.refine = Number(value, 0, 8, error);
                    else
                        throw std::runtime_error(error);
                } else
                    throw std::runtime_error(error);
            }
        }
        if (!result.active.empty())
            Require(result.quality, result.active, "active");
        for (const auto& name : result.qualityCycle)
            Require(result.quality, name, "quality_cycle");
        for (const auto& name : result.giCycle)
            Require(result.gi, name, "gi_cycle");
        for (const auto& [id, q] : result.quality) {
            Require(result.gi, q.gi, id + ".gi");
            Require(result.display, q.display, id + ".display");
            Require(result.shadows, q.shadows, id + ".shadows");
            Require(result.reflections, q.reflections, id + ".reflections");
        }
        return result;
    }

    static SettingsRegistry ParseBytes(std::span<const uint8_t> bytes) {
        if (bytes.empty() || std::find(bytes.begin(), bytes.end(), 0) != bytes.end())
            throw std::runtime_error("empty or invalid settings payload");
        std::istringstream input(std::string(bytes.begin(), bytes.end()));
        auto result = Parse(input);
        // Fingerprint exactly the bytes accepted by this load. Reopening a
        // loose path later can observe a different file.
        uint64_t hash = 14695981039346656037ULL;
        for (auto byte : bytes)
            hash = (hash ^ byte) * 1099511628211ULL;
        char text[32];
        std::snprintf(text, sizeof(text), "fnv1a64:%016llx", static_cast<unsigned long long>(hash));
        result.digest = text;
        result.source = "memory";
        return result;
    }

    static SettingsRegistry Load() {
        SettingsRegistry result;
        TryLoadLoose(result);
        return result;
    }

    static bool TryLoadLoose(SettingsRegistry& result) {
        const char* path = std::getenv("TOURMALINE_SETTINGS");
        const bool custom = path && *path;
        if (!custom)
            path = "settings.ini";
        try {
            std::ifstream input(path, std::ios::binary);
            if (input) {
                std::vector<uint8_t> bytes(std::istreambuf_iterator<char>(input), {});
                result = ParseBytes(bytes);
                result.source =
                    "loose:" + std::filesystem::absolute(path).lexically_normal().generic_string();
                return true;
            }
            if (custom || std::filesystem::exists(path))
                throw std::runtime_error("cannot open file");
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[Settings] %s: %s\n", path, e.what());
        }
        return false;
    }

  private:
    using Section = std::map<std::string, std::string>;

    static std::string Trim(const std::string& s) {
        auto first = s.find_first_not_of(" \t\r");
        return first == s.npos ? "" : s.substr(first, s.find_last_not_of(" \t\r") - first + 1);
    }

    static std::vector<std::string> List(const std::string& text, const std::string& error) {
        std::vector<std::string> result;
        size_t start = 0;
        for (;;) {
            auto end = text.find(',', start);
            auto name = Trim(text.substr(start, end - start));
            if (name.empty() || std::find(result.begin(), result.end(), name) != result.end())
                throw std::runtime_error(error);
            result.push_back(name);
            if (end == text.npos)
                return result;
            start = end + 1;
        }
    }

    static bool Boolean(const std::string& value, const std::string& error) {
        if (value == "true" || value == "false")
            return value == "true";
        throw std::runtime_error(error);
    }

    template <class T>
    static T Number(const std::string& value, T low, T high, const std::string& error) {
        T n{};
        auto end = value.data() + value.size();
        auto [p, ec] = std::from_chars(value.data(), end, n);
        if (ec != std::errc{} || p != end || !std::isfinite(n) || n < low || n > high)
            throw std::runtime_error(error);
        return n;
    }

    template <class T>
    static void Require(const std::map<std::string, T>& group,
                        const std::string& name,
                        const std::string& key) {
        if (!group.contains(name))
            throw std::runtime_error(key + " needs a valid preset, got '" + name + "'");
    }
};

} // namespace tour
