// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// THE PROJECT RECIPE (the authored <name>.tourrecipe): the developer's
// build definition — the entry scene, the packages to produce, their
// dependencies, and the bake configuration. ONE recipe builds ONE
// project into one or more .pak archives + a generated appmanifest
// (.tapp — see the resolver/executor for the output side).
//
// This header is the PARSER ONLY: syntax + schema validation into typed
// structures, with filename/line/directive diagnostics. It performs NO
// filesystem discovery and executes NO build stage — resolution
// (globs, tours, ownership) lives in recipe_resolver.h, execution in
// build_pipeline.h.
//
// Grammar v1 (line-oriented, versioned; # comments run to end-of-line
// OUTSIDE quoted values; blank lines skipped; CRLF/LF both accepted; a
// leading UTF-8 BOM is tolerated; values may be quoted with '"' — no
// escape sequences, a quoted value may contain spaces and '#'):
//
//   recipe <version>          REQUIRED, must be the FIRST directive;
//                              only version 1 exists (kRecipeGrammarVersion)
//   project <name>            optional display name
//   entry <scene.tour>        REQUIRED, project-relative; must be some
//                              [pak]'s 'scene' (the entry has to ship)
//   bake gi [on|off]          the GI volume bake (bare = on)
//   bake cubemaps [on|off]    the cubemap capture bake (bare = on)
//   bake sdf [on|off]         per-geometry mesh-local distance sidecars
//   materialChannel <target> <slot|one|zero> <r|g|b|a>
//      repeated project-level declarations for all material outputs:
//      baseColor.r/g/b/a, normal.r/g/b, emissive.r/g/b,
//      ao, cavity, roughness, metallic.
//      All outputs are composed into canonical packed textures at import
//      (RGBA baseColor, RGB normal/emissive, RGBA scalar AO/cavity/
//      roughness/metallic). Source slot is baseColor, normal, emissive,
//      occlusion, metallicRoughness or cavity. Unset channels retain their
//      standard glTF source/default; missing explicitly named images fail.
//      Source images must have matching pixel dimensions.
//   materialEncoding <baseColor|normal|emissive|scalar> <rgba8|bc1|bc3|bc4|bc5|bc7>
//                              per-generated-output KTX2 format; without
//                              this directive, existing RGBA8 behavior stays.
//   materialPacking <source> <AO> <cavity> <roughness> <metallic>
//                              optional project-wide packed-channel rule;
//                              source = metallicRoughness | occlusion;
//                              each channel = r | g | b | a (lowercase).
//                              Example: materialPacking metallicRoughness r a g b
//                              The selected existing source texture is
//                              reused for all four scalar properties.
//                              Legacy reuse mode does not synthesize new bytes;
//                              prefer materialChannel for actual repacking.
//                              Missing source slots retain glTF defaults.

//
//   [pak <id>]                one section per package; ids unique
//   output <file.pak>         REQUIRED per pak; unique across paks
//   include <glob>            repeatable; project-relative glob ('**'
//                              crosses directories, '*'/'?' stay in one
//                              segment) claiming OWNED asset files
//   scene <scene.tour>        the pak's owning scene (at most one;
//                              unique across paks — a scene ships once)
//   world <name> <scene.tour> repeat for independent worlds instead of scene
//   ddgi-pages <directory>    optional GPU bake for the preceding world
//   depends <pak-id>          repeatable, ordered; a REAL dependency
//                              edge (mount order + permitted
//                              cross-pak references), never a hint
//   dependencies transitive   'none' (the default) or 'transitive'
//   bake gi [on|off]          OPTIONAL per-pak override of the
//   bake cubemaps [on|off]    recipe-level switches, for THIS pak's
//                              scene stages only (a stress-scene pak
//                              beside a baked demo pak; 'sdf' is
//                              family-wide and stays header-only)
//
// Paths are PROJECT-RELATIVE with forward slashes (Windows-authored
// backslashes are normalized): absolute paths, drive letters, '..'/
// '.' segments, and empty segments are rejected. Wildcards are legal
// ONLY in 'include'. No scripting, no environment expansion, no
// expressions — a recipe is data, never a program.

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace smvk::project {

// The grammar version this build reads. Unsupported versions are
// rejected with a diagnostic (never guessed at).
inline constexpr uint32_t kRecipeGrammarVersion = 1;

struct RecipeWorld {
    std::string name;
    std::string scene;
    std::string ddgiPages;
    std::string rayHulls{};
    bool operator==(const RecipeWorld&) const = default;
};

// Legacy plans and hand-built editor recipes still use the scalar scene.
// Named plans retain the first tour there for single-scene reporting.
inline std::vector<RecipeWorld> SceneInputs(const std::string& scene,
                                            const std::vector<RecipeWorld>& worlds) {
    if (!worlds.empty())
        return worlds;
    if (scene.empty())
        return {};
    return {{"", scene, ""}};
}

// One [pak <id>] section, verbatim from the authored recipe (authored
// order preserved — resolution topo-sorts for the plan).
struct RecipePak {
    std::string id;
    std::string output;                // authored output file name
    std::string scene;                 // project-relative tour ("" = none)
    std::string map;                   // optional authored .map world distribution
    std::vector<std::string> includes; // project-relative globs, authored order
    std::vector<std::string> depends;  // pak ids, authored order
    bool dependenciesTransitive = false;
    // Per-pak bake overrides: unset = inherit the recipe-level 'bake'
    // switches. A pak shipping a stress scene beside a fully baked
    // demo pak (the sponza_10 grid paks) turns ITS capture/GI bakes
    // off without demoting the recipe for every other pak. 'sdf' is a
    // geometry-family-wide bake and stays recipe-level only.
    std::optional<bool> bakeGi;
    std::optional<bool> bakeCubemaps;
    std::optional<bool> bakeAudio;
    size_t line = 0; // the [pak] header's 1-based line
    std::vector<RecipeWorld> worlds;

    [[nodiscard]] bool HasContentSource() const {
        return !scene.empty() || !map.empty() || !includes.empty();
    }
};

// Authored only in the project .tourrecipe, never in a scene .tour.
struct MaterialChannelRule {
    std::string
        target; // AO, cavity, roughness, metallic, baseColor.r..a, normal.r..b, emissive.r..b
    std::string source; // source material texture slot or constant one/zero
    char channel = 'r'; // r/g/b/a, ignored for constants
    bool operator==(const MaterialChannelRule& other) const {
        return target == other.target && source == other.source && channel == other.channel;
    }
};

struct MaterialPackingRule {
    std::vector<MaterialChannelRule> channels; // canonical output textures assembled at import
    std::array<std::string, 4> encodings{};    // baseColor, normal, emissive, scalar; empty=default
    std::string Signature() const {
        std::string result;
        for (const auto& c : channels)
            result += c.target + "=" + c.source + "." + c.channel + ";";
        for (size_t i = 0; i < encodings.size(); ++i)
            if (!encodings[i].empty())
                result += "encoding" + std::to_string(i) + "=" + encodings[i] + ";";
        if (channels.empty() && !source.empty())
            result = "reuse:" + source + ":" + std::to_string(PackedWord());
        return result;
    }
    std::string source; // metallicRoughness or occlusion; empty = native glTF
    int ao = 0, cavity = 0, roughness = 1, metallic = 2;
    int PackedWord() const {
        return ao | (cavity << 2) | (roughness << 4) | (metallic << 6);
    }
    bool operator==(const MaterialPackingRule& rhs) const {
        return channels == rhs.channels && encodings == rhs.encodings && source == rhs.source &&
               ao == rhs.ao && cavity == rhs.cavity && roughness == rhs.roughness &&
               metallic == rhs.metallic;
    }
};
struct ProjectRecipe {
    uint32_t version = 0; // 0 = unparsed (a valid parse always records 1)
    std::string projectName;
    std::string entry; // project-relative entry scene tour
    bool bakeGi = false;
    bool bakeCubemaps = false;
    bool bakeAudio = false;
    bool bakeSdf = true;
    // Geometry-import (derivation) settings for every family the plan
    // packs — the recipe-level expression of the import CLI's LOD knobs.
    // 'import lods off' strips LOD derivations entirely: every mesh cooks
    // as a single-level chain (the shape the GPU-driven raster
    // eligibility gate requires). 'import lod-ratios'/'import lod-error'
    // shape the chain while lods derive. Defaults are DeriveConfig's own,
    // so recipes without import lines behave exactly as before.
    bool importLods = true;
    std::vector<float> importLodRatios{0.75f, 0.5f, 0.3f, 0.15f};
    float importLodError = 0.01f;
    // Opt-in impostor RT-proxy bake (DeriveConfig::impostorProxy): bakes the
    // six-view depth proxy into static opaque geometry at import. Default OFF.
    bool importImpostor = false;
    uint32_t importImpostorRes = 64; // per-view atlas tile (2..512)
    // Opt-in shadow-proxy LOD (DeriveConfig::boxProxyLod): appends a 12-tri
    // AABB box as the coarsest LOD so the shadow pass's coarser pixel budget
    // selects it at far texel densities. Default OFF.
    bool importBoxProxy = false;
    MaterialPackingRule materialPacking;
    std::vector<RecipePak> paks; // authored order

    [[nodiscard]] const RecipePak* FindPak(const std::string& id) const;
};

// A parse failure: WHERE (1-based line; 0 = not line-specific, e.g. a
// missing directive), WHAT (the offending directive/section token), and
// WHY. Format() renders the caller-facing single line — the parser
// works on text, so the FILENAME is the caller's contribution.
struct RecipeDiagnostic {
    size_t line = 0;
    std::string directive;
    std::string message;

    [[nodiscard]] std::string Format(const std::string& file) const;
};

// Parse a recipe file. False + err on the FIRST offending line; `out`
// is untouched on failure (parse-into-temp, publish on success is the
// caller's pattern — a failed parse never half-populates a recipe).
bool ParseProjectRecipe(const std::string& path, ProjectRecipe& out, RecipeDiagnostic& err);

// The same grammar over in-memory text (tests; the editor's unsaved
// buffers later). Identical diagnostics — the line numbers are the
// text's own.
bool ParseProjectRecipeText(const std::string& text, ProjectRecipe& out, RecipeDiagnostic& err);

} // namespace smvk::project
