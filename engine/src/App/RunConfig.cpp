// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Central TOURMALINE_* parser (see App/RunConfig.h). Semantics replicate the
// historical per-site getenv blocks exactly; each entry notes its origin so
// future migrations can delete the old site with confidence.

#include <Engine/App/RunConfig.h>
#include <Engine/WorldPartition/WeatherState.h>

#include <SDL3/SDL_filesystem.h>
#include <algorithm> // std::clamp (the giIntensity pin bound)
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#ifndef _WIN32
#include <unistd.h> // ::environ (the process environment; MSVC uses _environ)
#endif

// NOTE: no extern for _environ here — <cstdlib> already declares it (as a
// macro over __p__environ on MSVC); redeclaring trips C4273. On POSIX the
// same holds via <unistd.h> above - the WarnUnknown loop qualifies ::environ
// (a block-scope `extern char** environ;` inside namespace engine would
// declare tour::environ, an undefined reference).

namespace tour {
namespace {

const char* Get(const char* name) {
    return std::getenv(name);
}

bool Present(const char* name) {
    return std::getenv(name) != nullptr;
}

int ToInt(const char* v, int fallback) {
    if (!v)
        return fallback;
    return std::atoi(v);
}

float ToFloat(const char* v, float fallback) {
    if (!v)
        return fallback;
    return static_cast<float>(std::strtod(v, nullptr));
}

std::string Trimmed(const char* s) {
    std::string_view v{s ? s : ""};
    while (!v.empty() &&
           (v.front() == ' ' || v.front() == '\t' || v.front() == '\r' || v.front() == '\n'))
        v.remove_prefix(1);
    while (!v.empty() &&
           (v.back() == ' ' || v.back() == '\t' || v.back() == '\r' || v.back() == '\n'))
        v.remove_suffix(1);
    return std::string(v);
}

#if defined(_WIN32)
int StrCaseCmp(const char* a, const char* b) {
    return _stricmp(a, b);
}
#else
int StrCaseCmp(const char* a, const char* b) {
    return strcasecmp(a, b);
}
#endif

constexpr struct {
    const char* name;
    PlacementFieldMode mode;
} fieldModes[] = {{"baseline", PlacementFieldMode::Baseline},
                  {"schedule", PlacementFieldMode::Schedule},
                  {"direct", PlacementFieldMode::DirectMask},
                  {"combined", PlacementFieldMode::Combined}};

bool IsOnOff(const std::string& s, bool& out) {
    if (s == "1" || StrCaseCmp(s.c_str(), "on") == 0) {
        out = true;
        return true;
    }
    if (s == "0" || StrCaseCmp(s.c_str(), "off") == 0) {
        out = false;
        return true;
    }
    return false;
}

} // namespace

bool EnvBoolAtoi(const char* v) {
    return v && std::atoi(v) != 0;
}

bool EnvExactZeroKill(const char* v) {
    return v && std::strcmp(v, "0") == 0;
}

bool ParseVec3(const char* v, float& x, float& y, float& z) {
    return v && std::sscanf(v, "%f,%f,%f", &x, &y, &z) == 3;
}

bool RunConfig::PrepareContentDir(const std::string& cliOverride) {
    namespace fs = std::filesystem;
    if (!cliOverride.empty())
        contentDir = cliOverride;
    if (contentDir.empty())
        return true;
    std::error_code ec;
    const auto root = fs::absolute(contentDir, ec);
    if (ec || !fs::is_directory(root, ec)) {
        std::fprintf(
            stderr, "Invalid --content-dir '%s' (expected a directory)\n", contentDir.c_str());
        return false;
    }
    contentDir = root.generic_string();
    return true;
}

std::string RunConfig::ResolveContentPath(const std::string& path) const {
    namespace fs = std::filesystem;
    if (contentDir.empty() || path.empty())
        return path;
    const fs::path entry(path);
    if (entry.has_root_path())
        return path;
    const auto first = *entry.begin();
    if (first == "." || first == "..")
        return path;

    const fs::path root(contentDir);
    // Explicit store-relative spellings take precedence over stale build copies.
    if (first == "content")
        return (root / entry.lexically_relative("content")).generic_string();
    if (first == "paks")
        return (root / entry).generic_string();

    // Keep existing working-directory and packaged game launches intact.
    std::error_code ec;
    if (fs::exists(entry, ec))
        return path;
    if (fs::exists(root / entry, ec))
        return (root / entry).generic_string();
    if (!entry.has_parent_path() && (entry.extension() == ".pak" || entry.extension() == ".tapp"))
        return (root / "paks" / entry).generic_string();
    return path;
}

RunConfig RunConfig::Parse() {
    RunConfig c;
    c.contentDir = Trimmed(Get("TOURMALINE_CONTENT_DIR"));
    // The local Ninja configuration is deliberately excluded from portable packs.
    if (c.contentDir.empty()) {
        if (const char* base = SDL_GetBasePath()) {
            std::ifstream hint(std::filesystem::path(base) / "tourmaline-content-dir.txt");
            std::getline(hint, c.contentDir);
        }
    }
    const char* v = nullptr;

    // Strict unsigned-decimal seed. 0 is valid, unlike a truthy/falsey pin.
    if ((v = Get("TOURMALINE_RNG_SEED")) != nullptr) {
        const std::string raw = Trimmed(v);
        uint64_t seed = 0;
        const auto [end, error] = std::from_chars(raw.data(), raw.data() + raw.size(), seed, 10);
        if (error == std::errc{} && end == raw.data() + raw.size())
            c.rngSeed = seed;
        else
            std::fprintf(
                stderr, "[RunConfig] bad TOURMALINE_RNG_SEED (want uint64 decimal): %s\n", v);
    }

    // Camera (WorldRenderer.cpp:530,545,556).
    if ((v = Get("TOURMALINE_CAM_FWD")) != nullptr)
        c.camFwd = v;
    if ((v = Get("TOURMALINE_CAM_POS")) != nullptr)
        c.camPos = v;
    if ((v = Get("TOURMALINE_CAM_YAW")) != nullptr)
        c.camYawDeg = static_cast<float>(std::strtod(v, nullptr));
    if ((v = Get("TOURMALINE_FOV")) != nullptr)
        c.camFovDeg = static_cast<float>(std::strtod(v, nullptr));
    if ((v = Get("TOURMALINE_SKY_COLOR")) != nullptr)
        c.skyColor = v;
    if ((v = Get("TOURMALINE_PLANAR_REFLECTION")) != nullptr)
        c.planarReflection = v;

    // AA pin (validated once here; the snapshot re-applies after every
    // scene seed). Accepts both historical spellings (msaa2x|msaa,
    // smaat2x|t2x); invalid warns and leaves the authored aaMode winning.
    if ((v = Get("TOURMALINE_AA")) != nullptr) {
        const std::string aa = Trimmed(v);
        if (StrCaseCmp(aa.c_str(), "off") == 0)
            c.aa = AaPin::Off;
        else if (StrCaseCmp(aa.c_str(), "msaa2x") == 0 || StrCaseCmp(aa.c_str(), "msaa") == 0)
            c.aa = AaPin::Msaa2x;
        else if (StrCaseCmp(aa.c_str(), "msaa2xcustom") == 0)
            c.aa = AaPin::Msaa2xCustom;
        else if (StrCaseCmp(aa.c_str(), "smaa1x") == 0)
            c.aa = AaPin::Smaa1x;
        else if (StrCaseCmp(aa.c_str(), "smaat2x") == 0 || StrCaseCmp(aa.c_str(), "t2x") == 0)
            c.aa = AaPin::SmaaT2x;
        else
            std::fprintf(stderr,
                         "[RunConfig] bad TOURMALINE_AA (want "
                         "off|msaa2x|msaa2xcustom|smaa1x|smaat2x): %s\n",
                         v);
    }
    if ((v = Get("TOURMALINE_A2C")) != nullptr)
        c.a2c = std::atoi(v) != 0;
    if ((v = Get("TOURMALINE_TEXTURE_FILTER")) != nullptr)
        c.textureFilter = v;
    if ((v = Get("TOURMALINE_TEXSTREAM_MIP_BIAS")) != nullptr) {
        c.texstreamMipBias = ToFloat(v, 0.0f);
        if (c.texstreamMipBias < -8.0f || c.texstreamMipBias > 8.0f) {
            std::fprintf(stderr,
                         "[RunConfig] bad TOURMALINE_TEXSTREAM_"
                         "MIP_BIAS (want -8..8 mips): %s\n",
                         v);
            c.texstreamMipBias = 0.0f;
        }
    }
    c.gpuSceneVisibilityProd = ToInt(Get("TOURMALINE_GPU_SCENE_VISIBILITY_PROD"), 0) == 1;
    c.gpuSceneVisibility =
        c.gpuSceneVisibilityProd || ToInt(Get("TOURMALINE_GPU_SCENE_VISIBILITY"), 0) == 1;
    if ((v = Get("TOURMALINE_CULL_DUMP")) != nullptr) {
        c.cullDump = ToInt(v, -1);
        if (c.cullDump < 2) {
            std::fprintf(stderr,
                         "[RunConfig] bad TOURMALINE_CULL_DUMP "
                         "(want a frame >= 2): %s\n",
                         v);
            c.cullDump = -1;
        }
    }
    if ((v = Get("TOURMALINE_TERRAIN")) != nullptr) {
        c.terrainPinned = true;
        c.terrain = std::atoi(v) != 0;
    }
    c.terrainRelief = std::clamp(ToInt(Get("TOURMALINE_TERRAIN_RELIEF"), 2), 0, 3);
    c.terrainScatterMesh = ToInt(Get("TOURMALINE_TERRAIN_SCATTER_MESH"), 1) != 0;
    c.terrainGrass = ToInt(Get("TOURMALINE_TERRAIN_GRASS"), 1) != 0;
    if ((v = Get("TOURMALINE_TERRAIN_GRASS_ALPHA_SIZE")) != nullptr) {
        const auto raw = Trimmed(v);
        uint32_t side = 0;
        const auto [end, error] = std::from_chars(raw.data(), raw.data() + raw.size(), side);
        if (error == std::errc{} && end == raw.data() + raw.size() && side >= 64 && side <= 1024 &&
            (side & (side - 1)) == 0)
            c.terrainGrassAlphaSize = side;
    }
    if ((v = Get("TOURMALINE_TERRAIN_WATER")) != nullptr) {
        const std::string raw = Trimmed(v);
        float level = 0;
        const auto [end, error] = std::from_chars(raw.data(), raw.data() + raw.size(), level);
        if (error == std::errc{} && end == raw.data() + raw.size() && std::isfinite(level))
            c.terrainWaterLevel = level;
        else if (StrCaseCmp(raw.c_str(), "off") != 0)
            std::fprintf(
                stderr, "[RunConfig] bad TOURMALINE_TERRAIN_WATER (want metres or off): %s\n", v);
    }
    if ((v = Get("TOURMALINE_WATER_MODEL")) != nullptr) {
        const auto mode = Trimmed(v);
        if (StrCaseCmp(mode.c_str(), "ocean") == 0)
            c.water.plane = WaterPlane::Ocean;
        else if (StrCaseCmp(mode.c_str(), "lake") == 0)
            c.water.plane = WaterPlane::Lake;
        else if (StrCaseCmp(mode.c_str(), "auto") != 0)
            std::fprintf(
                stderr, "[RunConfig] bad TOURMALINE_WATER_MODEL (auto|ocean|lake): %s\n", v);
    }
    // A single ribbon for preview. Games may supply multiple rivers through Water().
    if ((v = Get("TOURMALINE_RIVER")) != nullptr) {
        std::vector<RiverPoint> points;
        const char* end = v + std::strlen(v);
        const char* pos = v;
        auto number = [&](float& value, char delimiter) {
            auto result = std::from_chars(pos, end, value);
            pos = result.ptr;
            if (result.ec != std::errc{})
                return false;
            if (pos == end)
                return delimiter == ';';
            return *pos++ == delimiter && pos != end;
        };
        bool ok = true;
        while (pos < end && ok) {
            auto& p = points.emplace_back();
            ok = number(p.x, ',') && number(p.y, ',') && number(p.z, ',') && number(p.width, ';');
        }
        if (!ok || !c.water.AddRiver(points))
            std::fprintf(stderr,
                         "[RunConfig] invalid river, expected x,y,z,width;x,y,z,width...\n");
    }
    // Tiled-terrain heightfield shadows (terrain_hfield/blocks + shadow).
    // hfshadow: 0|off|1|near|2|full (unset = full). Invalid warns, stays unset.
    c.canopyFog = ToInt(Get("TOURMALINE_CANOPY_FOG"), 1) != 0;
    if ((v = Get("TOURMALINE_TERRAIN_HFSHADOW")) != nullptr) {
        const std::string hs = Trimmed(v);
        if (hs == "0" || StrCaseCmp(hs.c_str(), "off") == 0)
            c.terrainHfShadow = 0;
        else if (hs == "1" || StrCaseCmp(hs.c_str(), "near") == 0)
            c.terrainHfShadow = 1;
        else if (hs == "2" || StrCaseCmp(hs.c_str(), "full") == 0)
            c.terrainHfShadow = 2;
        else
            std::fprintf(stderr,
                         "[RunConfig] bad TOURMALINE_TERRAIN_HFSHADOW "
                         "(want 0|off|1|near|2|full): %s\n",
                         v);
    }
    if ((v = Get("TOURMALINE_TERRAIN_HFSHADOW_STEPS")) != nullptr) {
        const int steps = std::atoi(v);
        if (steps >= 4 && steps <= 64)
            c.terrainHfShadowSteps = steps;
        else
            std::fprintf(stderr,
                         "[RunConfig] TOURMALINE_TERRAIN_HFSHADOW_STEPS "
                         "out of range (4..64): %s\n",
                         v);
    }

    // Postfx authored pins (validated once here with the raw value shown;
    // invalid warns and leaves the authored scene winning).
    if ((v = Get("TOURMALINE_SSR")) != nullptr) {
        bool on = true;
        if (IsOnOff(Trimmed(v), on))
            c.ssr = on ? OnOffPin::On : OnOffPin::Off;
        else
            std::fprintf(stderr, "[RunConfig] bad TOURMALINE_SSR (want 1|on|0|off): %s\n", v);
    }
    if ((v = Get("TOURMALINE_SSGI")) != nullptr) {
        bool on = true;
        if (IsOnOff(Trimmed(v), on))
            c.ssgi = on ? OnOffPin::On : OnOffPin::Off;
        else
            std::fprintf(stderr, "[RunConfig] bad TOURMALINE_SSGI (want 1|on|0|off): %s\n", v);
    }
    if ((v = Get("TOURMALINE_DDGI_SKY_FALLBACK")) != nullptr) {
        bool on = true;
        if (IsOnOff(Trimmed(v), on))
            c.ddgiSkyFallback = on;
        else
            std::fprintf(
                stderr, "[RunConfig] bad TOURMALINE_DDGI_SKY_FALLBACK (want 1|on|0|off): %s\n", v);
    }
    if ((v = Get("TOURMALINE_DDGI_SHADOW_LIFT")) != nullptr) {
        const auto text = Trimmed(v);
        float lift = 0;
        const auto end = text.data() + text.size();
        const auto result = std::from_chars(text.data(), end, lift);
        if (result.ec == std::errc{} && result.ptr == end && std::isfinite(lift) && lift >= 0.f &&
            lift <= 1.f)
            c.ddgiShadowLift = lift;
        else
            std::fprintf(
                stderr, "[RunConfig] bad TOURMALINE_DDGI_SHADOW_LIFT (want 0..1): %s\n", v);
    }
    if ((v = Get("TOURMALINE_DDGI_BOUNCES")) != nullptr) {
        const auto count = Trimmed(v);
        if (count.size() == 1 && count[0] >= '0' && count[0] <= '6')
            c.ddgiBounces = uint32_t(count[0] - '0');
        else
            std::fprintf(stderr, "[RunConfig] bad TOURMALINE_DDGI_BOUNCES (want 0..6): %s\n", v);
    }
    if ((v = Get("TOURMALINE_DDGI_PAGE_CASCADES")) != nullptr) {
        const auto count = Trimmed(v);
        if (count == "1" || count == "2")
            c.ddgiPageCascades = uint32_t(count[0] - '0');
        else
            std::fprintf(stderr, "[RunConfig] bad TOURMALINE_DDGI_PAGE_CASCADES (want 1 or 2)\n");
    }
    if ((v = Get("TOURMALINE_DDGI_BAKE_SOLAR")) != nullptr)
        c.ddgiSolarBakeDir = Trimmed(v);
    if ((v = Get("TOURMALINE_DDGI_BAKE_PLAN")) != nullptr)
        c.ddgiBakePlan = Trimmed(v);
    if ((v = Get("TOURMALINE_DDGI_FINE_ONLY")) != nullptr && !IsOnOff(Trimmed(v), c.ddgiFineOnly))
        std::fprintf(stderr, "[RunConfig] bad TOURMALINE_DDGI_FINE_ONLY (want on or off)\n");
    if ((v = Get("TOURMALINE_MAP_STREAMING_RADIUS")) != nullptr) {
        const auto text = Trimmed(v);
        float radius = 0;
        const auto end = text.data() + text.size();
        const auto result = std::from_chars(text.data(), end, radius);
        if (result.ec == std::errc{} && result.ptr == end && std::isfinite(radius) && radius >= 0)
            c.mapStreamingRadius = radius;
        else
            std::fprintf(stderr, "[RunConfig] bad TOURMALINE_MAP_STREAMING_RADIUS (metres >= 0)\n");
    }
    if ((v = Get("TOURMALINE_DDGI_STREAM_RADIUS")) != nullptr) {
        const auto text = Trimmed(v);
        float radius = 0;
        const auto end = text.data() + text.size();
        const auto result = std::from_chars(text.data(), end, radius);
        if (result.ec == std::errc{} && result.ptr == end && radius >= 0 && radius <= 2048)
            c.ddgiStreamRadius = radius;
        else
            std::fprintf(stderr, "[RunConfig] bad TOURMALINE_DDGI_STREAM_RADIUS (0..2048 m)\n");
    }
    if ((v = Get("TOURMALINE_DDGI")) != nullptr) {
        bool on = true;
        const auto value = Trimmed(v);
        if (StrCaseCmp(value.c_str(), "baked") == 0)
            c.ddgiBakedOnly = true;
        else if (IsOnOff(value, on))
            c.ddgi = on ? OnOffPin::On : OnOffPin::Off;
        else
            std::fprintf(
                stderr, "[RunConfig] bad TOURMALINE_DDGI (want 1|on|0|off|baked): %s\n", v);
    }
    if ((v = Get("TOURMALINE_BLOOM_THRESHOLD")) != nullptr) {
        const float bt = static_cast<float>(std::strtod(v, nullptr));
        if (bt >= 0.0f && bt <= 16000.0f)
            c.bloomThreshold = bt;
        else
            std::fprintf(stderr,
                         "[RunConfig] TOURMALINE_BLOOM_THRESHOLD out of range "
                         "(0..16000): %s\n",
                         v);
    }
    if ((v = Get("TOURMALINE_BLOOM_INTENSITY")) != nullptr) {
        const float bi = static_cast<float>(std::strtod(v, nullptr));
        if (bi >= 0.0f && bi <= 4.0f)
            c.bloomIntensity = bi;
        else
            std::fprintf(stderr,
                         "[RunConfig] TOURMALINE_BLOOM_INTENSITY out of range "
                         "(0..4): %s\n",
                         v);
    }
    if ((v = Get("TOURMALINE_BLOOM_FFT")) != nullptr) {
        bool on = true;
        if (IsOnOff(Trimmed(v), on))
            c.bloomFft = on ? OnOffPin::On : OnOffPin::Off;
        else
            std::fprintf(stderr, "[RunConfig] bad TOURMALINE_BLOOM_FFT (want 1|on|0|off): %s\n", v);
    }
    if ((v = Get("TOURMALINE_AO")) != nullptr) {
        const std::string ao = Trimmed(v);
        if (ao == "0" || StrCaseCmp(ao.c_str(), "off") == 0 || StrCaseCmp(ao.c_str(), "none") == 0)
            c.ao = AoPin::None;
        else if (StrCaseCmp(ao.c_str(), "ssao") == 0)
            c.ao = AoPin::Ssao;
        else if (StrCaseCmp(ao.c_str(), "sao") == 0)
            c.ao = AoPin::Sao;
        else if (StrCaseCmp(ao.c_str(), "cortao") == 0)
            c.ao = AoPin::Cortao;
        else
            std::fprintf(
                stderr, "[RunConfig] bad TOURMALINE_AO (want off|ssao|sao|cortao): %s\n", v);
    }
    if ((v = Get("TOURMALINE_DOF")) != nullptr)
        c.dof = std::atoi(v) != 0;
    const auto opticalPin = [&](const char* name, std::optional<float>& dst, float lo, float hi) {
        if (const char* value = Get(name)) {
            const float n = ToFloat(value, -1.f);
            if (n >= lo && n <= hi)
                dst = n;
            else
                std::fprintf(stderr, "[RunConfig] bad %s: %s\n", name, value);
        }
    };
    opticalPin("TOURMALINE_DOF_FOCUS", c.dofFocus, .1f, 1.e6f);
    opticalPin("TOURMALINE_DOF_RANGE", c.dofRange, 0.f, 1.e6f);
    opticalPin("TOURMALINE_DOF_RADIUS", c.dofRadius, 0.f, 64.f);
    opticalPin("TOURMALINE_LENS_FLARE", c.lensFlare, 0.f, 4.f);
    if ((v = Get("TOURMALINE_AUTO_EXPOSURE")) != nullptr)
        c.autoExposure = std::atoi(v) != 0;
    if ((v = Get("TOURMALINE_CUBEMAP")) != nullptr)
        c.cubemap = std::atoi(v) != 0;
    if ((v = Get("TOURMALINE_SH9")) != nullptr)
        c.diffuseProbes = std::atoi(v) != 0;
    if ((v = Get("TOURMALINE_DLSS")) != nullptr)
        c.dlss = Trimmed(v);
    if ((v = Get("TOURMALINE_RENDER_SCALE")) != nullptr)
        c.renderScale = ToFloat(v, 0.0f);
    if ((v = Get("TOURMALINE_SPD")) != nullptr) {
        c.spdSet = true;
        c.spd = std::atoi(v) != 0;
    }

    // Volumetric authored pins (validated once; "scene fog settings lose").
    if ((v = Get("TOURMALINE_VOLUMETRIC")) != nullptr) {
        bool on = true;
        if (IsOnOff(Trimmed(v), on))
            c.volumetric = on ? OnOffPin::On : OnOffPin::Off;
        else
            std::fprintf(
                stderr, "[RunConfig] bad TOURMALINE_VOLUMETRIC (want 1|on|0|off): %s\n", v);
    }
    if ((v = Get("TOURMALINE_VOLUMETRIC_STEPS")) != nullptr) {
        const int vs = std::atoi(v);
        if (vs >= 4 && vs <= 128)
            c.volumetricSteps = vs;
        else
            std::fprintf(stderr,
                         "[RunConfig] TOURMALINE_VOLUMETRIC_STEPS out of range "
                         "(4..128): %s\n",
                         v);
    }
    if ((v = Get("TOURMALINE_VOLUMETRIC_DENSITY")) != nullptr) {
        const float vd = static_cast<float>(std::strtod(v, nullptr));
        if (vd >= 0.0f && vd <= 2.0f)
            c.volumetricDensity = vd;
        else
            std::fprintf(stderr,
                         "[RunConfig] TOURMALINE_VOLUMETRIC_DENSITY out of range "
                         "(0..2): %s\n",
                         v);
    }
    // The perf-plan cadence knobs (the split integrate shader's sampling
    // intervals - see the header's pair).
    if ((v = Get("TOURMALINE_VOLUMETRIC_GI_REFRESH")) != nullptr) {
        const float gr = static_cast<float>(std::strtod(v, nullptr));
        if (gr >= 0.1f && gr <= 4.0f)
            c.volumetricGiRefresh = gr;
        else
            std::fprintf(stderr,
                         "[RunConfig] TOURMALINE_VOLUMETRIC_GI_REFRESH out of "
                         "range (0.1..4): %s\n",
                         v);
    }
    if ((v = Get("TOURMALINE_VOLUMETRIC_FIELD_CADENCE")) != nullptr) {
        const float fc = static_cast<float>(std::strtod(v, nullptr));
        if (fc >= 0.25f && fc <= 4.0f)
            c.volumetricFieldCadence = fc;
        else
            std::fprintf(stderr,
                         "[RunConfig] TOURMALINE_VOLUMETRIC_FIELD_CADENCE out of "
                         "range (0.25..4): %s\n",
                         v);
    }
    // Scattering-intensity pin (0..4, the panel slider's range): the
    // DENSITY pin's sibling — heavy densities with a scene-authored
    // intensity 0 render NOTHING (the pass build gates on intensity >
    // 0), so the pixel-diff isolation the density pin documents needs
    // this to actually march on a fogless scene.
    if ((v = Get("TOURMALINE_VOLUMETRIC_INTENSITY")) != nullptr) {
        const float vi = static_cast<float>(std::strtod(v, nullptr));
        if (vi >= 0.0f && vi <= 4.0f)
            c.volumetricIntensity = vi;
        else
            std::fprintf(stderr,
                         "[RunConfig] TOURMALINE_VOLUMETRIC_INTENSITY out of range "
                         "(0..4): %s\n",
                         v);
    }
    // The sun/GI scatter-scale pins (0..4, the fog panel's own sliders):
    // with SUN=0 + GI>0 the march output is PURE probe-ambient scatter —
    // the isolation the fog-GI source A/B (TOURMALINE_FOG_GI_SOURCE)
    // needs to be pixel-visible (the analytic sun in-scatter otherwise
    // dominates the GI base by ~10x on a sunlit scene).
    if ((v = Get("TOURMALINE_VOLUMETRIC_SUN")) != nullptr) {
        const float vs = static_cast<float>(std::strtod(v, nullptr));
        if (vs >= 0.0f && vs <= 4.0f)
            c.volumetricSun = vs;
        else
            std::fprintf(stderr,
                         "[RunConfig] TOURMALINE_VOLUMETRIC_SUN out of range "
                         "(0..4): %s\n",
                         v);
    }
    if ((v = Get("TOURMALINE_VOLUMETRIC_GI")) != nullptr) {
        const float vg = static_cast<float>(std::strtod(v, nullptr));
        if (vg >= 0.0f && vg <= 4.0f)
            c.volumetricGi = vg;
        else
            std::fprintf(stderr,
                         "[RunConfig] TOURMALINE_VOLUMETRIC_GI out of range "
                         "(0..4): %s\n",
                         v);
    }
    if ((v = Get("TOURMALINE_VOLUMETRIC_GI_VOLUMES")) != nullptr) {
        bool on = true;
        if (IsOnOff(Trimmed(v), on))
            c.volumetricGiVolumes = on ? OnOffPin::On : OnOffPin::Off;
        else
            std::fprintf(stderr,
                         "[RunConfig] bad TOURMALINE_VOLUMETRIC_GI_VOLUMES "
                         "(want 1|on|0|off): %s\n",
                         v);
    }
    // The fog sun-occlusion A/B pair: the SCREEN-SPACE god rays
    // (depth-only - runs in PCF and EVSM modes alike, the fallback
    // under EVSM) and the march's per-segment CSM tap. Independent
    // toggles so CSM-only / screen-space-only / combined are all
    // capturable headlessly.
    if ((v = Get("TOURMALINE_GODRAYS")) != nullptr) {
        bool on = true;
        if (IsOnOff(Trimmed(v), on))
            c.godrays = on ? OnOffPin::On : OnOffPin::Off;
        else
            std::fprintf(stderr,
                         "[RunConfig] bad TOURMALINE_GODRAYS "
                         "(want 1|on|0|off): %s\n",
                         v);
    }
    if ((v = Get("TOURMALINE_GODRAYS_INTENSITY")) != nullptr) {
        const float gi = static_cast<float>(std::strtod(v, nullptr));
        if (gi >= 0.0f && gi <= 4.0f)
            c.godraysIntensity = gi;
        else
            std::fprintf(stderr,
                         "[RunConfig] TOURMALINE_GODRAYS_INTENSITY out of range "
                         "(0..4): %s\n",
                         v);
    }
    if ((v = Get("TOURMALINE_FOG_CSM")) != nullptr) {
        const std::string fc = Trimmed(v);
        if (fc == "0" || StrCaseCmp(fc.c_str(), "off") == 0)
            c.fogCsm = 0;
        else if (fc == "1" || StrCaseCmp(fc.c_str(), "on") == 0 ||
                 StrCaseCmp(fc.c_str(), "csm") == 0)
            c.fogCsm = 1;
        else if (fc == "2" || StrCaseCmp(fc.c_str(), "coarse") == 0)
            c.fogCsm = 2;
        else
            std::fprintf(stderr,
                         "[RunConfig] bad TOURMALINE_FOG_CSM "
                         "(want 0|off|1|on|csm|2|coarse): %s\n",
                         v);
    }

    // Shadows / capture (WorldRenderer.cpp:925..1000).
    if ((v = Get("TOURMALINE_DS")) != nullptr)
        c.ds = v;
    c.dsDump = ToInt(Get("TOURMALINE_DS_DUMP"), -1);
    c.dsViz = ToInt(Get("TOURMALINE_DS_VIZ"), -1);
    if ((v = Get("TOURMALINE_EVSM")) != nullptr) {
        c.evsmSet = true;
        c.evsm = std::atoi(v) != 0;
    }
    if ((v = Get("TOURMALINE_EVSM_SOFT")) != nullptr)
        c.evsmSoft = ToFloat(v, -1.0f);
    if ((v = Get("TOURMALINE_SDSM")) != nullptr)
        c.sdsm = std::atoi(v) != 0;
    if ((v = Get("TOURMALINE_SHADOW_MAPS")) != nullptr) {
        if (std::strcmp(v, "camera") == 0)
            c.shadowMaps = shadow_pages::Mode::Camera;
        else if (std::strcmp(v, "feedback") == 0)
            c.shadowMaps = shadow_pages::Mode::Feedback;
        else if (std::strcmp(v, "cascades") != 0)
            std::fprintf(stderr, "[RunConfig] bad TOURMALINE_SHADOW_MAPS: %s\n", v);
    }
    if ((v = Get("TOURMALINE_SHADOW_PAGE_METRES")) != nullptr) {
        const float width = ToFloat(v, 0.f);
        if (width >= 8.f && width <= 256.f)
            c.shadowPageMetres = width;
        else
            std::fprintf(stderr, "[RunConfig] bad TOURMALINE_SHADOW_PAGE_METRES: %s\n", v);
    }
    c.cinematicShadows = ToInt(Get("TOURMALINE_CINEMATIC_SHADOWS"), 0) == 1;
    c.evsmDump = ToInt(Get("TOURMALINE_EVSM_DUMP"), -1);
    c.capture = ToInt(Get("TOURMALINE_CAPTURE"), -1);
    if ((v = Get("TOURMALINE_DECALS")) != nullptr) {
        // Renderer visibility (:962): 1|on|0|off. App creation (:217 in
        // PakApp.cpp) uses "0"|"off" kill — both spellings converge here;
        // creation sites treat off/false as kill (see Log/WarnUnknown).
        c.decalsSet = true;
        c.decals = !(std::strcmp(v, "0") == 0 || std::strcmp(v, "off") == 0
#if defined(_WIN32)
                     || _stricmp(v, "off") == 0
#endif
        );
    }
    c.decalAutosplat = ToInt(Get("TOURMALINE_DECAL_AUTOSPLAT"), -1);

    // GI / ambient (WorldRenderer.cpp:1004..1083, :3170). TRIMMED here so
    // the pin re-application path (ApplyHeadlessPostfxOverrides, which
    // reads c.ambient/c.gi verbatim) never sees the whitespace the startup
    // getenv site trims — a trailing-space "baked " must parse IDENTICALLY
    // on both paths.
    if ((v = Get("TOURMALINE_AMBIENT")) != nullptr)
        c.ambient = Trimmed(v);
    if ((v = Get("TOURMALINE_GI")) != nullptr)
        c.gi = Trimmed(v);
    // GI intensity (WorldRenderer.cpp:1092, the atof+clamp getenv twin —
    // non-numeric parses as 0 like atof, then the clamp bounds it).
    if ((v = Get("TOURMALINE_GI_INTENSITY")) != nullptr) {
        c.giIntensity = std::clamp(ToFloat(v, 0.0f), 0.0f, 2.0f);
    }
    // Lightmap branch + probe pre-mix on/off pins (the getenv spellings
    // "1|on|0|off"; invalid warns and stays unset so the authored block wins).
    if ((v = Get("TOURMALINE_LIGHTMAP")) != nullptr) {
        bool on = false;
        if (IsOnOff(Trimmed(v), on))
            c.lightmap = on ? OnOffPin::On : OnOffPin::Off;
        else
            std::fprintf(stderr, "[RunConfig] bad TOURMALINE_LIGHTMAP (want 1|on|0|off): %s\n", v);
    }
    if ((v = Get("TOURMALINE_PROBE_PREMIX")) != nullptr) {
        bool on = false;
        if (IsOnOff(Trimmed(v), on))
            c.probePremix = on ? OnOffPin::On : OnOffPin::Off;
        else
            std::fprintf(
                stderr, "[RunConfig] bad TOURMALINE_PROBE_PREMIX (want 1|on|0|off): %s\n", v);
    }
    // Sun contact shadows (contact_shadow.h - the pre-Main depth
    // raymarch toward the sun, min'd with the CSM/EVSM factor in the
    // lit body). The on/off + steps + full/half-resolution pins: the
    // headless A/B family for the tuning table (distance/thickness/bias
    // stay panel sliders).
    if ((v = Get("TOURMALINE_CONTACT_SHADOWS")) != nullptr) {
        bool on = false;
        if (IsOnOff(Trimmed(v), on))
            c.contactShadows = on ? OnOffPin::On : OnOffPin::Off;
        else
            std::fprintf(
                stderr, "[RunConfig] bad TOURMALINE_CONTACT_SHADOWS (want 1|on|0|off): %s\n", v);
    }
    if ((v = Get("TOURMALINE_LOCAL_CONTACT_SHADOWS")) != nullptr) {
        bool on = false;
        if (IsOnOff(Trimmed(v), on))
            c.localContactShadows = on ? OnOffPin::On : OnOffPin::Off;
        else
            std::fprintf(stderr,
                         "[RunConfig] bad TOURMALINE_LOCAL_CONTACT_SHADOWS (want 1|on|0|off): %s\n",
                         v);
    }
    // Geometry LOD streaming: parsed for the log line only - the
    // SERIALIZER reads the env directly (the defer decision happens at
    // cluster parse, before any renderer state exists; the
    // GeometryStreamingEnabled() static - the DebugImageDumpArmed
    // pattern).
    if ((v = Get("TOURMALINE_GEOMETRY_STREAMING")) != nullptr) {
        bool on = false;
        if (IsOnOff(Trimmed(v), on))
            c.geometryStreaming = on ? OnOffPin::On : OnOffPin::Off;
        else
            std::fprintf(
                stderr, "[RunConfig] bad TOURMALINE_GEOMETRY_STREAMING (want 1|on|0|off): %s\n", v);
    }
    // Preserve the presence-based coarse-only switch, including "0".
    c.coarseOnly = std::getenv("TOURMALINE_COARSE_ONLY") != nullptr;
    const auto geometryPin =
        [](const char* text, uint32_t low, uint32_t high) -> std::optional<uint32_t> {
        const std::string_view raw(text);
        uint32_t value{};
        const auto end = raw.data() + raw.size();
        const auto parsed = std::from_chars(raw.data(), end, value);
        if (parsed.ec != std::errc{} || parsed.ptr != end || value < low || value > high)
            return std::nullopt;
        return value;
    };
    if ((v = Get("TOURMALINE_GEOMETRY_BUDGET_MB")) != nullptr) {
        c.geometryBudgetMb = geometryPin(v, 1, 4096);
        if (!c.geometryBudgetMb)
            std::fprintf(stderr,
                         "[RunConfig] TOURMALINE_GEOMETRY_BUDGET_MB out of range (1..4096): %s\n",
                         v);
    }
    if ((v = Get("TOURMALINE_GEOMETRY_EVICT_IDLE")) != nullptr) {
        c.geometryEvictIdle = geometryPin(v, 0, 100000);
        if (!c.geometryEvictIdle)
            std::fprintf(
                stderr,
                "[RunConfig] TOURMALINE_GEOMETRY_EVICT_IDLE out of range (0..100000): %s\n",
                v);
    }
    if ((v = Get("TOURMALINE_CONTACT_SHADOWS_STEPS")) != nullptr) {
        const int css = std::atoi(v);
        if (css >= 4 && css <= 32)
            c.contactShadowSteps = css;
        else
            std::fprintf(stderr,
                         "[RunConfig] TOURMALINE_CONTACT_SHADOWS_STEPS out of range (4..32): %s\n",
                         v);
    }
    if ((v = Get("TOURMALINE_CONTACT_SHADOWS_DIST")) != nullptr) {
        const float csd = std::atof(v);
        if (csd >= 0.05f && csd <= 2.0f)
            c.contactShadowDist = csd;
        else
            std::fprintf(stderr,
                         "[RunConfig] TOURMALINE_CONTACT_SHADOWS_DIST out of range (0.05..2): %s\n",
                         v);
    }
    if ((v = Get("TOURMALINE_CONTACT_SHADOWS_THICKNESS")) != nullptr) {
        const float cst = std::atof(v);
        if (cst >= 0.005f && cst <= 0.2f)
            c.contactShadowThickness = cst;
        else
            std::fprintf(
                stderr,
                "[RunConfig] TOURMALINE_CONTACT_SHADOWS_THICKNESS out of range (0.005..0.2): %s\n",
                v);
    }
    if ((v = Get("TOURMALINE_CONTACT_SHADOWS_RES")) != nullptr) {
        const int csr = std::atoi(v);
        if (csr == 1 || csr == 2)
            c.contactShadowRes = csr;
        else
            std::fprintf(
                stderr,
                "[RunConfig] bad TOURMALINE_CONTACT_SHADOWS_RES (want 1 full | 2 half): %s\n",
                v);
    }
    // JHFAA-style shading-normal validity correction (shading_normal_fix.hlsli;
    // docs/jhfaa_normal_fix.md). Default OFF while under evaluation — the pin
    // exists so headless captures A/B the baseline against the corrected image.
    if ((v = Get("TOURMALINE_NORMAL_FIX")) != nullptr) {
        bool on = false;
        if (IsOnOff(Trimmed(v), on))
            c.normalFix = on ? OnOffPin::On : OnOffPin::Off;
        else
            std::fprintf(
                stderr, "[RunConfig] bad TOURMALINE_NORMAL_FIX (want 1|on|0|off): %s\n", v);
    }
    // The violation overlay (red = back-facing shading normal, orange =
    // reflection below the geometric horizon): independent of the correction
    // pin so the baseline extent and the corrected residue can be compared.
    if ((v = Get("TOURMALINE_NORMAL_FIX_DEBUG")) != nullptr) {
        bool on = false;
        if (IsOnOff(Trimmed(v), on))
            c.normalFixDebug = on ? OnOffPin::On : OnOffPin::Off;
        else
            std::fprintf(
                stderr, "[RunConfig] bad TOURMALINE_NORMAL_FIX_DEBUG (want 1|on|0|off): %s\n", v);
    }
    c.giDebug = ToInt(Get("TOURMALINE_GI_DEBUG"), -1);
    c.giDebugLevel = ToInt(Get("TOURMALINE_GI_DEBUG_LEVEL"), -1);
    if ((v = Get("TOURMALINE_GI_POINTS")) != nullptr)
        c.giPoints = std::atoi(v) != 0;
    if ((v = Get("TOURMALINE_GI_OCCLUDE")) != nullptr)
        c.giOcclude = std::atoi(v) != 0;
    if ((v = Get("TOURMALINE_GI_VOLUMES")) != nullptr)
        c.giVolumesKilled = std::atoi(v) == 0;
    c.cubemapDebug = ToInt(Get("TOURMALINE_CUBEMAP_DEBUG"), -1);
    if ((v = Get("TOURMALINE_IBL")) != nullptr)
        c.iblKilled = std::atoi(v) == 0;

    // Geometry / culling (WorldRenderer.cpp:800..848, :909; gfx_types.cpp).
    const auto nonnegative = [](const char* key) {
        const char* text = Get(key);
        if (!text)
            return 0.0f;
        const auto raw = Trimmed(text);
        float value = 0.0f;
        const auto [end, error] = std::from_chars(raw.data(), raw.data() + raw.size(), value);
        if (error == std::errc{} && end == raw.data() + raw.size() && std::isfinite(value) &&
            value >= 0.0f)
            return value;
        std::fprintf(stderr, "[RunConfig] bad %s: %s\n", key, text);
        return 0.0f;
    };
    c.rayHulls = ToInt(Get("TOURMALINE_RAY_HULLS"), 0) == 1;
    if (const float v = nonnegative("TOURMALINE_RAY_SUN_DISTANCE"); v > 0.f)
        c.raySunDistance = std::clamp(v, 1.f, 2000.f);
    c.shadowMinCasterTexels = nonnegative("TOURMALINE_SHADOW_MIN_CASTER_TEXELS");
    c.gpuSceneMinPixels = nonnegative("TOURMALINE_GPU_SCENE_MIN_PIXELS");
    if ((v = Get("TOURMALINE_SHADOW_RECEIVER_CULL")) != nullptr) {
        bool on = false;
        if (IsOnOff(Trimmed(v), on))
            c.shadowReceiverCull = on;
        else
            std::fprintf(stderr, "[RunConfig] bad TOURMALINE_SHADOW_RECEIVER_CULL: %s\n", v);
    }
    c.shadowFarLodScale = std::max(1.0f, nonnegative("TOURMALINE_SHADOW_FAR_LOD_SCALE"));
    if ((v = Get("TOURMALINE_SHADOW_CPU_CASCADE_LEAVES")) != nullptr) {
        bool on = false;
        if (IsOnOff(Trimmed(v), on))
            c.shadowCpuCascadeLeaves = on ? OnOffPin::On : OnOffPin::Off;
        else
            std::fprintf(stderr, "[RunConfig] bad TOURMALINE_SHADOW_CPU_CASCADE_LEAVES: %s\n", v);
    }
    if ((v = Get("TOURMALINE_HIZ")) != nullptr)
        c.hizKilled = std::atoi(v) == 0;
    if ((v = Get("TOURMALINE_SCENE_VISIBILITY")) != nullptr) {
        const auto mode = Trimmed(v);
        if (mode == "frustum")
            c.visibility.scene = SceneVisibility::Frustum;
        else if (mode == "terrain")
            c.visibility.scene = SceneVisibility::Terrain;
        else if (mode != "temporal")
            std::fprintf(stderr, "[RunConfig] bad TOURMALINE_SCENE_VISIBILITY: %s\n", v);
    }
    const auto visibilityFlag = [](const char* key, bool fallback) {
        const auto* value = Get(key);
        bool enabled = false;
        if (value && IsOnOff(Trimmed(value), enabled))
            return enabled;
        if (value)
            std::fprintf(stderr, "[RunConfig] bad %s: %s\n", key, value);
        return fallback;
    };
    c.visibility.taskTemporal = visibilityFlag("TOURMALINE_GPU_SCENE_TASK_TEMPORAL", true);
    c.visibility.indexedTemporal = visibilityFlag("TOURMALINE_GPU_SCENE_TEMPORAL", true);
    c.visibility.terrain = visibilityFlag("TOURMALINE_TERRAIN_HIZ", true);
    c.visibility.placement = visibilityFlag("TOURMALINE_PLACEMENT_HIZ", true);
    c.visibility.mirror = visibilityFlag("TOURMALINE_MIRROR_HIZ", true);
    if (visibilityFlag("TOURMALINE_TASK_NO_HIZ", false)) {
        c.visibility.taskTemporal = false;
        if (c.visibility.scene == SceneVisibility::Terrain)
            c.visibility.scene = SceneVisibility::Frustum;
    }
    if ((v = Get("TOURMALINE_DETAIL_RADIUS")) != nullptr) {
        const auto raw = Trimmed(v);
        float metres = 0;
        const auto [end, error] = std::from_chars(raw.data(), raw.data() + raw.size(), metres);
        if (error == std::errc{} && end == raw.data() + raw.size() && std::isfinite(metres) &&
            metres >= 0.0f)
            c.detailRadius = metres;
        else
            std::fprintf(stderr, "[RunConfig] bad TOURMALINE_DETAIL_RADIUS (metres): %s\n", v);
    }
    auto boundedFloat = [&](const char* name, float low, float high) -> std::optional<float> {
        if (const char* value = Get(name)) {
            const auto raw = Trimmed(value);
            float n = 0;
            const auto [end, error] = std::from_chars(raw.data(), raw.data() + raw.size(), n);
            if (error == std::errc{} && end == raw.data() + raw.size() && std::isfinite(n) &&
                n >= low && n <= high)
                return n;
            std::fprintf(stderr, "[RunConfig] bad %s: %s\n", name, value);
        }
        return {};
    };
    for (size_t i = 0; i < std::size(AtmosphereParameters); ++i) {
        const auto& p = AtmosphereParameters[i];
        c.atmosphere.values[i] = boundedFloat(p.pin, p.low, p.high);
    }
    if (const char* value = Get("TOURMALINE_WEATHER")) {
        const auto& names = worldchannels::WeatherNames;
        auto found = std::find(names.begin(), names.end(), Trimmed(value));
        if (found != names.end())
            c.weatherProfile = worldchannels::WeatherState(found - names.begin());
        else
            std::fprintf(stderr, "[RunConfig] bad TOURMALINE_WEATHER: %s\n", value);
    }
    c.timeOfDay = boundedFloat("TOURMALINE_TIME_OF_DAY", 0, 24);
    if (c.timeOfDay == 24.f)
        c.timeOfDay = 0;
    c.daySeconds = boundedFloat("TOURMALINE_DAY_SECONDS", 1, 86400);
    if ((v = Get("TOURMALINE_DAY_PROBES")))
        c.dayProbes = Trimmed(v);
    if ((v = Get("TOURMALINE_NIGHT_PROBES")))
        c.nightProbes = Trimmed(v);
    if (c.dayProbes.empty() != c.nightProbes.empty()) {
        std::fprintf(stderr, "[RunConfig] both day and night GI probe paths are required\n");
        c.dayProbes.clear();
        c.nightProbes.clear();
    }
    if (Get("TOURMALINE_CANOPY_MIN_PIXELS"))
        c.canopyMinPixels = nonnegative("TOURMALINE_CANOPY_MIN_PIXELS");
    if (const char* full = Get("TOURMALINE_CANOPY_FULL"))
        c.canopyFull = EnvBoolAtoi(full);
    if (const char* shadows = Get("TOURMALINE_RAYTRACED_SHADOWS"))
        c.rayTracedSunShadows = EnvBoolAtoi(shadows);
    c.canopyCpuCull = ToInt(Get("TOURMALINE_CANOPY_CPU_CULL"), 1) != 0;
    c.canopyBatch = ToInt(Get("TOURMALINE_CANOPY_BATCH"), 1) != 0;
    if (const auto* depth = Get("TOURMALINE_CANOPY_DEPTH_PREPASS"))
        c.canopyDepthPrepass = EnvBoolAtoi(depth);
    c.placementOpaqueMesh = EnvBoolAtoi(Get("TOURMALINE_PLACEMENT_OPAQUE_MESH"));
    c.placementCardMesh = EnvBoolAtoi(Get("TOURMALINE_PLACEMENT_CARD_MESH"));
    c.placementMesh = ToInt(Get("TOURMALINE_PLACEMENT_MESH"), 1) != 0;
    c.placementDiag = EnvBoolAtoi(Get("TOURMALINE_PLACEMENT_DIAG"));
    if ((v = Get("TOURMALINE_PLACEMENT_FIELDS"))) {
        const auto mode = Trimmed(v);
        for (const auto& entry : fieldModes)
            if (StrCaseCmp(entry.name, mode.c_str()) == 0)
                c.placementFields = entry.mode;
        if (!c.placementFields)
            std::fprintf(stderr,
                         "[RunConfig] bad TOURMALINE_PLACEMENT_FIELDS "
                         "(want baseline|schedule|direct|combined): %s\n",
                         v);
    }
    if ((v = Get("TOURMALINE_LOD")) != nullptr)
        c.lodKilled = std::atoi(v) == 0;
    if ((v = Get("TOURMALINE_LODFULL")) != nullptr)
        c.lodFullKilled = std::atoi(v) == 0;
    if ((v = Get("TOURMALINE_SHADERLOD")) != nullptr)
        c.shaderLodKilled = std::atoi(v) == 0;
    if ((v = Get("TOURMALINE_SPLIT")) != nullptr)
        c.splitKilled = std::atoi(v) == 0;
    if ((v = Get("TOURMALINE_BLENDED_GEOMETRY")) != nullptr) {
        bool on = true;
        if (IsOnOff(Trimmed(v), on))
            c.blendedGeometry = on;
        else
            std::fprintf(
                stderr, "[RunConfig] bad TOURMALINE_BLENDED_GEOMETRY (want 1|on|0|off): %s\n", v);
    }
    if ((v = Get("TOURMALINE_WIREFRAME")) != nullptr)
        c.wireframe = std::atoi(v) == 1;
    if ((v = Get("TOURMALINE_CULLFLAGS")) != nullptr) {
        c.cullFlagsSet = true;
        c.cullFlags = std::strtoull(v, nullptr, 0);
    }
    if ((v = Get("TOURMALINE_FREEZE_CULL")) != nullptr)
        c.freezeCull = std::atoi(v) != 0;
    if ((v = Get("TOURMALINE_MESH")) != nullptr) {
        c.meshSet = true;
        c.mesh = std::atoi(v) != 0;
    }
    if ((v = Get("TOURMALINE_STREAMING")) != nullptr)
        c.streamingKilled = std::atoi(v) == 0;
    if ((v = Get("TOURMALINE_GFX_SEED_HISTORY")) != nullptr)
        c.seedHistoryKilled = std::atoi(v) == 0;

    // Capture / audit (WorldRenderer.cpp:853..8817, :11045).
    c.audit = ToInt(Get("TOURMALINE_AUDIT"), -1);
    if ((v = Get("TOURMALINE_DEBUGVIEW")) != nullptr)
        c.debugView = v;
    c.giClayEv = boundedFloat("TOURMALINE_GI_CLAY_EV", -6.f, 12.f);
    if ((v = Get("TOURMALINE_HITCH_LOG")) != nullptr)
        c.hitchLogMs = ToFloat(v, 0.0f);
    c.leanStartup = ToInt(Get("TOURMALINE_LEAN"), 0) == 1;
    if ((v = Get("TOURMALINE_BENCH_OUTPUT")) != nullptr) {
        const char* end = v + std::strlen(v);
        int width = 0, height = 0;
        const auto w = std::from_chars(v, end, width);
        if (w.ec == std::errc{} && w.ptr != end && (*w.ptr == 'x' || *w.ptr == 'X')) {
            const auto h = std::from_chars(w.ptr + 1, end, height);
            if (h.ec == std::errc{} && h.ptr == end && width > 0 && height > 0) {
                c.benchWidth = uint32_t(width);
                c.benchHeight = uint32_t(height);
            }
        }
        if (!c.benchWidth)
            std::fprintf(
                stderr,
                "[RunConfig] TOURMALINE_BENCH_OUTPUT expects WIDTHxHEIGHT, ignoring '%s'\n",
                v);
    }
    if ((v = Get("TOURMALINE_TEXVIEW_REPRO")) != nullptr) {
        uint32_t first = 0;
        const char* end = v + std::strlen(v);
        const auto result = std::from_chars(v, end, first);
        if (result.ec == std::errc{} && result.ptr == end)
            c.textureViewerReplayFrame = first;
        else
            std::fprintf(stderr, "[RunConfig] TOURMALINE_TEXVIEW_REPRO expects a frame number\n");
    }
    c.benchHidden = ToInt(Get("TOURMALINE_BENCH_HIDDEN"), 0) == 1;
    c.statsHud = ToInt(Get("TOURMALINE_STATS_HUD"), 0) == 1;
    c.materialCensus = Present("TOURMALINE_MATERIAL_CENSUS");
    if ((v = Get("TOURMALINE_SSR_STENCILVIEW")) != nullptr)
        c.ssrStencilView = std::atoi(v);
    c.ssrDump = ToInt(Get("TOURMALINE_SSR_DUMP"), -1);

    // Device / backend (impl.cpp:1598..8127).
    if ((v = Get("TOURMALINE_HOST_COPY")) != nullptr)
        c.hostCopyKilled = std::strcmp(v, "0") == 0;
    // Backend device kill (impl.cpp:1610) is exact "0" like the renderer
    // pin above; both converge into mesh=false when either fires. The
    // exact-"0" device gate is stricter than atoi — "off" does NOT kill
    // at the device level (historical). Preserve that here.
    if ((v = Get("TOURMALINE_MESH")) != nullptr) {
        if (std::strcmp(v, "0") == 0) {
            c.meshSet = true;
            c.mesh = false;
            c.meshDeviceKilled = true;
        }
    }
    if ((v = Get("TOURMALINE_AFTERMATH")) != nullptr)
        c.aftermathKilled = std::strcmp(v, "0") == 0;
    if ((v = Get("TOURMALINE_SERIALIZE")) != nullptr)
        c.serialize = v;
    if ((v = Get("TOURMALINE_BARRIER_TRACE")) != nullptr)
        c.barrierTrace = v;
    if ((v = Get("TOURMALINE_ASYNC_COMPUTE")) != nullptr)
        c.asyncComputeKilled = std::strcmp(v, "0") == 0 || std::strcmp(v, "off") == 0;
    if ((v = Get("TOURMALINE_PIPELINE_CACHE_DIR")) != nullptr)
        c.pipelineCacheDir = v;
    if ((v = Get("TOURMALINE_NO_VALIDATION")) != nullptr)
        c.noValidation = std::atoi(v) != 0;
    if ((v = Get("TOURMALINE_TRACE_WAITS")) != nullptr)
        c.traceWaits = std::atoi(v) != 0;

    // Trace (resource_manager.cpp:21, texture_streamer.cpp:343,
    // WorldRenderer.cpp:7339, impl.cpp presence sites).
    c.texstreamTrace = Present("TOURMALINE_TEXSTREAM_TRACE");

    // Editor (editor_app.cpp, editor_project.cpp, main.cpp default-write).
    if ((v = Get("TOURMALINE_EDITOR_VP_QUAD")) != nullptr)
        c.editorVpQuad = std::atoi(v) != 0;
    if ((v = Get("TOURMALINE_EDITOR_MESHLETS")) != nullptr)
        c.editorMeshlets = std::atoi(v) != 0;
    if ((v = Get("TOURMALINE_EDITOR_LODS")) != nullptr)
        c.editorLods = std::atoi(v) != 0;
    if ((v = Get("TOURMALINE_EDITOR_SHADERLODS")) != nullptr)
        c.editorShaderLods = std::atoi(v) != 0;
    if ((v = Get("TOURMALINE_EDITOR_OPEN_AT")) != nullptr)
        c.editorOpenAt = v;
    if ((v = Get("TOURMALINE_EDITOR_OPEN_AT2")) != nullptr)
        c.editorOpenAt2 = v;

    return c;
}

void RunConfig::Log() const {
    // One line: only non-defaults, so clean runs log clean.
    std::fprintf(stderr, "[RunConfig]");
    if (cinematicShadows)
        std::fprintf(stderr, " CINEMATIC_SHADOWS=1");
    if (shadowMaps != shadow_pages::Mode::Cascades)
        std::fprintf(stderr,
                     " SHADOW_MAPS=%s SHADOW_PAGE_METRES=%.1f",
                     shadowMaps == shadow_pages::Mode::Camera ? "camera" : "feedback",
                     shadowPageMetres);
    auto aaStr = [](AaPin a) {
        switch (a) {
        case AaPin::Off:
            return "off";
        case AaPin::Msaa2x:
            return "msaa2x";
        case AaPin::Msaa2xCustom:
            return "msaa2xcustom";
        case AaPin::Smaa1x:
            return "smaa1x";
        case AaPin::SmaaT2x:
            return "smaat2x";
        }
        return "?";
    };
    auto onOffStr = [](OnOffPin p) { return p == OnOffPin::On ? "on" : "off"; };
    auto aoStr = [](AoPin a) {
        switch (a) {
        case AoPin::None:
            return "off";
        case AoPin::Ssao:
            return "ssao";
        case AoPin::Sao:
            return "sao";
        case AoPin::Cortao:
            return "cortao";
        }
        return "?";
    };
    auto opt = [](const std::optional<std::string>& o, const char* n) {
        if (o)
            std::fprintf(stderr, " %s=%s", n, o->c_str());
    };
    for (size_t i = 0; i < atmosphere.values.size(); ++i)
        if (atmosphere.values[i])
            std::fprintf(stderr, " %s=%g", AtmosphereParameters[i].key, *atmosphere.values[i]);
    if (weatherProfile)
        std::fprintf(stderr, " WEATHER=%s", worldchannels::WeatherNames[size_t(*weatherProfile)]);
    if (timeOfDay || daySeconds)
        std::fprintf(stderr,
                     " TIME_OF_DAY=%g DAY_SECONDS=%g",
                     timeOfDay.value_or(12),
                     daySeconds.value_or(0));
    if (detailRadius)
        std::fprintf(stderr, " DETAIL_RADIUS=%g", *detailRadius);
    if (!canopyCpuCull)
        std::fprintf(stderr, " CANOPY_CPU_CULL=0");
    if (canopyFull.has_value() || !canopyBatch)
        std::fprintf(stderr,
                     " CANOPY_FULL=%u CANOPY_BATCH=%u",
                     unsigned(canopyFull.value_or(true)),
                     unsigned(canopyBatch));
    std::fprintf(
        stderr,
        " SCENE_VISIBILITY=%s temporal(task,indexed)=%d,%d HIZ(terrain,placement,mirror)=%d,%d,%d",
        SceneVisibilityName(visibility.scene),
        visibility.taskTemporal,
        visibility.indexedTemporal,
        visibility.terrain,
        visibility.placement,
        visibility.mirror);
    if (canopyDepthPrepass)
        std::fprintf(stderr, " CANOPY_DEPTH_PREPASS=%u", unsigned(*canopyDepthPrepass));
    if (placementOpaqueMesh)
        std::fprintf(stderr, " PLACEMENT_OPAQUE_MESH=1");
    if (placementCardMesh)
        std::fprintf(stderr, " PLACEMENT_CARD_MESH=1");
    if (!placementMesh)
        std::fprintf(stderr, " PLACEMENT_MESH=0");
    if (placementFields)
        for (const auto& entry : fieldModes)
            if (entry.mode == *placementFields)
                std::fprintf(stderr, " PLACEMENT_FIELDS=%s", entry.name);
    if (!terrainScatterMesh)
        std::fprintf(stderr, " TERRAIN_SCATTER_MESH=0");
    if (terrainEcotopes || !terrainGrass || terrainGrassAlphaSize)
        std::fprintf(stderr,
                     " TERRAIN_GRASS=%d TERRAIN_GRASS_ALPHA_SIZE=%u",
                     int(terrainGrass),
                     terrainGrassAlphaSize);
    if (terrainRelief != 2)
        std::fprintf(stderr, " TERRAIN_RELIEF=%d", terrainRelief);
    if (water.plane != WaterPlane::Auto)
        std::fprintf(
            stderr, " WATER_MODEL=%s", water.plane == WaterPlane::Ocean ? "ocean" : "lake");
    if (!water.Rivers().empty())
        std::fprintf(stderr, " RIVER_SEGMENTS=%zu", water.Rivers().size());
    if (terrainWaterLevel)
        std::fprintf(stderr, " TERRAIN_WATER=%.3f", *terrainWaterLevel);
    if (rngSeed)
        std::fprintf(stderr, " RNG_SEED=%llu", static_cast<unsigned long long>(*rngSeed));
    if (aa)
        std::fprintf(stderr, " AA=%s", aaStr(*aa));
    if (ssr)
        std::fprintf(stderr, " SSR=%s", onOffStr(*ssr));
    if (ddgiSkyFallback)
        std::fprintf(stderr, " DDGI_SKY_FALLBACK=%s", *ddgiSkyFallback ? "on" : "off");
    if (ddgiShadowLift)
        std::fprintf(stderr, " DDGI_SHADOW_LIFT=%g", *ddgiShadowLift);
    if (ddgiBounces != 3)
        std::fprintf(stderr, " DDGI_BOUNCES=%u", ddgiBounces);
    if (ddgiBakedOnly)
        std::fprintf(stderr, " DDGI=baked");
    else if (ddgi)
        std::fprintf(stderr, " DDGI=%s", onOffStr(*ddgi));
    if (ao)
        std::fprintf(stderr, " AO=%s", aoStr(*ao));
    if (volumetric)
        std::fprintf(stderr, " VOL=%s", onOffStr(*volumetric));
    if (volumetricSteps)
        std::fprintf(stderr, " VOL_STEPS=%d", *volumetricSteps);
    if (giIntensity)
        std::fprintf(stderr, " GI_INTENSITY=%.2f", static_cast<double>(*giIntensity));
    if (lightmap)
        std::fprintf(stderr, " LIGHTMAP=%s", onOffStr(*lightmap));
    if (diffuseProbes)
        std::fprintf(stderr, " SH9=%d", int(*diffuseProbes));
    if (probePremix)
        std::fprintf(stderr, " PROBE_PREMIX=%s", onOffStr(*probePremix));
    if (gpuSceneMinPixels > 0.0f)
        std::fprintf(stderr, " GPU_SCENE_MIN_PIXELS=%g", gpuSceneMinPixels);
    if (!shadowReceiverCull)
        std::fprintf(stderr, " SHADOW_RECEIVER_CULL=0");
    if (rayHulls)
        std::fprintf(stderr, " RAY_HULLS=1");
    if (raySunDistance > 0.f)
        std::fprintf(stderr, " RAY_SUN_DISTANCE=%g", raySunDistance);
    if (shadowFarLodScale > 1.0f)
        std::fprintf(stderr, " SHADOW_FAR_LOD_SCALE=%g", shadowFarLodScale);
    if (shadowMinCasterTexels > 0.0f)
        std::fprintf(stderr, " SHADOW_MIN_CASTER_TEXELS=%g", shadowMinCasterTexels);
    if (shadowCpuCascadeLeaves)
        std::fprintf(stderr, " SHADOW_CPU_CASCADE_LEAVES=%s", onOffStr(*shadowCpuCascadeLeaves));
    if (contactShadows)
        std::fprintf(stderr, " CONTACT_SHADOWS=%s", onOffStr(*contactShadows));
    if (localContactShadows)
        std::fprintf(stderr, " LOCAL_CONTACT_SHADOWS=%s", onOffStr(*localContactShadows));
    if (contactShadowSteps)
        std::fprintf(stderr, " CONTACT_SHADOWS_STEPS=%d", *contactShadowSteps);
    if (contactShadowDist)
        std::fprintf(stderr, " CONTACT_SHADOWS_DIST=%g", *contactShadowDist);
    if (contactShadowThickness)
        std::fprintf(stderr, " CONTACT_SHADOWS_THICKNESS=%g", *contactShadowThickness);
    if (contactShadowRes)
        std::fprintf(stderr, " CONTACT_SHADOWS_RES=%d", *contactShadowRes);
    if (geometryStreaming)
        std::fprintf(stderr, " GEO_STREAMING=%s", onOffStr(*geometryStreaming));
    if (geometryBudgetMb)
        std::fprintf(stderr, " GEO_ENV_LIMIT=%uMiB", *geometryBudgetMb);
    if (geometryEvictIdle)
        std::fprintf(stderr, " GEO_EVICT_IDLE=%u", *geometryEvictIdle);
    if (normalFix)
        std::fprintf(stderr, " NORMAL_FIX=%s", onOffStr(*normalFix));
    if (normalFixDebug)
        std::fprintf(stderr, " NORMAL_FIX_DEBUG=%s", onOffStr(*normalFixDebug));
    opt(ambient, "AMBIENT");
    opt(planarReflection, "PLANAR_REFLECTION");
    if (capture >= 0)
        std::fprintf(stderr, " CAPTURE=%d", capture);
    if (ssrDump >= 0)
        std::fprintf(stderr, " SSR_DUMP=%d", ssrDump);
    if (evsmDump >= 0)
        std::fprintf(stderr, " EVSM_DUMP=%d", evsmDump);
    if (camPos)
        std::fprintf(stderr, " CAM_POS=%s", camPos->c_str());
    if (camFwd)
        std::fprintf(stderr, " CAM_FWD=%s", camFwd->c_str());
    if (camFovDeg)
        std::fprintf(stderr, " FOV=%.1f", *camFovDeg);
    if (meshSet && !mesh)
        std::fprintf(stderr, " MESH=0");
    if (!blendedGeometry)
        std::fprintf(stderr, " BLENDED_GEOMETRY=0");
    if (wireframe)
        std::fprintf(stderr, " WIREFRAME=1");
    if (leanStartup)
        std::fprintf(stderr, " LEAN=1");
    if (benchWidth)
        std::fprintf(stderr, " BENCH_OUTPUT=%ux%u", benchWidth, benchHeight);
    if (benchHidden)
        std::fprintf(stderr, " BENCH_HIDDEN=1");
    if (statsHud)
        std::fprintf(stderr, " STATS_HUD=1");
    if (giClayEv)
        std::fprintf(stderr, " GI_CLAY_EV=%.2f", static_cast<double>(*giClayEv));
    if (hitchLogMs > 0)
        std::fprintf(stderr, " HITCH_LOG=%.1fms", static_cast<double>(hitchLogMs));
    if (renderScale > 0)
        std::fprintf(stderr, " RENDER_SCALE=%.2f", static_cast<double>(renderScale));
    if (texstreamMipBias != 0.0f)
        std::fprintf(stderr, " TEXSTREAM_MIP_BIAS=%.3f", static_cast<double>(texstreamMipBias));
    if (cullDump >= 0)
        std::fprintf(stderr, " CULL_DUMP=%d", cullDump);
    std::fprintf(stderr, "\n");
    std::fflush(stderr);
}

void RunConfig::WarnUnknown(std::span<const char* const> hostPins) {
    // Known set: every name Parse() reads, plus build-time (CMake/env-only)
    // names that are legitimately unset at runtime, plus the dead #if 0
    // TMP-DIAG names (warn would be noise; they stay out of Parse).
    static const char* kKnown[] = {
        "TOURMALINE_CONTENT_DIR",
        "TOURMALINE_RNG_SEED",
        "TOURMALINE_AA",
        "TOURMALINE_A2C",
        "TOURMALINE_TEXTURE_FILTER",
        "TOURMALINE_TERRAIN",
        "TOURMALINE_TEXSTREAM_MIP_BIAS",
        // WorldRenderer reads these directly for reproducible captures.
        "TOURMALINE_MOTION_BLUR",
        "TOURMALINE_LODBUDGET",
        "TOURMALINE_SHADOW_LODBUDGET",
        "TOURMALINE_RAY_HULLS",
        "TOURMALINE_RAY_SUN_DISTANCE",
        "TOURMALINE_RAYTRACED_SHADOWS", // WorldRenderer hardware sunlight override
        "TOURMALINE_CULL_DUMP",
        "TOURMALINE_TERRAIN_HFSHADOW",
        "TOURMALINE_CANOPY_FOG",
        "TOURMALINE_CANOPY_MIN_PIXELS",
        "TOURMALINE_CANOPY_FULL",
        "TOURMALINE_CANOPY_BATCH",
        "TOURMALINE_CANOPY_DEPTH_PREPASS",
        "TOURMALINE_CANOPY_CPU_CULL",
        "TOURMALINE_TERRAIN_RELIEF",
        "TOURMALINE_TERRAIN_SCATTER_MESH",
        "TOURMALINE_TERRAIN_GRASS",
        "TOURMALINE_TERRAIN_GRASS_ALPHA_SIZE",
        "TOURMALINE_TERRAIN_SOLID",
        "TOURMALINE_TERRAIN_WATER",
        "TOURMALINE_WATER_MODEL",
        "TOURMALINE_RIVER",
        "TOURMALINE_TERRAIN_HFSHADOW_STEPS",
        "TOURMALINE_CAM_FWD",
        "TOURMALINE_CAM_YAW",
        "TOURMALINE_CAM_POS",
        "TOURMALINE_FOV",
        "TOURMALINE_SKY_COLOR",
        "TOURMALINE_VOLUMETRIC",
        "TOURMALINE_VOLUMETRIC_STEPS",
        "TOURMALINE_VOLUMETRIC_DENSITY",
        "TOURMALINE_VOLUMETRIC_GI_REFRESH",
        "TOURMALINE_VOLUMETRIC_FIELD_CADENCE",
        "TOURMALINE_GODRAYS",
        "TOURMALINE_FOG_CSM",
        "TOURMALINE_GODRAYS_DEBUG",
        "TOURMALINE_GODRAYS_INTENSITY",
        "TOURMALINE_VOLUMETRIC_INTENSITY",
        "TOURMALINE_FOG_GI_DEBUG",
        "TOURMALINE_VOLUMETRIC_SUN",
        "TOURMALINE_VOLUMETRIC_GI",
        // WorldFields/WorldPartition (the atlas-backed voxel-field system +
        // the C-map's streaming layers; parsed at their use sites):
        "TOURMALINE_WORLD_FIELDS",
        "TOURMALINE_WORLDMAP",
        // Fog-GI A/B source toggle (0=worldfield, 1=octree, 2=sky-only):
        "TOURMALINE_FOG_GI_SOURCE",
        "TOURMALINE_VOLUMETRIC_GI_VOLUMES",
        "TOURMALINE_SSR",
        "TOURMALINE_SSGI",
        "TOURMALINE_DDGI",
        "TOURMALINE_DDGI_SKY_FALLBACK",
        "TOURMALINE_DDGI_SHADOW_LIFT",
        "TOURMALINE_DDGI_BOUNCES",
        "TOURMALINE_DDGI_INDIRECT",
        "TOURMALINE_DDGI_SUN",
        "TOURMALINE_DDGI_TRACE_ALL",
        "TOURMALINE_DDGI_HYSTERESIS",
        "TOURMALINE_DDGI_RELOCATE",
        "TOURMALINE_DDGI_FREEZE",
        "TOURMALINE_SETTINGS",
        "TOURMALINE_DDGI_BAKE",
        "TOURMALINE_DDGI_PAGE_CASCADES",
        "TOURMALINE_DDGI_BAKE_SOLAR",
        "TOURMALINE_DDGI_BAKE_PLAN",
        "TOURMALINE_DDGI_FINE_ONLY",
        "TOURMALINE_MAP_STREAMING_RADIUS",
        "TOURMALINE_DDGI_STREAM_RADIUS",
        "TOURMALINE_BLOOM_THRESHOLD",
        "TOURMALINE_BLOOM_INTENSITY",
        "TOURMALINE_BLOOM_FFT",
        "TOURMALINE_AO",
        "TOURMALINE_AUTO_EXPOSURE",
        "TOURMALINE_CUBEMAP",
        "TOURMALINE_SH9",
        "TOURMALINE_HIZ",
        "TOURMALINE_SCENE_VISIBILITY",
        "TOURMALINE_TERRAIN_HIZ",
        "TOURMALINE_PLACEMENT_HIZ",
        "TOURMALINE_MIRROR_HIZ",
        "TOURMALINE_GPU_SCENE_TASK_TEMPORAL",
        "TOURMALINE_SHADOW_CPU_CASCADE_LEAVES",
        "TOURMALINE_MOTION_DEPTH_STATIC",
        "TOURMALINE_SHADOW_CASTERS_DIAG",
        "TOURMALINE_SHADOW_RECEIVER_CULL",
        "TOURMALINE_SHADOW_FAR_LOD_SCALE",
        "TOURMALINE_SHADOW_MIN_CASTER_TEXELS",
        "TOURMALINE_GPU_SCENE_MIN_PIXELS",
        "TOURMALINE_LOD",
        "TOURMALINE_WEATHER",
        "TOURMALINE_TIME_OF_DAY",
        "TOURMALINE_DAY_SECONDS",
        "TOURMALINE_DAY_PROBES",
        "TOURMALINE_NIGHT_PROBES",
        "TOURMALINE_DETAIL_RADIUS",
        "TOURMALINE_PLACEMENT_DIAG",
        "TOURMALINE_PLACEMENT_OPAQUE_MESH",
        "TOURMALINE_PLACEMENT_CARD_MESH",
        "TOURMALINE_PLACEMENT_MESH",
        "TOURMALINE_PLACEMENT_FIELDS",
        "TOURMALINE_LODFULL",
        "TOURMALINE_SHADERLOD",
        "TOURMALINE_SPLIT",
        "TOURMALINE_BLENDED_GEOMETRY",
        "TOURMALINE_WIREFRAME",
        "TOURMALINE_CULLFLAGS",
        "TOURMALINE_FREEZE_CULL",
        "TOURMALINE_AUDIT",
        "TOURMALINE_DEBUGVIEW",
        "TOURMALINE_GI_CLAY_EV",
        "TOURMALINE_DLSS",
        "TOURMALINE_MESH",
        "TOURMALINE_ANIM",
        "TOURMALINE_RENDER_SCALE",
        "TOURMALINE_DS",
        "TOURMALINE_DS_DUMP",
        "TOURMALINE_FP_MASKS",
        "TOURMALINE_DS_VIZ",
        "TOURMALINE_CAPTURE",
        "TOURMALINE_DECALS",
        "TOURMALINE_DECAL_AUTOSPLAT",
        "TOURMALINE_EVSM",
        "TOURMALINE_EVSM_SOFT",
        "TOURMALINE_SHADOW_MAPS",
        "TOURMALINE_SHADOW_PAGE_METRES",
        "TOURMALINE_CINEMATIC_SHADOWS",
        "TOURMALINE_SDSM",
        "TOURMALINE_SDSM_TRACE",
        "TOURMALINE_SHADOW_FADE",
        "TOURMALINE_EVSM_DUMP",
        "TOURMALINE_SSR_DUMP",
        "TOURMALINE_IBL",
        "TOURMALINE_CUBEMAP_DEBUG",
        "TOURMALINE_CUBEMAP_BALLS",
        "TOURMALINE_PROBE_PREMIX",
        "TOURMALINE_CONTACT_SHADOWS",
        "TOURMALINE_LOCAL_CONTACT_SHADOWS",
        "TOURMALINE_CONTACT_SHADOWS_STEPS",
        "TOURMALINE_CONTACT_SHADOWS_DIST",
        "TOURMALINE_CONTACT_SHADOWS_THICKNESS",
        "TOURMALINE_CONTACT_SHADOWS_RES",
        "TOURMALINE_GEOMETRY_STREAMING",
        "TOURMALINE_COARSE_ONLY",
        "TOURMALINE_GEOMETRY_BUDGET_MB",
        "TOURMALINE_GEOMETRY_EVICT_IDLE",
        "TOURMALINE_LIGHT_CROWD",
        "TOURMALINE_DUST",
        "TOURMALINE_RAIN",
        "TOURMALINE_AMBIENT",
        "TOURMALINE_SSPROBES_PRESET",
        "TOURMALINE_SSPROBES_TILE",
        "TOURMALINE_SSPROBES_UPDATES",
        "TOURMALINE_GI",
        "TOURMALINE_GI_DEBUG",
        "TOURMALINE_GI_DEBUG_LEVEL",
        "TOURMALINE_GI_INTENSITY",
        "TOURMALINE_GI_POINTS",
        "TOURMALINE_GI_OCCLUDE",
        "TOURMALINE_STREAMING",
        "TOURMALINE_GFX_SEED_HISTORY",
        "TOURMALINE_LIGHTMAP",
        "TOURMALINE_GI_VOLUMES",
        "TOURMALINE_GI_STATS",
        "TOURMALINE_GI_COEFF_CONST",
        "TOURMALINE_GI_OCTAHEDRAL",
        "TOURMALINE_GI_HYBRID",
        "TOURMALINE_GI_FIXED_ENVVIS",
        "TOURMALINE_GI_EXPORT_CONSTANT",
        "TOURMALINE_GI_EXPORT_ENVSPEC",
        "TOURMALINE_GI_EXPORT_DIAG",
        "TOURMALINE_GI_EXPORT_IRRADIANCE",
        "TOURMALINE_GI_EXPORT_SPECULAR",
        "TOURMALINE_HITCH_LOG",
        "TOURMALINE_LEAN",
        "TOURMALINE_BENCH_OUTPUT",
        "TOURMALINE_BENCH_HIDDEN",
        "TOURMALINE_TEXVIEW_REPRO",
        "TOURMALINE_STATS_HUD",
        "TOURMALINE_NORMAL_FIX",
        "TOURMALINE_NORMAL_FIX_DEBUG",
        "TOURMALINE_MATERIAL_CENSUS",
        "TOURMALINE_SSR_STENCILVIEW",
        "TOURMALINE_SSR_DEBUG",
        // SSR blur-filter pin (0 = 2D baseline, 1 = separable H+V): seeds
        // WorldRenderer's m_ssrBlurMode at startup (the UI combo still
        // wins interactively).
        "TOURMALINE_SSR_BLUR",
        "TOURMALINE_HOST_COPY",
        "TOURMALINE_AFTERMATH",
        "TOURMALINE_SERIALIZE",
        "TOURMALINE_BARRIER_TRACE",
        "TOURMALINE_ASYNC_COMPUTE",
        "TOURMALINE_PIPELINE_CACHE_DIR",
        "TOURMALINE_NO_VALIDATION",
        "TOURMALINE_TEXSTREAM_TRACE",
        "TOURMALINE_TRACE_WAITS",
        // One-shot debug dumps (TMP-DIAG family): the filter-chain audit,
        // the allocation-ledger dump, the gfx registration dumps.
        "TOURMALINE_FILTERAUDIT",
        "TOURMALINE_MEMDUMP",
        "TOURMALINE_DUMPGFX",
        "TOURMALINE_DUMPBATCH",
        "TOURMALINE_DUMPMAP",
        "TOURMALINE_DUMPMAT",
        "TOURMALINE_HIDEGROUP",
        "TOURMALINE_SHOWGROUP",
        "TOURMALINE_STRICT",
        // Asteroids game host (asteroids/src/InvadersGame.cpp): 0 mutes
        // the sponza invaders layer; any other value (or unset) keeps it.
        "TOURMALINE_INVADERS",
        "TOURMALINE_SPD",
        "TOURMALINE_HZB_SPD",
        "TOURMALINE_HZB_SPD_VERIFY",
        "TOURMALINE_HIZ_SPD",
        "TOURMALINE_HIZ_SPD_VERIFY",
        "TOURMALINE_EDITOR_VP_QUAD",
        "TOURMALINE_EDITOR_MESHLETS",
        "TOURMALINE_EDITOR_LODS",
        "TOURMALINE_EDITOR_SHADERLODS",
        "TOURMALINE_EDITOR_OPEN_AT",
        "TOURMALINE_EDITOR_OPEN_AT2",
        // Program-entry memory sizing (Engine/Memory/alloc_config.h): parsed
        // by ::tour::config::Runtime() BEFORE this snapshot, so they are not
        // RunConfig fields - listed here only to keep the typo warning quiet.
        "TOURMALINE_MEM_PROCESS_MB",
        "TOURMALINE_MEM_FRAME_MB",
        "TOURMALINE_MEM_TRANSIENT_MB",
        "TOURMALINE_MEM_APP_ARENA_MB",
        "TOURMALINE_MEM_FRAME_ARENA_MB",
        "TOURMALINE_MEM_COMMIT_MB",
        "TOURMALINE_MEM_STREAMER_MB",
        "TOURMALINE_MEM_STAGING_RING_MB",
        "TOURMALINE_MEM_BULK_RING_MB",
        "TOURMALINE_MEM_BULK_INITIAL_MB",
        "TOURMALINE_MEM_FLUSH_MB",
        "TOURMALINE_MEM_READBACK_MIN_KB",
        "TOURMALINE_MEM_READBACK_MAX_MB",
        "TOURMALINE_MEM_THREAD_SLOTS",
        "TOURMALINE_BENCH_CPU_LIMIT",
        "TOURMALINE_BENCH_VRAM_MB",
        "TOURMALINE_MEM_GEOMETRY_MB",
        "TOURMALINE_MEM_TEXTURE_MB",
        "TOURMALINE_MEM_STATIC_VERTEX_MB",
        "TOURMALINE_MEM_STATIC_INDEX_MB",
        "TOURMALINE_MEM_STATIC_LIGHTMAP_MB",
        "TOURMALINE_MEM_TARGET_BLOCK_MB",
        // Build-time / CMake-only (legit in env, not runtime knobs):
        "TOURMALINE_PCH",
        "TOURMALINE_DS_VIZ",
        "TOURMALINE_SHADER_DEBUG",
        "TOURMALINE_SHADER_OD_RETRY",
        // Hot-reload service pins - read directly by shader_reload (the
        // arming vars) and the renderer (the swap frame-safety regression
        // pin), documented AGENTS knobs rather than RunConfig state:
        "TOURMALINE_SHADER_RELOAD",
        "TOURMALINE_SHADER_RELOAD_SRC",
        "TOURMALINE_SHADER_SWAP",
        // GPU-scene / skinning debug pins (the KD diagnostic family, the
        // raster/temporal A-B switches, the validate bridge, the deformed
        // heap dump) - one-shot static latches read directly at their
        // sites, documented diagnostic knobs rather than RunConfig state.
        "TOURMALINE_GPU_SCENE_RASTER",
        "TOURMALINE_GPU_SCENE_VISIBILITY",
        "TOURMALINE_GPU_SCENE_VISIBILITY_PROD",
        "TOURMALINE_GRID_DIAG",
        "TOURMALINE_DOF",
        "TOURMALINE_DOF_FOCUS",
        "TOURMALINE_DOF_RANGE",
        "TOURMALINE_DOF_RADIUS",
        "TOURMALINE_LENS_FLARE",
        "TOURMALINE_CASCADE_MAX_DISTANCE",
        "TOURMALINE_CUBEMAP_BUDGET",
        "TOURMALINE_CAM_TOUR",
        "TOURMALINE_GPU_SCENE_TEMPORAL",
        "TOURMALINE_GPU_SCENE_VALIDATE",
        "TOURMALINE_TASK_NO_CONE",
        "TOURMALINE_TASK_NO_HIZ",
        "TOURMALINE_KD",
        "TOURMALINE_KD_NOMESH",
        "TOURMALINE_KD_NOSEED",
        "TOURMALINE_KD_NOSKIN",
        "TOURMALINE_SKINBOUNDS_DUMP",
        // GPU-scene barrier/HZB optimization candidates (A/B/C/D/E switches)
        // plus the task/mesh + meshlet-compact A/B levers and the mesh-stage
        // vertex A/B pin - one-shot static latches read directly at their
        // sites, documented diagnostic knobs rather than RunConfig state.
        "TOURMALINE_GPU_SCENE_SCOPED_BARRIERS",
        "TOURMALINE_GPU_SCENE_FUSED_COUNT",
        "TOURMALINE_GPU_SCENE_FUSED_WORK_ADD",
        "TOURMALINE_GPU_SCENE_ATOMIC_APPEND",
        "TOURMALINE_GPU_SCENE_TASK_MESH",
        "TOURMALINE_GPU_SCENE_MESHLETS",
        "TOURMALINE_GPU_SCENE_INDEXED_MESHLETS",
        "TOURMALINE_FAST_VERTEX",
        // Stale doc-only (AGENTS.md): warn to guide migration, not error.
        "TOURMALINE_TRANSPARENCY",
        "TOURMALINE_PLANAR_REFLECTION",
    };
    auto known = [&](const char* n) {
        for (const auto& p : AtmosphereParameters)
            if (std::string_view(n) == p.pin)
                return true;
        for (const char* k : hostPins)
            if (std::strcmp(n, k) == 0)
                return true;
        for (const char* k : kKnown)
            if (std::strcmp(n, k) == 0)
                return true;
        return false;
    };
#if defined(_WIN32)
    for (char** e = _environ; e && *e; ++e) {
        const char* eq = std::strchr(*e, '=');
        if (!eq)
            continue;
        // (*e, eq) would mix char*/const char* and fail ctor deduction —
        // count form is unambiguous.
        std::string name(*e, static_cast<size_t>(eq - *e));
        if (name.rfind("TOURMALINE_", 0) == 0 && !known(name.c_str()))
            std::fprintf(
                stderr, "[RunConfig] unknown TOURMALINE_* var (typo?): %s\n", name.c_str());
    }
#else
    for (char** e = ::environ; e && *e; ++e) {
        const char* eq = std::strchr(*e, '=');
        if (!eq)
            continue;
        std::string name(*e, static_cast<size_t>(eq - *e));
        if (name.rfind("TOURMALINE_", 0) == 0 && !known(name.c_str()))
            std::fprintf(
                stderr, "[RunConfig] unknown TOURMALINE_* var (typo?): %s\n", name.c_str());
    }
#endif
    std::fflush(stderr);
}

} // namespace tour
