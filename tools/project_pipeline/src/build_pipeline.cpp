// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// The project build orchestrator (see build_pipeline.h). Stage tools are
// resolved beside THIS executable (the build root — every tool shares
// RUNTIME_OUTPUT_DIRECTORY) and run as subprocesses with exit-code
// propagation. The build SETTINGS (stage flags) live in the project's
// .tourmaline/build-settings.txt — persisted, never duplicated in a
// script; missing keys keep the defaults below.

#include <project_pipeline/build_pipeline.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <memory>
#include <random>
#include <set>
#include <sstream>
#include <string_view>
#include <system_error>
#include <vector>

#include <glm/gtc/packing.hpp> // unpackHalf2x16 for the SDF texture bake

#include <Engine/Utils/thread_pool.h> // parallel SDF distance/color bake

// stb_image (static impl, this TU) for the SDF base-color texture bake.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#else
#include <signal.h>
#include <unistd.h>
#endif

namespace {

// Build-lock liveness (issue #291): the lock's owner.pid names the
// builder; a PROVABLY DEAD owner is auto-recovered, anything ambiguous
// (live PID, missing/corrupt row) keeps the original fail-closed
// behavior. Platform note: a PID that was recycled to an unrelated
// process reads as ALIVE - the conservative direction (fail closed).
unsigned long long CurrentPid() {
#if defined(_WIN32)
    return static_cast<unsigned long long>(GetCurrentProcessId());
#else
    return static_cast<unsigned long long>(getpid());
#endif
}

bool ProcessAlive(unsigned long long pid) {
    if (pid == 0)
        return false;
#if defined(_WIN32)
    if (pid > std::numeric_limits<DWORD>::max())
        return true;
    const HANDLE process =
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (!process)
        return GetLastError() != ERROR_INVALID_PARAMETER; // access denied is inconclusive
    DWORD exitCode = 0;
    const bool exited = GetExitCodeProcess(process, &exitCode) && exitCode != STILL_ACTIVE;
    CloseHandle(process);
    return !exited;
#else
    if (pid > static_cast<unsigned long long>(std::numeric_limits<pid_t>::max()))
        return true;
    return kill(static_cast<pid_t>(pid), 0) == 0 || errno != ESRCH;
#endif
}

} // namespace

#include <Engine/App/world.h>
#include <Engine/App/world_page.h>
#include <Engine/Asset/appmanifest.h>
#include <Engine/Asset/asset_registry.h>
#include <Engine/Asset/cluster_serializer.h>
#include <Engine/Asset/content_registry.h>
#include <Engine/Asset/ktx_decode.h>
#include <Engine/Asset/mesh_preparation_policy.h>
#include <Engine/Asset/pak.h>
#include <Engine/Asset/tour.h>

#include <artifact_cache/artifact_cache.h>
#include <artifact_cache/assetdb.h>

#include <source_import/asset_export.h>
#include <source_import/source_formats.h>
#include <source_import/tour_world.h>

#include <project_pipeline/import_pipeline.h>
#include <project_pipeline/project.h>
#include <project_pipeline/project_catalog.h>

namespace smvk::project {

namespace {

namespace fs = std::filesystem;

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h> // GetModuleFileNameA (the stage-tool resolution)
#else
#include <sys/wait.h> // waitpid + the WIFEXITED/WEXITSTATUS macros
#include <unistd.h>   // readlink (/proc/self/exe), fork, execv, _exit
#endif

// ---- build settings (persisted per project) -------------------------------

struct BuildSettings {
    bool cubemap = true;   // the capture bake (Cook --cubemap)
    bool lightmap = false; // deprecated path (off)
    bool gi = false;       // the authored-GI-volume refresh (GiBaker); default OFF to match
                           // the recipe pipeline's `bake gi` default (project_recipe.h).
                           // (The legacy .sggi world-bake knobs — giBackend/giMaxProbes — are
                           // REMOVED (stage 3 of the octree retirement completed the stage-2
                           // retirement): old projects' settings files keep loading, their
                           // giBackend=/giMaxProbes= lines hit the unknown-key skip below.)
};

BuildSettings LoadBuildSettings(const Project& p) {
    BuildSettings s;
    const fs::path path = fs::path(p.DerivedDataDir()) / "build-settings.txt";
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return s;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty() || line[0] == '#')
            continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = line.substr(0, eq);
        const std::string val = line.substr(eq + 1);
        if (key == "cubemap")
            s.cubemap = val != "off";
        else if (key == "lightmap")
            s.lightmap = val == "on";
        else if (key == "gi")
            s.gi = val == "on";
        // (giBackend/giMaxProbes skip: retired with the .sggi bake.)
    }
    return s;
}

// ---- subprocess helper ------------------------------------------------------

fs::path ExePath(const char* name) {
#ifdef _WIN32
    char buf[1024] = {};
    GetModuleFileNameA(nullptr, buf, DWORD(sizeof(buf)));
    return fs::path(buf).parent_path() / name;
#else
    char buf[4096] = {};
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0)
        buf[n] = '\0';
    return fs::path(buf).parent_path() / name;
#endif
}

// Runs a stage EXE with an argument list. NO SHELL anywhere: Windows
// drives CreateProcessW with a properly-quoted command line (cmd.exe's
// quote-stripping rules mangle `std::system` lines that lead with a
// quoted program path), POSIX uses fork + execv with a real argv. The
// child inherits the console (stage output streams through). Returns the
// child's exit code, or -1 + err on a launch/wait failure.
int RunStage(const char* name, const std::vector<std::string>& args, std::string& err) {
    const std::string exe = ExePath(name).generic_string();
#ifdef _WIN32
    // Command-line quoting rule (CreateProcess): double quotes wrap
    // arguments, embedded quotes double up. No argument here carries a
    // quote character, so plain wrapping suffices.
    std::string line;
    for (const std::string& a : args) {
        if (!line.empty())
            line += ' ';
        if (a.find(' ') != std::string::npos || a.empty())
            line += "\"" + a + "\"";
        else
            line += a;
    }
    std::wstring wexe(exe.begin(), exe.end());
    // The command line INCLUDES the program as argv[0] (the CRT parses
    // GetCommandLine; omitting it shifts every stage flag by one).
    std::wstring wline = wexe;
    wline += L' ';
    std::wstring wargs(line.begin(), line.end());
    wline += wargs;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(
            wexe.c_str(), wline.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        err = "failed to launch " + exe + " (CreateProcessW error " +
              std::to_string(GetLastError()) + ")";
        return -1;
    }
    CloseHandle(pi.hThread);
    HANDLE job = pi.hProcess;
    const DWORD wait = WaitForSingleObject(job, INFINITE);
    DWORD code = static_cast<DWORD>(-1);
    if (wait == WAIT_FAILED) {
        err = "wait failed for " + exe;
        CloseHandle(job);
        return -1;
    }
    if (!GetExitCodeProcess(job, &code))
        err = "exit-code query failed for " + exe;
    CloseHandle(job);
    return err.empty() ? int(code) : -1;
#else
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(exe.c_str()));
    for (const std::string& a : args)
        argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    const pid_t pid = fork();
    if (pid == 0) {
        execv(exe.c_str(), argv.data());
        _exit(127);
    }
    if (pid < 0) {
        err = "fork failed for " + exe;
        return -1;
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        err = "wait failed for " + exe;
        return -1;
    }
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    err = exe + " terminated abnormally";
    return -1;
#endif
}

} // namespace

// ---- the shared build-plan executor ------------------------------------

namespace {

// The CLI adapter's exe names: the tools share the build root
// (RUNTIME_OUTPUT_DIRECTORY), resolved beside THIS executable — the
// same contract the legacy BuildProject RunStage calls rely on.
// Windows exes carry .exe; the POSIX tool targets do not.
#ifdef _WIN32
std::string StageExe(const char* base) {
    return std::string(base) + ".exe";
}
#else
std::string StageExe(const char* base) {
    return base;
}
#endif

// The subprocess adapter: flag-for-flag the legacy BuildProject
// invocations (the M2 parity contract — a single-pak plan through this
// adapter IS the legacy build, sequenced by the plan instead of the
// hardcoded steps).
class SubprocessStageAdapter final : public StageAdapter {
  public:
    int Cook(const CookStageArgs& a, std::string& err) override {
        std::vector<std::string> args = {
            a.contentDir, "--tour", a.tour, "--cubemap", a.cubemap ? "on" : "off"};
        if (a.cubemap) {
            // Sparse adaptive octree placement instead of the dense uniform
            // grid: reflection probes stay in the tens (open cells stay
            // coarse, near-surface cells refine) rather than the O(scene /
            // 8 m)^3 lattice, and the budget keeps them within the
            // renderer's kForwardPlusMaxProbes residency.
            args.push_back("--cubemap-octree");
            args.push_back("on");
            args.push_back("--cubemap-octree-budget");
            args.push_back("64");
        }
        args.push_back("--lightmap");
        args.push_back(a.lightmap ? "on" : "off");
        args.push_back("--lods");
        args.push_back(a.lods ? "on" : "off");
        return RunStage(StageExe("Cook").c_str(), args, err);
    }
    int GiBaker(const GiBakerStageArgs& a, std::string& err) override {
        return RunStage(
            StageExe("GiBaker").c_str(), {"--content-dir", a.contentDir, "--tour", a.tour}, err);
    }
    int Pak(const PakStageArgs& a, std::string& err) override {
        // inVfs + extras are POSITIONAL (root, then artifacts); an
        // asset-only pak has NEITHER (an empty positional would smuggle
        // a "" artifact into the CLI's list).
        std::vector<std::string> args = {a.contentDir};
        if (!a.inVfs.empty()) {
            args.push_back(a.inVfs);
            for (const std::string& extra : a.extraArtifacts)
                args.push_back(extra);
        }
        if (!a.tour.empty()) {
            args.push_back("--tour");
            args.push_back(a.tour);
        }
        if (a.bakeAudio)
            args.push_back("--bake-audio");
        for (const auto& file : a.schemaFiles)
            args.insert(args.end(), {"--schema", file});
        for (const auto& world : a.worlds) {
            args.insert(args.end(), {"--world", world.name, world.scene});
            if (!world.ddgiPages.empty())
                args.insert(args.end(), {"--world-ddgi", world.ddgiPages});
            if (!world.rayHulls.empty())
                args.insert(args.end(), {"--world-ray-hulls", world.rayHulls});
        }
        if (!a.mapFile.empty()) {
            args.push_back("--map");
            args.push_back(a.mapFile);
        }
        for (const std::string& path : a.contentSet) {
            args.push_back("--content-set");
            args.push_back(path);
        }
        for (const std::string& path : a.excludeVfs) {
            args.push_back("--exclude-vfs");
            args.push_back(path);
        }
        for (const auto& [path, id] : a.soundIds) {
            args.push_back("--sound-id");
            args.push_back(path);
            char buf[32];
            std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(id));
            args.push_back(buf);
        }
        args.push_back("--out-pak");
        args.push_back(a.outPak);
        if (!a.levelName.empty()) {
            args.push_back("--level");
            args.push_back(a.levelName);
        }
        if (a.verify) {
            args.push_back("--verify");
            args.push_back("on");
        }
        // (registryDir is the IN-PROCESS adapter's surface — the CLI
        // derives its cache by convention; the editor's explicit store
        // rides the library adapter. Output is byte-identical either
        // way, so CLI-vs-editor parity holds.)
        return RunStage(StageExe("Pak").c_str(), args, err);
    }
};

std::string StageFail(const char* stage, int rc, const std::string& err) {
    return err.empty()
               ? ("the " + std::string(stage) + " stage failed (exit " + std::to_string(rc) + ")")
               : ("the " + std::string(stage) + " stage failed: " + err);
}

} // namespace

std::unique_ptr<StageAdapter> MakeSubprocessStageAdapter() {
    return std::make_unique<SubprocessStageAdapter>();
}

// Packing rules are project-wide: if the recipe changes, regenerate
// material assets even when the source model fingerprint is unchanged.
bool RecipePackingMatches(const fs::path& source, const MaterialPackingRule& rule) {
    smvk::assets::AssetManifest manifest;
    std::string err;
    if (!smvk::assets::LoadAssetManifest(source, manifest, err))
        return false;
    for (const auto& entry : manifest.entries) {
        if (entry.kind != smvk::assets::AssetKind::Material)
            continue;
        smvk::assets::MaterialAsset mat;
        if (!smvk::assets::LoadMaterialAsset(source.parent_path() / entry.file, mat, err))
            return false;
        if (!MaterialPackingRuleMatches(rule, mat))
            return false;
    }
    return true;
}

bool RefreshPlanImports(const Project& project,
                        const BuildPlan& plan,
                        std::set<std::string>* reimportedFamilies,
                        std::string& err) {
    err.clear();
    if (reimportedFamilies)
        reimportedFamilies->clear();
    if (!project.Valid()) {
        err = "invalid project (open/init first)";
        return false;
    }
    std::error_code ec;
    const fs::path projectRoot(project.root);
    // Every family the plan packs: scene artifacts + owned Geometry
    // assets. The legacy path covered the root reference only; the plan
    // walks them all. Stale -> the canonical ImportProjectAsset.
    std::set<std::string> families;
    for (const PlanPak& pak : plan.paks) {
        for (const std::string& a : pak.sceneArtifacts)
            families.insert(a);
        for (const PlanAsset& asset : pak.assets)
            if (asset.kind == PlanAssetKind::Geometry)
                families.insert(asset.path);
    }
    std::set<std::string> reimported;
    // The recipe's derivation settings (defaults when the recipe is
    // silent). The freshness check and the re-import both use THESE: the
    // old hardcoded defaults silently re-derived every no-LOD artifact
    // with the full default chain on every build, so a recipe could never
    // ship single-level LOD chains.
    smvk::assets::DeriveConfig importSettings;
    importSettings.lods = plan.importLods;
    importSettings.lodRatios = plan.importLodRatios;
    importSettings.lodTargetError = plan.importLodError;
    importSettings.impostorProxy = plan.importImpostor;
    importSettings.impostorResolution = plan.importImpostorRes;
    importSettings.boxProxyLod = plan.importBoxProxy;
    for (const std::string& artifact : families) {
        const fs::path artifactAbs = projectRoot / fs::path(artifact);
        // The family's source (a mesh source format — .gltf/.glb/.obj):
        // beside a .geometry artifact, or the artifact itself when the
        // tour referenced the raw source.
        std::vector<fs::path> candidates;
        if (smvk::assets::IsMeshSourceFile(artifactAbs))
            candidates.push_back(artifactAbs);
        else
            for (const char* e : {".gltf", ".glb", ".obj"}) {
                fs::path src = artifactAbs;
                src.replace_extension(e);
                candidates.push_back(src);
            }
        for (const fs::path& srcAbs : candidates) {
            if (!fs::is_regular_file(srcAbs, ec))
                continue;
            if ((!fs::is_regular_file(artifactAbs, ec) &&
                 smvk::assets::PartitionedPartFiles(artifactAbs).empty()) ||
                smvk::assets::MeshArtifactStale(srcAbs, importSettings) ||
                !RecipePackingMatches(srcAbs, plan.materialPacking)) {
                ImportRequest req;
                req.project = project;
                req.source = srcAbs;
                req.settings = importSettings;
                req.materialPacking = plan.materialPacking;
                req.materialPackingExplicit = true;
                req.force = true;
                ImportResult result;
                std::string iErr;
                if (!ImportProjectAsset(req, result, iErr)) {
                    err = "reimport failed: " + iErr;
                    return false;
                }
                if (result.derived) {
                    reimported.insert(artifact);
                    std::printf("[build] reimported: %s\n",
                                result.geometry.generic_string().c_str());
                }
            }
            break; // one family per artifact (the first existing source)
        }
    }
    if (reimportedFamilies)
        *reimportedFamilies = std::move(reimported);
    return true;
}

ProjectBuildSession::~ProjectBuildSession() {
    if (lock_.empty())
        return;
    std::error_code ec;
    fs::remove(lock_ / "owner.pid", ec);
    fs::remove(lock_, ec);
}

bool ProjectBuildSession::Acquire(const Project& project, std::string& err) {
    err.clear();
    if (!project.Valid() || !lock_.empty()) {
        err = "invalid project or build session already in use";
        return false;
    }
    const fs::path derived(project.DerivedDataDir());
    std::error_code ec;
    fs::create_directories(derived, ec);
    if (ec) {
        err = "cannot initialize derived directory: " + ec.message();
        return false;
    }
    const auto dir = derived / ".build.lock";
    const auto owner = dir / "owner.pid";
    const auto claim = dir / "recovering";
    if (!fs::create_directory(dir, ec)) {
        // A missing, malformed, inaccessible or live owner is never evidence
        // of a dead writer. Serialize recovery and recheck under the claim.
        const auto abandoned = [&]() {
            std::error_code statusErr;
            if (!fs::is_regular_file(fs::symlink_status(owner, statusErr)))
                return false;
            std::ifstream input(owner);
            std::string value;
            if (!std::getline(input, value) || input.peek() != std::char_traits<char>::eof())
                return false;
            unsigned long long pid = 0;
            const auto end = value.data() + value.size();
            const auto parsed = std::from_chars(value.data(), end, pid);
            return parsed.ec == std::errc{} && parsed.ptr == end && pid && !ProcessAlive(pid);
        };
        if (ec || !fs::is_directory(fs::symlink_status(dir, ec)) || !abandoned() ||
            !fs::create_directory(claim, ec)) {
            err = "project build already active or stale .build.lock; verify the owner: " +
                  dir.generic_string();
            return false;
        }
        if (!abandoned()) {
            fs::remove(claim, ec);
            err = "project build lock owner changed during recovery";
            return false;
        }
        fs::remove(owner, ec);
        if (ec) {
            err = "cannot recover project build lock: " + ec.message();
            fs::remove(claim, ec);
            return false;
        }
        fs::remove(claim, ec);
    }
    lock_ = dir;
    std::ofstream output(owner, std::ios::trunc);
    output << CurrentPid() << "\n";
    output.close();
    if (!output) {
        err = "cannot record project build owner: " + owner.generic_string();
        return false;
    }
    project_ = project;
    return true;
}

bool ExecuteBuildPlan(const Project& project,
                      const BuildPlan& plan,
                      StageAdapter& adapter,
                      const BuildPlanOptions& options,
                      BuildPlanReport& out,
                      std::string& err) {
    err.clear();
    out = BuildPlanReport{};
    ProjectBuildSession session;
    return session.Acquire(project, err) && session.Execute(plan, adapter, options, out, err);
}

bool ProjectBuildSession::Execute(const BuildPlan& plan,
                                  StageAdapter& adapter,
                                  const BuildPlanOptions& options,
                                  BuildPlanReport& out,
                                  std::string& err) const {
    err.clear();
    out = BuildPlanReport{};
    const auto& project = project_;
    if (!project.Valid()) {
        err = "invalid project (open/init first)";
        return false;
    }
    if (plan.paks.empty() || plan.entryPak.empty()) {
        err = "the plan is empty (resolve a recipe first)";
        return false;
    }
    std::error_code ec;
    const fs::path projectRoot(project.root);

    const auto& name = options.manifestName;
    if (name == "." || name == ".." || name.find_first_of("/\\:\r\n") != std::string::npos) {
        err = "manifest name must be a filename stem: " + name;
        return false;
    }
    for (const auto& pak : plan.paks) {
        const auto path = fs::path(pak.output);
        if (path.has_root_path() || path.filename().empty() || path.filename() == "." ||
            std::find(path.begin(), path.end(), "..") != path.end()) {
            err = "invalid package output path: " + pak.output;
            return false;
        }
    }

    // ---- 0) the publish directory --------------------------------------
    fs::path publish =
        options.publishDir.empty() ? projectRoot / "build" : fs::path(options.publishDir);
    if (publish.is_relative())
        publish = projectRoot / publish;
    fs::create_directories(publish, ec);
    if (ec) {
        err = "cannot create publication directory: " + ec.message();
        return false;
    }

    // ---- 1) import freshness (in-process, every family the plan packs) -
    std::set<std::string> reimportedFamilies;
    if (!RefreshPlanImports(project, plan, &reimportedFamilies, err))
        return false;

    // The staged set: every pak writes under publish/.staging/ with its
    // AUTHORED name (BakeStems keys bake discovery on the out-pak stem —
    // the staging name must stay clean); the destructor removes every
    // un-committed staging file, so ANY early return below leaves the
    // previous generation intact.
    // Each build receives an isolated staging directory. Two builders for
    // distinct manifests must never write the same temporary pak name.
    struct StagedSet {
        std::vector<fs::path> files;
        fs::path directory;
        ~StagedSet() {
            std::error_code cleanupEc;
            if (!directory.empty())
                fs::remove_all(directory, cleanupEc);
        }
    } staged;
    const fs::path stagingRoot = publish / ".staging";
    fs::create_directories(stagingRoot, ec);
    if (ec) {
        err = "cannot create staging root: " + ec.message();
        return false;
    }
    fs::path stagingDir;
    std::random_device random;
    for (int attempt = 0; attempt < 32; ++attempt) {
        const uint64_t nonce = (uint64_t(random()) << 32) | uint64_t(random());
        stagingDir = stagingRoot / ("build-" + std::to_string(nonce));
        ec.clear();
        if (fs::create_directory(stagingDir, ec))
            break;
        if (ec && ec != std::errc::file_exists) {
            err = "cannot allocate staging directory: " + ec.message();
            return false;
        }
        stagingDir.clear();
    }
    if (stagingDir.empty()) {
        err = "cannot allocate unique staging directory";
        return false;
    }
    staged.directory = stagingDir;

    // The recipe, authored scenes and explicit inputs must still describe
    // the bytes we cooked. Capture before the first consumer, then rehash
    // just before publication. Bake products are inputs only after baking.
    std::map<fs::path, std::string> inputHashes;
    auto remember = [&](const fs::path& input) {
        const auto path = input.lexically_normal();
        if (inputHashes.contains(path))
            return true;
        int64_t mtime;
        uint64_t size;
        std::string hash;
        if (!FingerprintFile(path.generic_string(), mtime, size, hash, err) || hash.empty()) {
            err = "cannot fingerprint build input '" + path.generic_string() + "': " + err;
            return false;
        }
        inputHashes.emplace(path, std::move(hash));
        return true;
    };
    if (!options.recipePath.empty() && !remember(options.recipePath))
        return false;
    if (!remember(projectRoot / kProjectMarker))
        return false;
    std::map<std::string, fs::path> stageTours;
    for (const auto& pak : plan.paks) {
        if (!pak.map.empty() && !remember(projectRoot / pak.map))
            return false;
        for (const auto& asset : pak.assets) {
            // Scene-aware LOD preparation writes derived geometry. Check
            // the source now and the resulting geometry before packing.
            if (asset.kind == PlanAssetKind::Geometry) {
                auto source = projectRoot / asset.path;
                if (!smvk::assets::IsMeshSourceFile(source)) {
                    for (const auto* ext : {".gltf", ".glb", ".obj"}) {
                        source.replace_extension(ext);
                        if (fs::is_regular_file(source, ec))
                            break;
                    }
                }
                if (fs::is_regular_file(source, ec) && !remember(source))
                    return false;
            } else if (asset.kind != PlanAssetKind::BakeFile && asset.kind != PlanAssetKind::Gi &&
                       !remember(projectRoot / asset.path)) {
                return false;
            }
        }
        if (!pak.worlds.empty() && !options.sceneSnapshot.empty()) {
            err = "A single editor snapshot cannot replace independent world tours";
            return false;
        }
        for (const auto& world : SceneInputs(pak.scene, pak.worlds)) {
            if (!world.rayHulls.empty() && !remember(projectRoot / world.rayHulls))
                return false;
            if (!world.ddgiPages.empty()) {
                std::vector<std::string> files;
                if (!ListDdgiInputs((projectRoot / world.ddgiPages).generic_string(), files, err))
                    return false;
                for (const auto& path : files)
                    if (!remember(path))
                        return false;
            }
            if (!options.sceneSnapshot.empty()) {
                // The editor owns and reads back its explicit writable snapshot.
                stageTours[world.scene] = options.sceneSnapshot;
                continue;
            }
            const auto source = projectRoot / world.scene;
            if (!remember(source))
                return false;
            // Cook and GiBaker stamp GI bindings into the supplied tour. Give
            // all three stages the same private copy, retaining its bake stem.
            const auto dir = stagingDir / "scenes" / std::to_string(stageTours.size());
            const auto copy = dir / source.filename();
            fs::create_directories(dir, ec);
            if (!ec)
                fs::copy_file(source, copy, ec);
            if (!ec)
                fs::permissions(copy, fs::perms::owner_write, fs::perm_options::add, ec);
            if (ec) {
                err = "cannot stage scene '" + world.scene + "': " + ec.message();
                return false;
            }
            stageTours[world.scene] = copy;
        }
    }

    // ---- 2) per scene pak: Cook + GiBaker (plan order) ------------------
    // The bake flags come from the RECIPE (the plan), never
    // build-settings.txt — a recipe build is fully described by its
    // recipe. The PER-PAK resolution applies here: 'bake gi off' or
    // 'bake cubemaps off' inside a [pak] block overrides the recipe
    // switch for THAT pak's scene stages (a stress-scene pak beside a
    // fully baked demo pak). 'bake gi off' skips the GiBaker stage
    // outright; 'bake cubemaps off' passes --cubemap off to Cook.
    for (const PlanPak& pak : plan.paks) {
        for (const auto& world : SceneInputs(pak.scene, pak.worlds)) {
            const auto& tourAbs = stageTours.at(world.scene);
            if (!fs::is_regular_file(tourAbs, ec)) {
                err = "[Cook] the scene tour is missing: " +
                      tourAbs.lexically_normal().generic_string();
                return false;
            }
            {
                CookStageArgs stage;
                stage.contentDir = project.root;
                stage.tour = tourAbs.lexically_normal().generic_string();
                stage.cubemap = pak.bakeCubemaps;
                stage.lightmap = false; // the deprecated path stays off
                stage.lods = plan.importLods;
                stage.registryDir = options.registryDir;
                const int rc = adapter.Cook(stage, err);
                if (rc != 0) {
                    err = StageFail("Cook", rc, err);
                    return false;
                }
            }
            if (pak.bakeGi) {
                GiBakerStageArgs stage;
                stage.contentDir = project.root;
                stage.tour = tourAbs.lexically_normal().generic_string();
                const int rc = adapter.GiBaker(stage, err);
                if (rc != 0) {
                    err = StageFail("GiBaker", rc, err);
                    return false;
                }
            }
        }
    }

    // ---- 2.5) the pre-stage catalog ensure --------------------------------
    // The cooked scenes' audio sections stamp STABLE 0x4xxx ids, so the
    // identity pass runs BEFORE the pak stages (idempotent; on a FIRST
    // build THIS is what mints the .wav sidecars + ids the packer
    // consumes). A plan with no sound assets yields an empty table =
    // the bare-cook semantic (referenced sounds serialize 0).
    // The catalog stays in scope below: the per-pak IDENTITY-TABLE
    // append (the "#ids" registry blob) and the project.h
    // re-stamp read the same rows, and the project's node schemas ride
    // it (the generated project::types + the content-hash fold — the
    // same collection the ids pass runs).
    std::vector<std::pair<std::string, uint64_t>> soundIds;
    ProjectCatalog catalog;
    {
        const std::string registryRoot = smvk::cache::EnsureRegistryRoot(project.DerivedDataDir());
        smvk::cache::AssetDatabase db;
        if (!registryRoot.empty() && db.Open(registryRoot, project.root, err)) {
            std::vector<std::string> deps;
            if (!GenerateProjectCatalog(project, plan, db, catalog, deps, err)) {
                err = "the pre-stage catalog failed: " + err;
                return false;
            }
            for (const auto& dep : deps)
                if (!remember(dep))
                    return false;
            for (const CatalogEntry& e : catalog.sounds)
                soundIds.emplace_back(e.path, e.id);
        } else {
            err = "the asset db open failed for the sound-id table: " + err;
            return false;
        }
    }

    // ---- 3) per pak: Pak (plan order = dependencies first) --------------
    // The ownership tables the stages + the policing need: which pak owns
    // which VFS-addressable path (the resolver's one-owner invariant).
    std::map<std::string, std::string> vfsOwner; // path -> pak id
    for (const PlanPak& pak : plan.paks)
        for (const PlanAsset& asset : pak.assets)
            if (asset.kind != PlanAssetKind::Geometry) {
                if (!remember(projectRoot / asset.path))
                    return false;
                vfsOwner[asset.path] = pak.id;
            }

    // The per-pak reports land in a LOCAL first: they describe PUBLISHED
    // outputs, and a mid-set failure rolls the whole set back — the
    // report must never claim a publication that was undone.
    std::vector<BuildPlanReport::Pak> reps;

    for (const PlanPak& pak : plan.paks) {
        PakStageArgs stage;
        stage.bakeAudio = pak.bakeAudio;
        stage.contentDir = project.root;
        // STAGED PUBLICATION (the content-addressed design): every pak
        // writes under .staging/ with its authored name; only after the
        // WHOLE set verified + policed does the publish pass land the
        // files under CONTENT-ADDRESSED, IMMUTABLE names (<stem>-<digest>
        // .pak — a rename never overwrites an existing pak), and the
        // manifest — the SINGLE-FILE commit point — atomically replaces
        // the .tapp last. A failure anywhere leaves the previous
        // manifest + every pak it references fully intact (a half-published
        // set only adds unreferenced immutable files, which the next
        // successful build sweeps).
        const fs::path stagedPath = (stagingDir / fs::path(pak.output)).lexically_normal();
        stage.outPak = stagedPath.generic_string();
        staged.files.push_back(stagedPath);
        stage.verify = true;
        if (!pak.map.empty()) {
            const fs::path mapPath = (projectRoot / fs::path(pak.map)).lexically_normal();
            if (!fs::is_regular_file(mapPath, ec)) {
                err = "[Pak " + pak.id + "] authored Map is missing: " + mapPath.generic_string();
                return false;
            }
            stage.mapFile = mapPath.generic_string();
        }
        // Geometry is carried by the scene's mesh plan. All other
        // explicit claims need bytes, including scene-owned assets that
        // no draw or emitter happens to reference.
        for (const PlanAsset& asset : pak.assets)
            if (asset.kind != PlanAssetKind::Geometry)
                stage.contentSet.push_back(asset.path);
        if (!pak.scene.empty()) {
            if (pak.sceneArtifacts.empty()) {
                err = "[Pak " + pak.id +
                      "] the scene pak has no root"
                      " artifact (a broken plan — re-resolve)";
                return false;
            }
            for (const std::string& artifact : pak.sceneArtifacts)
                if (!fs::is_regular_file(projectRoot / fs::path(artifact), ec)) {
                    err = "[Pak " + pak.id + "] the artifact is missing: " + artifact;
                    return false;
                }
            if (pak.worlds.empty()) {
                stage.inVfs = pak.sceneArtifacts[0];
                stage.tour = stageTours.at(pak.scene).lexically_normal().generic_string();
            } else {
                stage.worlds = pak.worlds;
                for (auto& world : stage.worlds) {
                    world.scene = stageTours.at(world.scene).generic_string();
                    if (!world.ddgiPages.empty())
                        world.ddgiPages = (projectRoot / world.ddgiPages).generic_string();
                    if (!world.rayHulls.empty())
                        world.rayHulls = (projectRoot / world.rayHulls).generic_string();
                }
            }
            stage.levelName = options.levelName;
            stage.registryDir = options.registryDir;
            // The sound-id table (the pre-stage catalog ensure above):
            // the cooker resolves only the paths its scenes reference;
            // an unresolved referenced path with a NON-empty table
            // fails the stage (never silently omit a sound).
            stage.soundIds = soundIds;
            stage.schemaFiles = catalog.schemaFiles;
            // The cross-pak excludes: every VFS-addressable asset owned
            // by a DECLARED dependency pak is not embedded here — the
            // materials keep their refs, the runtime resolves them
            // through the dependency's mounted backend (pak.h's
            // interop contract: PakBackend serves Texture/Sound blobs
            // by VFS path).
            std::set<std::string> depIds(pak.depends.begin(), pak.depends.end());
            for (const PlanPak& other : plan.paks) {
                if (!depIds.count(other.id))
                    continue;
                for (const PlanAsset& asset : other.assets)
                    if (asset.kind != PlanAssetKind::Geometry)
                        stage.excludeVfs.push_back(asset.path);
            }
        }
        std::error_code mkEc;
        fs::create_directories(fs::path(stage.outPak).parent_path(), mkEc);
        const int rc = adapter.Pak(stage, err);
        if (rc != 0) {
            err = StageFail("Pak", rc, err) + "; a stale bake was refused, or an asset failed — see"
                                              " the stage output above";
            // A failed pak never replaces the last valid one: the stage
            // writes its output only on success (verify on).
            return false;
        }
        if (!fs::is_regular_file(stage.outPak, ec)) {
            err = "[Pak " + pak.id +
                  "] the stage reported success but"
                  " the output is missing: " +
                  stage.outPak;
            return false;
        }
        // ---- OWNERSHIP POLICING (RES-04 at the pack boundary) ----------
        // Verify that no VFS-addressable entry carries a path another pak owns
        // — with the excludes above a dependency-owned path cannot
        // embed, so a hit here is an undeclared cross-pak reference (the
        // author referenced shared content without the depends edge) or
        // a packer regression. Either way the build fails BEFORE
        // publication, never ships a duplicate.
        {
            std::string perr;
            auto reader = tour::PakReader::OpenFile(stage.outPak, perr);
            if (!reader) {
                err = "[Pak " + pak.id + "] policing open failed: " + perr;
                return false;
            }
            for (const tour::PakAssetKind kind : tour::kPakVfsKinds)
                for (const tour::PakTocEntry* e : reader->BlobsOfKind(kind)) {
                    auto ownerIt = vfsOwner.find(e->path);
                    if (ownerIt != vfsOwner.end() && ownerIt->second != pak.id) {
                        err = "[Pak " + pak.id + "] embeds '" + e->path + "' owned by [pak " +
                              ownerIt->second +
                              "] —"
                              " a duplicated/undeclared cross-pak asset"
                              " (add the depends edge or fix the"
                              " ownership)";
                        return false;
                    }
                }
            // Prove the reverse direction too: every byte-addressable
            // catalog claim must exist in its owner. Scene and mesh keys
            // use the cooked scene name and mesh plan, respectively.
            {
                std::vector<tour::PakAssetIdRow> rows;
                for (const auto& bucket : catalog.Buckets()) {
                    for (const CatalogEntry& e : bucket.entries) {
                        if (e.pak != pak.id)
                            continue;
                        tour::PakAssetIdRow row;
                        row.id = e.id;
                        row.kind = bucket.kind;
                        row.path = e.path;
                        if (row.kind == smvk::kCatalogKindScene) {
                            std::vector<smvk::PakSceneInfo> scenes;
                            try {
                                scenes = smvk::ListPakScenes(*reader, &perr);
                            } catch (const std::exception& ex) {
                                err = "[Pak " + pak.id + "] invalid scene " + e.path + ": " +
                                      ex.what();
                                return false;
                            }
                            if (pak.worlds.empty()) {
                                if (scenes.size() != 1 || scenes.front().name.empty()) {
                                    err = "[Pak " + pak.id + "] expected one cooked scene for " +
                                          e.path + ": " + perr;
                                    return false;
                                }
                                row.sceneName = scenes.front().name;
                            } else {
                                const auto it = std::find_if(
                                    pak.worlds.begin(), pak.worlds.end(), [&](const auto& world) {
                                        return world.scene == e.path;
                                    });
                                if (it == pak.worlds.end() ||
                                    !tour::HasIndependentWorlds(*reader) ||
                                    scenes.size() != pak.worlds.size() ||
                                    std::count_if(scenes.begin(), scenes.end(), [&](const auto& s) {
                                        return s.name == it->name;
                                    }) != 1) {
                                    err =
                                        "[Pak " + pak.id + "] missing or ambiguous world " + e.path;
                                    return false;
                                }
                                row.sceneName = it->name;
                            }
                        } else if (row.kind != smvk::kCatalogKindMesh) {
                            tour::PakAssetKind kind;
                            const auto* page =
                                tour::CatalogKindToPakKind(row.kind, kind)
                                    ? reader->Find(kind, smvk::vfs::Normalize(e.path))
                                    : nullptr;
                            if (!page || page->size == 0) {
                                err = "[Pak " + pak.id + "] missing " + e.kind + " payload for '" +
                                      e.path + "'";
                                return false;
                            }
                        }
                        rows.push_back(std::move(row));
                    }
                }
                // Release the positional reader before the append on Windows.
                reader.reset();
                const std::vector<uint8_t> blob = ::tour::WriteAssetIdsBlob(rows);
                std::vector<std::pair<std::string, std::span<const uint8_t>>> append = {
                    {::tour::kPakAssetIdsPath, std::span<const uint8_t>(blob)},
                };
                std::vector<tour::PakAppendInfo> appended;
                std::string aerr;
                if (!tour::AppendPakBlobs(
                        stage.outPak, tour::PakAssetKind::Identity, append, appended, aerr)) {
                    err = "[Pak " + pak.id +
                          "] the identity-table"
                          " append failed: " +
                          aerr;
                    return false;
                }
            }
        }
        BuildPlanReport::Pak rep;
        rep.id = pak.id;
        rep.output.clear(); // filled by the publish pass (content-addressed)
        rep.scene = pak.scene;
        for (const std::string& a : pak.sceneArtifacts)
            if (reimportedFamilies.count(a)) {
                rep.reimported = true;
                break;
            }
        reps.push_back(std::move(rep));
    }

    // Serialize the final immutable-name landings and manifest swap.
    // Staging/cooking stays concurrent; a second publisher fails safely
    // and may retry instead of racing the content-addressed rename.
    struct PublishLock {
        fs::path path;
        ~PublishLock() {
            if (!path.empty()) {
                std::error_code ignore;
                fs::remove(path, ignore);
            }
        }
    } publishLock;
    {
        const fs::path lockPath = publish / ".publish.lock";
        std::error_code lockEc;
        if (!fs::create_directory(lockPath, lockEc)) {
            err = "a publisher is active (or a stale .publish.lock exists): " +
                  lockPath.generic_string();
            return false;
        }
        publishLock.path = lockPath;
    }

    // ---- the publish pass: every staged pak verified + policed, now
    // the content-addressed landings. Each final name is <stem>-<digest>
    // .pak (FNV-1a 64 over the pak bytes): IMMUTABLE by construction —
    // landing one never overwrites an existing file, so a partial
    // failure mid-pass leaves the previous manifest + every pak it
    // references fully intact (the orphans the failed run added are
    // unreferenced immutable files; the next successful build sweeps
    // them). An unchanged rebuild dedups: the final name already
    // exists, the staged copy is dropped, the published mtime never
    // moves.
    std::vector<fs::path> finalPaths; // plan order
    // The content-address digests (plan order — the generated
    // project.h re-stamp reuses them as the pak fingerprints' hashes:
    // the bytes were read exactly once, for the addressing).
    std::vector<std::string> finalDigests;
    {
        for (size_t i = 0; i < plan.paks.size(); ++i) {
            const fs::path& stagedPath = staged.files[i];
            // CRC verification, addressing and collision checks share one
            // read-only mapping, even for packages larger than free RAM.
            std::string verifyErr;
            auto mapped = tour::PakImage::MapFile(stagedPath.generic_string(), verifyErr);
            if (!mapped) {
                err = "[Pak " + plan.paks[i].id + "] mapping failed: " + verifyErr;
                return false;
            }
            const std::span<const uint8_t> image(mapped->data(), mapped->size());
            auto reader = tour::PakReader::Open(image, verifyErr);
            if (!reader || !reader->VerifyAll(verifyErr)) {
                err = "[Pak " + plan.paks[i].id + "] verification failed: " + verifyErr;
                return false;
            }
            const std::string digest = smvk::cache::HashBytes(image.data(), image.size());
            const std::string finalName =
                fs::path(plan.paks[i].output).stem().generic_string() + "-" + digest + ".pak";
            const fs::path finalPath = (publish / finalName).lexically_normal();
            std::error_code renEc;
            const bool reuse = fs::exists(finalPath, renEc);
            if (renEc) {
                err = "cannot inspect published pak: " + finalPath.generic_string();
                return false;
            }
            if (reuse) {
                // A pre-existing content-addressed name is NOT evidence that
                // its bytes are intact: verify before trusting or deduping it.
                std::ifstream prior(finalPath, std::ios::binary);
                // Verify against the staged bytes in bounded blocks; loading
                // a second multi-GiB pak would double peak publish memory.
                bool identical = bool(prior);
                std::array<char, 65536> chunk{};
                for (size_t offset = 0; identical && offset < image.size();) {
                    const size_t length = std::min(chunk.size(), image.size() - offset);
                    prior.read(chunk.data(), std::streamsize(length));
                    identical = size_t(prior.gcount()) == length &&
                                std::memcmp(chunk.data(), image.data() + offset, length) == 0;
                    offset += length;
                }
                // Also reject a same-prefix file with trailing injected bytes.
                if (identical && (prior.peek() != std::char_traits<char>::eof() || prior.bad()))
                    identical = false;
                if (!identical) {
                    err = "published pak filename collision or corrupted bytes: " +
                          finalPath.generic_string();
                    return false;
                }
            }
            // Windows requires releasing mapped views before renaming.
            reader.reset();
            mapped.reset();
            if (reuse) {
                fs::remove(stagedPath, renEc);
            } else {
                fs::rename(stagedPath, finalPath, renEc);
                if (renEc) {
                    err = "the publish rename failed: " + stagedPath.generic_string() + " -> " +
                          finalPath.generic_string() + " (" + renEc.message() + ")";
                    return false;
                }
            }
            finalPaths.push_back(finalPath);
            finalDigests.push_back(digest);
            reps[i].output = finalPath.generic_string();
        }
    }
    // ---- 4) publish the appmanifest (the single-file COMMIT) ----------
    // The manifest names the entry pak + the entry scene's cooked
    // identity + the ordered pak list (mount order = plan order, the
    // CONTENT-ADDRESSED file names). It is written to a STAGED path and
    // ATOMICALLY RENAMED over the final .tapp: the rename is the commit
    // point — every failure above it leaves the previous manifest + the
    // paks it references fully intact (content-addressed paks are
    // immutable adds; a half-published run only leaves unreferenced
    // orphans, swept below on the next success).
    {
        const PlanPak* entryPak = plan.FindPak(plan.entryPak);
        size_t entryIdx = SIZE_MAX;
        for (size_t i = 0; i < plan.paks.size(); ++i)
            if (plan.paks[i].id == plan.entryPak)
                entryIdx = i;
        if (!entryPak || entryIdx == SIZE_MAX || !fs::is_regular_file(finalPaths[entryIdx], ec)) {
            err =
                "the entry pak '" + plan.entryPak + "' did not build (cannot publish the manifest)";
            return false;
        }
        smvk::AppManifest manifest;
        manifest.version = smvk::kAppManifestVersion;
        manifest.entryPak = finalPaths[entryIdx].filename().generic_string();
        for (const fs::path& p : finalPaths)
            manifest.paks.push_back(p.filename().generic_string());
        // Re-open the final, post-append tables exactly as the runtime
        // will. Neither a missing row nor a bad mesh plan may replace a
        // previously working release, even on builds without --header.
        {
            tour::ContentRegistry registry;
            for (const auto& file : manifest.paks) {
                if (!registry.DiscoverPak(file, (publish / file).generic_string(), err))
                    return false;
            }
            const auto* entry = registry.Find(catalog.entryScene);
            if (!entry || entry->pak != manifest.entryPak || entry->sceneName.empty()) {
                err = "the entry scene is missing from its published pak";
                return false;
            }
            manifest.entryScene = entry->sceneName;
            if (registry.RecordFingerprint() != CatalogFingerprintOf(catalog)) {
                err = "published package identities disagree with the generated catalog";
                return false;
            }
        }
        std::string plansText;
        if (!EmitPlansHeader(catalog, publish.generic_string(), plansText, err, &manifest.paks))
            return false;
        std::string manifestName = options.manifestName;
        if (manifestName.empty()) {
            manifestName = fs::path(entryPak->output).stem().generic_string();
        }
        const fs::path manifestPath = (publish / (manifestName + ".tapp")).lexically_normal();
        const fs::path stagedManifest = (stagingDir / (manifestName + ".tapp")).lexically_normal();
        std::string mErr;
        if (!smvk::SaveAppManifest(stagedManifest.generic_string(), manifest, mErr)) {
            err = "the appmanifest publish failed: " + mErr;
            return false;
        }
        // An immutable content-set receipt captures which source plan pak
        // owns each addressed package. The appmanifest remains the ONLY
        // release pointer; this receipt is a verifiable audit sidecar.
        // Land it BEFORE the manifest commit so a committed release never
        // refers to a generation with an absent receipt after a crash.
        std::string manifestBytes;
        {
            std::ifstream input(stagedManifest, std::ios::binary);
            if (!input) {
                err = "cannot read staged appmanifest for receipt";
                return false;
            }
            manifestBytes.assign(std::istreambuf_iterator<char>(input),
                                 std::istreambuf_iterator<char>());
            smvk::AppManifest parsed;
            if (input.bad() || !smvk::LoadAppManifestText(manifestBytes, parsed, err) ||
                parsed.entryPak != manifest.entryPak || parsed.entryScene != manifest.entryScene ||
                parsed.paks != manifest.paks) {
                err = "invalid staged appmanifest: " + err;
                return false;
            }
            const std::string manifestDigest =
                smvk::cache::HashBytes(manifestBytes.data(), manifestBytes.size());
            std::ostringstream receipt;
            receipt << "tourmaline-build-receipt 1\n"
                    << "manifest " << manifestPath.filename().generic_string()
                    << " fnv1a64:" << manifestDigest << "\n";
            for (size_t i = 0; i < plan.paks.size(); ++i)
                receipt << "pak " << plan.paks[i].id << ' '
                        << finalPaths[i].filename().generic_string()
                        << " fnv1a64:" << finalDigests[i] << "\n";
            // Capture logical source-to-package ownership as well as output
            // bytes. Stable content IDs remain in each pak's #ids table;
            // this ledger records the recipe edge that produced the pak.
            for (const PlanPak& pak : plan.paks) {
                if (pak.worlds.empty())
                    receipt << "scene " << std::quoted(pak.id) << ' ' << std::quoted(pak.scene)
                            << "\n";
                for (const auto& world : pak.worlds)
                    receipt << "world " << std::quoted(pak.id) << ' ' << std::quoted(world.name)
                            << ' ' << std::quoted(world.scene) << ' '
                            << std::quoted(world.ddgiPages) << "\n";
                for (const auto& world : pak.worlds)
                    if (!world.rayHulls.empty())
                        receipt << "ray-hulls " << std::quoted(pak.id) << ' '
                                << std::quoted(world.name) << ' ' << std::quoted(world.rayHulls)
                                << "\n";
                for (const std::string& artifact : pak.sceneArtifacts)
                    receipt << "scene-artifact " << std::quoted(pak.id) << ' '
                            << std::quoted(artifact) << "\n";
                for (const PlanAsset& asset : pak.assets)
                    receipt << "input " << std::quoted(pak.id) << ' ' << std::quoted(asset.path)
                            << ' ' << int(asset.kind) << "\n";
            }
            const std::string payload = receipt.str();
            const fs::path stagedReceipt = stagingDir / (manifestName + ".receipt");
            {
                std::ofstream output(stagedReceipt, std::ios::binary | std::ios::trunc);
                output.write(payload.data(), std::streamsize(payload.size()));
                output.close();
                if (!output) {
                    err = "cannot write staged build receipt";
                    return false;
                }
            }
            const fs::path finalReceipt =
                publish / (manifestName + "-" + manifestDigest + ".receipt");
            std::error_code receiptEc;
            if (fs::exists(finalReceipt, receiptEc)) {
                std::ifstream existing(finalReceipt, std::ios::binary);
                const std::string existingBytes((std::istreambuf_iterator<char>(existing)),
                                                std::istreambuf_iterator<char>());
                if (!existing || existingBytes != payload) {
                    err = "existing build receipt is corrupt or collides: " +
                          finalReceipt.generic_string();
                    return false;
                }
                fs::remove(stagedReceipt, receiptEc);
            } else {
                fs::rename(stagedReceipt, finalReceipt, receiptEc);
                if (receiptEc) {
                    err = "cannot publish immutable build receipt: " + receiptEc.message();
                    return false;
                }
            }
        }
        // A requested catalog is part of a successful build. Validate and
        // stage every output before changing any generated file. The .tapp
        // remains the last and only release pointer.
        std::vector<AssetFingerprint> assetPrints;
        if (!CollectAssetFingerprints(project, catalog, assetPrints, err))
            return false;
        for (const auto& asset : assetPrints) {
            const auto key = (projectRoot / asset.path).lexically_normal();
            auto found = inputHashes.find(key);
            if (found == inputHashes.end() || found->second != asset.hash) {
                err = "build input changed during cook: " + asset.path;
                return false;
            }
            inputHashes.erase(found);
        }
        // Remaining dependencies include sidecars, maps and non-catalog
        // bake pages. Recheck them even on builds without a C++ consumer.
        for (const auto& [path, before] : inputHashes) {
            int64_t mtime;
            uint64_t size;
            std::string hash;
            if (!FingerprintFile(path.generic_string(), mtime, size, hash, err) || hash != before) {
                err = "build input changed during cook: " + path.generic_string();
                return false;
            }
        }
        std::vector<ProjectOutput> outputs;
        if (!options.projectHeaderPath.empty()) {
            std::vector<PakFingerprint> pakPrints;
            for (size_t i = 0; i < finalPaths.size(); ++i) {
                PakFingerprint f;
                f.file = manifest.paks[i];
                f.hash = "fnv1a64:" + finalDigests[i];
                if (!StatFile(finalPaths[i].generic_string(), f.mtime, f.size, err) ||
                    f.mtime < 0) {
                    err = "cannot stat published package: " + f.file + " " + err;
                    return false;
                }
                f.state = "verified";
                f.owner = plan.paks[i].id;
                f.inputs = catalog.cookInputs.at(f.owner);
                pakPrints.push_back(std::move(f));
            }
            std::string text;
            GenerationStamp stamp;
            bool changed = false;
            ComposeProjectHeader(catalog,
                                 assetPrints,
                                 pakPrints,
                                 options.projectHeaderPath,
                                 false,
                                 text,
                                 stamp,
                                 changed);
            const auto dir = fs::path(options.projectHeaderPath).parent_path();
            outputs.push_back({options.projectHeaderPath, std::move(text)});
            outputs.push_back(
                {(dir / "project_c.h").generic_string(), EmitProjectCHeader(catalog, stamp)});
            outputs.push_back({(dir / "project_plans.h").generic_string(), std::move(plansText)});
        }
        outputs.push_back({manifestPath.generic_string(), std::move(manifestBytes)});
        if (!PublishProjectFiles(outputs, err))
            return false;
        out.paks = std::move(reps);
        out.manifest = manifestPath.generic_string();
        // ---- the stale-generation sweep (only AFTER the commit) ------
        // Remove unreferenced <stem>.pak / <stem>-<digest>.pak files for
        // OUR stems: the previous generation's paks (content-addressed
        // or pre-content-addressing plain names) plus any orphans a
        // failed run left. Nothing referenced by the live manifest is
        // ever touched.
        {
            std::set<std::string> referenced(manifest.paks.begin(), manifest.paks.end());
            // Preserve content still referenced by OTHER published manifests
            // in this directory. An invalid manifest disables garbage
            // collection rather than risking deletion of a live pak.
            bool sweepSafe = true;
            std::error_code manifestIterEc;
            for (const fs::directory_entry& entry :
                 fs::directory_iterator(publish, manifestIterEc)) {
                if (manifestIterEc) {
                    sweepSafe = false;
                    break;
                }
                if (entry.path().extension() != ".tapp")
                    continue;
                smvk::AppManifest other;
                std::string loadError;
                if (!smvk::LoadAppManifest(entry.path().generic_string(), other, loadError)) {
                    sweepSafe = false;
                    break;
                }
                referenced.insert(other.paks.begin(), other.paks.end());
            }
            if (manifestIterEc)
                sweepSafe = false;
            // Another build may be cooking against this publish directory.
            // Its forthcoming manifest is not visible yet: do not collect
            // any immutable packages while its staging directory exists.
            std::error_code activeEc;
            for (const fs::directory_entry& pending :
                 fs::directory_iterator(stagingRoot, activeEc)) {
                if (activeEc) {
                    sweepSafe = false;
                    break;
                }
                if (pending.path() != stagingDir) {
                    sweepSafe = false;
                    break;
                }
            }
            if (activeEc)
                sweepSafe = false;
            const auto isHex16 = [](const std::string& s) {
                if (s.size() != 16)
                    return false;
                for (char c : s)
                    if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f'))
                        return false;
                return true;
            };
            std::vector<fs::path> stale;
            for (const fs::directory_entry& e : fs::directory_iterator(publish, ec)) {
                if (!e.is_regular_file(ec))
                    continue;
                const std::string name = e.path().filename().generic_string();
                for (const PlanPak& pak : plan.paks) {
                    const std::string stem = fs::path(pak.output).stem().generic_string();
                    const bool plain = name == stem + ".pak";
                    const bool addressed =
                        name.size() > stem.size() + 17 && name.compare(0, stem.size(), stem) == 0 &&
                        name[stem.size()] == '-' && name.compare(name.size() - 4, 4, ".pak") == 0 &&
                        isHex16(name.substr(stem.size() + 1, name.size() - stem.size() - 5));
                    if ((plain || addressed) && sweepSafe && !referenced.count(name))
                        stale.push_back(e.path());
                }
            }
            for (const fs::path& p : stale) {
                std::error_code rmEc;
                fs::remove(p, rmEc); // best-effort: swept again next run
            }
            if (!stale.empty())
                std::printf("[build] swept %zu stale pak(s) from the"
                            " previous generation\n",
                            stale.size());
        }
        std::printf("[build] published appmanifest: %s (entry %s:%s,"
                    " %zu pak(s))\n",
                    out.manifest.c_str(),
                    manifest.entryPak.c_str(),
                    manifest.entryScene.c_str(),
                    manifest.paks.size());
    }
    return true;
}

bool BuildProject(const Project& project,
                  const BuildOptions& options,
                  BuildReport& out,
                  std::string& err) {
    err.clear();
    out = BuildReport{};
    if (!project.Valid()) {
        err = "invalid project (open/init first)";
        return false;
    }
    if (options.outputPak.empty()) {
        err = "--output <pak> is required";
        return false;
    }
    std::error_code ec;

    // ---- 1) resolve the scene tour ---------------------------------------
    fs::path tourAbs;
    if (!options.scene.empty()) {
        tourAbs = fs::path(project.root) / fs::path(options.scene);
        if (!fs::is_regular_file(tourAbs, ec)) {
            // A relative-to-CWD escape hatch (absolute or as-given).
            tourAbs = fs::path(options.scene);
            if (!fs::is_regular_file(tourAbs, ec)) {
                err = "scene tour not found: " + options.scene;
                return false;
            }
        }
    } else {
        const fs::path scenes = fs::path(project.root) / "content" / "scenes";
        std::set<fs::path> tours;
        if (fs::is_directory(scenes, ec))
            for (const fs::directory_entry& e : fs::directory_iterator(scenes, ec))
                if (e.is_regular_file(ec) && e.path().extension() == ".tour")
                    tours.insert(e.path());
        if (tours.size() != 1) {
            std::ostringstream os;
            os << "expected exactly one scene tour under content/scenes (" << tours.size()
               << " found";
            for (const fs::path& t : tours)
                os << "; '" << t.filename().generic_string() << "'";
            os << ") — pass --scene <tour>";
            err = os.str();
            return false;
        }
        tourAbs = *tours.begin();
    }
    out.scene = project.RelativeTo(tourAbs.generic_string());
    if (out.scene.empty())
        out.scene = tourAbs.lexically_normal().generic_string();

    // ---- 2) the tour's imported .geometry (root reference #0) ----------
    tour::Doc doc;
    std::string tLoadErr;
    std::vector<std::string> tWarn;
    if (!tour::LoadTour(tourAbs.generic_string(), doc, tLoadErr, &tWarn)) {
        err = "tour load failed: " + tLoadErr;
        return false;
    }
    if (doc.references.empty()) {
        err = "the scene tour has no root reference (nothing to build)";
        return false;
    }
    const std::string refSource = doc.references[0].source;
    // The reference must be PROJECT-RELATIVE (the canonical form — an
    // absolute path both escapes the project and breaks the mesh-URI
    // machinery the pak serializer reads: NormalizeAssetUri rejects
    // drive-letter absolutes, silently dropping the LOD chains +
    // meshlet registrations).
    if (fs::path(refSource).is_absolute()) {
        err = "the tour's root reference must be project-relative: '" + refSource +
              "' (absolute references break mesh URI"
              " registration — re-point it at the project's imported"
              " .geometry)";
        return false;
    }
    const fs::path projectRoot(project.root);
    const fs::path artifactAbs = projectRoot / fs::path(refSource);
    if (!fs::is_regular_file(artifactAbs, ec)) {
        // A partitioned family ships <stem>_partN.geometry instead of the
        // single <stem>.geometry (the manifest records the parts). Accept it
        // — the cook resolves the parts through the manifest.
        if (smvk::assets::PartitionedPartFiles(artifactAbs).empty()) {
            err = "the tour's referenced artifact is missing: '" + refSource +
                  "' (import the source first: Project.exe import --project " + project.root +
                  " --source <model .gltf/.glb/.obj>)";
            return false;
        }
    }
    out.artifact = refSource;

    // ---- 3) import freshness (reimport stale; unchanged = no-op) --------
    // The source (a mesh source format — .gltf/.glb/.obj) beside the
    // imported artifact (same stem, same directory — the project's
    // copy-in convention).
    for (const char* ext : {".gltf", ".glb", ".obj"}) {
        const fs::path srcAbs = fs::path(artifactAbs).replace_extension(ext);
        if (!fs::is_regular_file(srcAbs, ec))
            continue;
        if (smvk::assets::MeshArtifactStale(srcAbs, GeometryImportSettings{})) {
            ImportRequest req;
            req.project = project;
            // Prefer the EXTERNAL original when it still exists (external
            // edits flow in through the normal import); the project copy
            // stands alone otherwise.
            req.source = srcAbs;
            req.settings = GeometryImportSettings{}; // the stored settings
            ImportResult result;
            std::string iErr;
            if (!ImportProjectAsset(req, result, iErr)) {
                err = "reimport failed: " + iErr;
                return false;
            }
            out.reimported = result.derived;
            if (out.reimported)
                std::printf("[build] reimported: %s\n", result.geometry.generic_string().c_str());
        }
        break; // one family per artifact
    }

    // ---- 4) Cook (scene-dependent bakes) ---------------------------------
    const BuildSettings settings = LoadBuildSettings(project);
    {
        const std::vector<std::string> a = {
            project.root,
            "--tour",
            tourAbs.generic_string(),
            "--cubemap",
            settings.cubemap ? "on" : "off",
            "--lightmap",
            settings.lightmap ? "on" : "off",
        };
        const int rc = RunStage(StageExe("Cook").c_str(), a, err);
        if (rc != 0) {
            err = err.empty() ? ("the Cook stage failed (exit " + std::to_string(rc) + ")")
                              : ("the Cook stage failed: " + err);
            return false;
        }
    }

    // ---- 5) GiBaker (the authored GI volumes only) -----------------------
    // Gated by the `gi` setting, matching the recipe pipeline's `bake gi`
    // (default OFF). The volume-only pass refreshes authored/convex volumes
    // the Cook's in-process bake did not already stamp fresh; a project
    // without authored volumes skips it outright (no world rebuild).
    if (settings.gi) {
        // The legacy .sggi world bake is RETIRED from the schedule (stage
        // 2 of the octree retirement): NO --out, no
        // --max-probes — a bare run is GI-VOLUME-ONLY (the
        // world bake is gated on the explicit --out; see GiBaker's
        // outExplicit contract). The runtime's ambient rides the baked
        // .givolume set + the sky IBL fallback (stage 1 stopped loading
        // the octree); the volume-only GiBaker pass refreshes any
        // authored/convex volumes the Cook's in-process bake did not
        // already stamp fresh. Old projects keep their existing .sggi
        // files untouched — nothing reads them at runtime anymore (the
        // pak's world-field gate no-ops without a giWorldSource record,
        // which only a --out bake ever wrote).
        const std::vector<std::string> a = {
            "--content-dir",
            project.root,
            "--tour",
            tourAbs.generic_string(),
        };
        const int rc = RunStage(StageExe("GiBaker").c_str(), a, err);
        if (rc != 0) {
            err = err.empty() ? ("the GiBaker stage failed (exit " + std::to_string(rc) + ")")
                              : ("the GiBaker stage failed: " + err);
            return false;
        }
    }

    // ---- 6) Pak (assembly + the bake-freshness gate + verify) ------------
    fs::path outPak(options.outputPak);
    if (outPak.is_relative())
        outPak = projectRoot / outPak;
    {
        std::error_code mkEc;
        fs::create_directories(outPak.parent_path(), mkEc);
        std::vector<std::string> a = {
            project.root,
            refSource,
            "--tour",
            tourAbs.generic_string(),
            "--out-pak",
            outPak.generic_string(),
            "--verify",
            "on",
        };
        std::vector<NodeSchema> schemas;
        std::vector<std::string> schemaFiles;
        if (!CollectNodeSchemas(project.root, schemas, err, &schemaFiles))
            return false;
        for (const auto& file : schemaFiles)
            a.insert(a.end(), {"--schema", file});
        const int rc = RunStage(StageExe("Pak").c_str(), a, err);
        if (rc != 0) {
            err = err.empty() ? ("the Pak stage failed (exit " + std::to_string(rc) +
                                 "; a stale bake was refused, or an asset failed"
                                 " — see the stage output above)")
                              : ("the Pak stage failed: " + err);
            // A failed build never replaces the last valid pak: the pak
            // stage writes its output only on success (verify on), so
            // an existing output from a prior build stands.
            return false;
        }
    }
    if (!fs::is_regular_file(outPak, ec)) {
        err =
            "the Pak stage reported success but the output is missing: " + outPak.generic_string();
        return false;
    }
    out.pak = outPak.lexically_normal().generic_string();
    return true;
}

} // namespace smvk::project
