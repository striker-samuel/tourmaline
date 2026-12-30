// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// project_e2e_tests: THE BUNDLED-PROJECT ACCEPTANCE GATE (CPU-only).
//
// The gap this test closes: nothing else in the suite builds the
// CHECKED-IN sample content end to end. test_project_pipeline's
// executor battery cooks SYNTHETIC fixtures; pak_host forges paks by
// hand. This test drives the real contributor flow over
// samples/04_project_game's checked-in sources:
//
//   1. COPY the sample project tree to a temp dir (a project dir is
//      SELF-CONTAINED — the copy IS the deployment test's subject).
//   2. COOK + PUBLISH via the real CLI: `Project.exe build --project
//      <copy> --recipe game.tourrecipe --publish <dir>` — the same
//      command the docs teach. The subprocess form is deliberate: the
//      stage adapter spawns the real Cook/GiBaker/Pak tools, exactly
//      what a contributor's machine runs.
//   3. VERIFY THE PUBLISHED PACKAGES (DeployCheck's contract, in
//      process): every manifest-listed pak exists, opens
//      (magic/CRC), passes the EXPLICIT full verify, and its
//      content-addressed name matches its actual bytes; an engine
//      shader source exists.
//   4. PROVE THE RUNTIME DEPLOYMENT IS USABLE (the launch contract,
//      headless): the pre-cook project.h identities and owners match
//      the published #ids rows, every VFS asset serves its bytes
//      through its pak (the sound byte-compares against the checked-in
//      source), and the scene row resolves + LOADS through the public
//      clusterLoader seam (the GPU deserialize stays a dev-side
//      launch; every cooked project launch exercises it).
//
// What stays OUT (deliberate): compiling GameProject.exe — the samples
// tree is built by every top-level configure (ci.yml's build
// verification + the tests workflow both compile it), and launching a
// graphics host needs a GPU (see the five CI-excluded window tests +
// the dev-side golden runs, tools/golden_capture.py).

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "DeployCheck.h"
#include "PackagedSettings.h"
#include "ProjectRuntime.h"
#include "ProjectScenes.h"

#include <Engine/App/world.h>
#include <Engine/App/world_page.h>
#include <Engine/Asset/appmanifest.h>
#include <Engine/Asset/cluster_serializer.h>
#include <Engine/Asset/content_registry.h>
#include <Engine/Asset/pak.h>
#include <Engine/Scene/node_schema.h>
#include <Engine/Scene/scene.h>
#include <Engine/Vfs/vfs.h>
#include <project_pipeline/project_catalog.h>

namespace {

namespace fs = std::filesystem;

int g_failures = 0;
int g_checks = 0;

const char* g_argv0 = "";

void Check(bool cond, const char* name) {
    ++g_checks;
    if (cond) {
        std::cout << "PASS " << name << "\n";
    } else {
        ++g_failures;
        std::cout << "FAIL " << name << "\n";
    }
}

// Prefer the source checkout. When __FILE__ is relative, walk up
// from the test executable. CTest can launch from any directory.
fs::path FindRepoRoot() {
    // A Ninja build can live outside the checkout, even on another drive.
    const auto checkout = fs::path(__FILE__).parent_path().parent_path();
    if (checkout.is_absolute() &&
        fs::is_regular_file(checkout / "samples/04_project_game/project/project.tourproj"))
        return checkout;
    fs::path dir = fs::path(g_argv0).parent_path();
    for (int i = 0; i < 10; ++i) {
        const fs::path probe = dir / "samples/04_project_game/project/project.tourproj";
        std::error_code ec;
        if (fs::exists(probe, ec)) {
            return dir;
        }
        fs::path parent = dir.parent_path();
        if (parent == dir) {
            break;
        }
        dir = std::move(parent);
    }
    return {};
}

std::vector<uint8_t> ReadFileBytes(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) {
        return {};
    }
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)),
                                std::istreambuf_iterator<char>());
}

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

// Run the CLI tool with stdout+stderr captured to `log`, WITHOUT the
// cmd.exe quoting minefield (std::system's leading-quote stripping
// mangles "C:\path with spaces\tool.exe" ... commands). Returns the
// process exit code (-1 on a launch failure, err filled).
int RunToolCapture(const fs::path& exe,
                   const std::string& args,
                   const fs::path& log,
                   std::string& err) {
    const fs::path logAbs = fs::absolute(log);
    HANDLE out = CreateFileW(logAbs.wstring().c_str(),
                             GENERIC_WRITE,
                             0,
                             nullptr,
                             CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL,
                             nullptr);
    if (out == INVALID_HANDLE_VALUE) {
        err = "CreateFileW(log) failed";
        return -1;
    }
    SetHandleInformation(out, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = out;
    si.hStdError = out;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    // lpCommandLine: quoted exe + args exactly as typed (no shell
    // reinterpretation — the whole reason this exists).
    std::wstring cmd = L"\"" + exe.wstring() + L"\" " + std::wstring(args.begin(), args.end());
    if (!CreateProcessW(
            nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(out);
        err = "CreateProcessW failed";
        return -1;
    }
    CloseHandle(out); // the child holds its inherited copy
    WaitForSingleObject(pi.hProcess, 15 * 60 * 1000);
    DWORD code = static_cast<DWORD>(-1);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return int(code);
}
#else
#include <sys/wait.h>

// POSIX: /bin/sh handles the quoting correctly, so the plain system()
// capture form is fine (the command is fully quoted; output redirects
// to the log).
int RunToolCapture(const fs::path& exe,
                   const std::string& args,
                   const fs::path& log,
                   std::string& err) {
    const std::string cmd =
        "\"" + exe.string() + "\" " + args + " > \"" + fs::absolute(log).string() + "\" 2>&1";
    const int rc = std::system(cmd.c_str());
    if (rc == -1) {
        err = "system() failed";
        return -1;
    }
    return WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
}
#endif

} // namespace

int main(int argc, char** argv) {
    if (argc > 0) {
        g_argv0 = argv[0];
    }

    // ---- 0) locate the checked-in sample + the CLI tool beside us ----
    const fs::path root = FindRepoRoot();
    Check(!root.empty(), "e2e.repo-root-found");
    const fs::path sample = root / "samples/04_project_game/project";
    Check(fs::exists(sample / "project.tourproj"), "e2e.sample-present");
#ifdef _WIN32
    const char* kProjectTool = "Project.exe";
#else
    const char* kProjectTool = "Project";
#endif
    const fs::path projectExe = fs::path(g_argv0).parent_path() / kProjectTool;
    Check(fs::exists(projectExe), "e2e.project-tool-built");
    if (root.empty() || !fs::exists(sample / "project.tourproj") || !fs::exists(projectExe)) {
        std::cout << "checks=" << g_checks << " failures=" << g_failures << "\n";
        return g_failures ? 1 : 0;
    }

    // ---- 1) the self-contained copy (the deployment subject) --------
    const fs::path tmp = fs::temp_directory_path() / "tourmaline_e2e";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);
    // Exercise the standalone build in a project with no local imports,
    // database, generated headers or prior ids pass. Include spaces in paths.
    {
        const auto clean = tmp / "clean checkout";
        for (const auto* rel : {"project.tourproj",
                                "game.tourrecipe",
                                "content/scenes/game.tour",
                                "content/models/game/game.gltf",
                                "content/models/game/game.bin",
                                "content/models/game/shared/stone.png",
                                "content/audio/bells.wav",
                                "content/audio/forest.audiograph"}) {
            fs::create_directories((clean / rel).parent_path());
            fs::copy_file(sample / rel, clean / rel);
        }
        const auto scene = clean / "content/scenes/game.tour";
        const auto before = ReadFileBytes(scene);
        const auto header = clean / "project.h";
        const auto release = clean / "build/game.tapp";
        const auto args = " --project \"" + clean.string() +
                          "\" --recipe game.tourrecipe --header \"" + header.string() + "\"";
        const auto logPath = tmp / "clean.log";
        const auto run = [&](const std::string& command) {
            std::string why;
            return RunToolCapture(projectExe, command, logPath, why);
        };
        Check(run("build" + args) == 0 && fs::is_regular_file(release) &&
                  fs::is_regular_file(clean / "content/models/game/game.geometry"),
              "e2e.raw-build-without-ids");
        Check(!before.empty() && ReadFileBytes(scene) == before,
              "e2e.cook-preserves-authored-scene");
        const auto prior = ReadFileBytes(header);
        const auto cPrior = ReadFileBytes(clean / "project_c.h");
        const auto planPrior = ReadFileBytes(clean / "project_plans.h");
        const auto unchanged = [&] {
            return !prior.empty() && !cPrior.empty() && !planPrior.empty() &&
                   ReadFileBytes(header) == prior &&
                   ReadFileBytes(clean / "project_c.h") == cPrior &&
                   ReadFileBytes(clean / "project_plans.h") == planPrior;
        };
        const auto geometry = clean / "content/models/game/game.geometry";
        if (fs::exists(geometry)) {
            const auto time = fs::last_write_time(geometry);
            Check(run("build" + args) == 0 && fs::last_write_time(geometry) == time &&
                      run("ids" + args) == 0 && unchanged(),
                  "e2e.identical-recook-keeps-geometry-and-headers");
        }
        const auto lock = clean / ".tourmaline/.build.lock";
        fs::create_directory(lock);
        Check(run("ids" + args + " --stamp") == 1 && unchanged() && fs::exists(lock),
              "e2e.ids-honors-build-lock");
        fs::remove(lock);
        const auto deps = clean / "missing/subdir/game.d";
        Check(run("ids" + args + " --stamp --deps \"" + deps.string() + "\"") == 1 && unchanged(),
              "e2e.bad-depfile-preserves-catalog");
        const auto db = clean / ".tourmaline/assets.db";
        const auto dbBefore = ReadFileBytes(db);
        Check(run("explain" + args + " --id content/audio/bells.wav") == 0,
              "e2e.explain-project-relative-recipe");
        const auto extra = clean / "content/new.shape";
        std::ofstream(extra) << "shape 1\nkind box\n";
        std::ofstream(clean / "game.tourrecipe", std::ios::app) << "\ninclude content/new.shape\n";
        Check(run("explain" + args + " --id content/new.shape") == 1 &&
                  !fs::exists(clean / "content/new.shape.meta") && !dbBefore.empty() &&
                  ReadFileBytes(db) == dbBefore && unchanged(),
              "e2e.explain-never-mints-or-reconciles");
#ifdef _WIN32
        // Block only the final rename. Preparation can read the prior
        // manifest, so all three headers have been installed at failure.
        const auto published = ReadFileBytes(release);
        HANDLE hold = CreateFileW(release.c_str(),
                                  GENERIC_READ,
                                  FILE_SHARE_READ,
                                  nullptr,
                                  OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL,
                                  nullptr);
        Check(hold != INVALID_HANDLE_VALUE, "e2e.hold-release-open");
        if (hold != INVALID_HANDLE_VALUE) {
            const int rc = run("build" + args);
            CloseHandle(hold);
            const auto log = ReadFileBytes(logPath);
            const std::string diagnostic(log.begin(), log.end());
            Check(rc == 1 && diagnostic.find("cannot commit project output") != std::string::npos &&
                      diagnostic.find("game.tapp") != std::string::npos &&
                      ReadFileBytes(release) == published && unchanged(),
                  "e2e.final-rename-restores-all-headers");
            Check(run("build" + args) == 0 && ReadFileBytes(release) != published && !unchanged(),
                  "e2e.retry-after-locked-release");
        }
#endif

        // An independent world, a typed map node and a skybox. No loose
        // mounts: the same identity must work before and after adoption.
        const auto recipe = [&](const std::string& world) {
            std::ofstream(clean / "game.tourrecipe")
                << "recipe 1\nentry content/scenes/game.tour\nbake gi off\nbake cubemaps off\n"
                   "[pak game]\noutput game.pak\nworld "
                << world
                << " content/scenes/game.tour\n"
                   "include content/blue.skybox\ninclude content/settings.ini\n";
        };
        recipe("Red");
        const auto sky = clean / "content/blue.skybox";
        const auto settings = clean / "content/settings.ini";
        const auto schema = clean / "content/maps.nodeschema";
        std::ofstream(sky) << R"({"skyColor":[0,0,1]})";
        const auto writeSettings = [&](const std::string& active) {
            std::ifstream input(root / "config/settings.ini");
            std::ofstream output(settings);
            std::string line;
            while (std::getline(input, line))
                output << (line.starts_with("active = ") ? "active = " + active : line) << "\n";
        };
        writeSettings("Balanced");
        std::ofstream(schema) << "schema Ecotope 46106\nattr index f32\n";
        std::ofstream(scene)
            << "reference -root -n 0 -source \"content/models/game/game.geometry\" -name "
               "\"ROOT\";\n"
               "createTransform -root -name \"Box\" -t 0 0 0 0 0 0 -s 1 1 1;\n"
               "setSchema -ref 0 -at 46106 -t 2;\n"
               "editorSet -k \"env.default.skyboxUri\" -v \"content/blue.skybox\";\n";
        const int worldBuild = run("build" + args);
        if (worldBuild != 0)
            std::cerr << std::ifstream(logPath).rdbuf();
        Check(worldBuild == 0, "e2e.world-schema-build");
        {
            std::string err;
            auto session = app::ProjectRuntime::Load(release.string(), err);
            Check(session.has_value(), "e2e.world-session");
            if (session) {
                const auto reads = [&] {
                    const auto source = ReadFileBytes(sky);
                    for (const auto& row : session->Registry().Records())
                        if (row.kind == smvk::kCatalogKindSkybox)
                            return !source.empty() && session->ReadAsset(row.id, err) == source &&
                                   session->ReadAssetByPath(row.kind, row.path, err) == source &&
                                   session->ReadAssetPath(row.path, err) == source;
                    return false;
                };
                Check(reads(), "e2e.skybox-pager");
                auto backend = session->OpenPak(session->ManifestPakName(0), err);
                Check(backend && reads(), "e2e.skybox-adopted");
                if (backend) {
                    const auto& reader = backend->Reader();
                    const auto* reg =
                        reader.Find(tour::PakAssetKind::Schema, smvk::kPakSchemaRegistryPath);
                    std::vector<smvk::NodeSchema> layouts;
                    Check(reg &&
                              smvk::ParseSchemaRegistryBlob(reader.Payload(*reg), layouts, err) &&
                              layouts.size() == 1 && layouts[0].id == 46106,
                          "e2e.map-schema-layout");
                    const auto entries = reader.BlobsOfKind(tour::PakAssetKind::Scene);
                    tour::TransformHierarchy hierarchy;
                    std::string name;
                    float value = 0;
                    if (entries.size() == 1 &&
                        smvk::ParseSceneBlob(
                            reader.Payload(*entries[0]), hierarchy, name, nullptr, err) &&
                        hierarchy.tables.schemaAssocs.size() == 1) {
                        const auto& row = hierarchy.tables.schemaAssocs[0];
                        if (row.schemaId == 46106 && row.values.size() >= sizeof(value))
                            std::memcpy(&value, row.values.data(), sizeof(value));
                    }
                    Check(value == 2.f, "e2e.map-schema-value");
                }
            }
        }
        const auto depfile = clean / "game.d";
        const auto ids = "ids" + args + " --pak-dir \"" + (clean / "build").string() +
                         "\" --deps \"" + depfile.string() + "\"";
        const auto contains = [](const fs::path& file, const char* text) {
            const auto bytes = ReadFileBytes(file);
            return std::string(bytes.begin(), bytes.end()).find(text) != std::string::npos;
        };
        const auto stale = [&] {
            return run(ids) == 0 && contains(header, "state=stale") && run(ids) == 0 &&
                   contains(header, "state=stale");
        };
        Check(run(ids) == 0 && contains(header, "state=verified") &&
                  contains(depfile, "settings.ini") && contains(depfile, "maps.nodeschema"),
              "e2e.non-catalog-dependencies");
        writeSettings("Performance");
        Check(stale(), "e2e.settings-edit-stays-stale");
        Check(run("build" + args) == 0 && contains(header, "state=verified"),
              "e2e.settings-recook");
        recipe("Maroon");
        Check(stale(), "e2e.rename-stays-stale");
        Check(run("build" + args) == 0 && contains(header, "state=verified"), "e2e.rename-recook");
        std::ofstream(clean / "game.tourrecipe")
            << "recipe 1\nentry content/scenes/game.tour\nbake gi off\nbake cubemaps off\n"
               "[pak game]\noutput game.pak\nscene content/scenes/game.tour\n"
               "include content/blue.skybox\n[pak defaults]\noutput defaults.pak\n"
               "include content/settings.ini\n";
        Check(run("build" + args) == 0 && run(ids) == 0 && !contains(header, "state=missing") &&
                  !contains(header, "state=stale"),
              "e2e.scene-schema-and-settings-only-package");
        writeSettings("Balanced");
        Check(stale() && contains(header, "state=verified") && !contains(header, "state=missing"),
              "e2e.settings-only-package-stale-in-isolation");
        Check(run("build" + args) == 0, "e2e.settings-only-recook");
        std::ofstream(schema) << "schema Ecotope 46106\nattr index vec3\n";
        Check(stale() && run("build" + args) == 1, "e2e.schema-mismatched-layout");
    }
    const fs::path proj = tmp / "project";
    fs::copy(sample, proj, fs::copy_options::recursive, ec);
    Check(!ec, "e2e.sample-copied");
    std::ofstream(proj / "content/settings.ini")
        << "[settings]\ngi_cycle=Packed\n[gi.Packed]\nsource=pages\n";
    std::ofstream(proj / "game.tourrecipe", std::ios::app) << "\ninclude content/settings.ini\n";
    const fs::path publish = tmp / "publish";

    // A clean checkout contains raw glTF. Follow the same import and
    // catalog step as GameProject_paks before resolving the .geometry.
    {
        const std::string args = "ids --project \"" + proj.string() + "\" --recipe \"" +
                                 (proj / "game.tourrecipe").string() + "\"";
        std::string sysErr;
        const int rc = RunToolCapture(projectExe, args, tmp / "ids.log", sysErr);
        Check(rc == 0, "e2e.ids-imports-sample");
        if (rc) {
            std::ifstream log(tmp / "ids.log");
            std::cout << sysErr << "\n" << log.rdbuf();
            return 1;
        }
    }

    smvk::project::HeaderMetadata meta;
    std::string readErr;
    Check(smvk::project::ReadProjectHeaderMetadata(
              (proj / "project.h").generic_string(), meta, readErr) &&
              meta.present && !meta.assets.empty(),
          "e2e.pre-cook-catalog-present");

    // ---- 2) the CONTRIBUTOR build: Project.exe build -----------------
    // (the real CLI + the same subprocess stage adapter a contributor's
    // machine runs — Cook/GiBaker/Pak spawn from the tool's own dir;
    // stdout lands in the log so a failure carries the tool's own
    // diagnostics into the ctest output.)
    const fs::path buildLog = tmp / "build.log";
    {
        const std::string args = "build --project \"" + proj.string() + "\" --recipe \"" +
                                 (proj / "game.tourrecipe").string() + "\" --publish \"" +
                                 publish.string() + "\" --manifest-name game --header \"" +
                                 (proj / "project.h").string() + "\"";
        std::string sysErr;
        const int rc = RunToolCapture(projectExe, args, buildLog, sysErr);
        Check(rc == 0, "e2e.build-exit-clean");
        if (rc != 0) {
            std::cout << "  build rc=" << rc;
            if (!sysErr.empty()) {
                std::cout << " (" << sysErr << ")";
            }
            std::cout << "\n";
        }
    }
    {
        // Echo the log tail regardless (the diagnostics ARE the value
        // when this leg fails).
        std::ifstream f(buildLog);
        std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        const size_t tail = text.size() > 2000 ? text.size() - 2000 : 0;
        std::cout << "[build.log tail]\n" << text.substr(tail) << "[/build.log tail]\n";
    }

    // The published products: the .tapp manifest + the content-addressed
    // paks (<stem>-<fnv1a64>.pak — a digest in the name proves the
    // publish actually policed bytes, not just wrote files).
    std::vector<fs::path> paks;
    for (const auto& e : fs::directory_iterator(publish, ec)) {
        if (e.path().extension() == ".pak") {
            paks.push_back(e.path());
        }
    }
    std::sort(paks.begin(), paks.end());
    Check(paks.size() >= 2, "e2e.published-pak-count"); // game + shared
    int addressed = 0;
    for (const fs::path& p : paks) {
        const std::string stem = p.stem().string();
        // <stem>-<16 hex>: a dash + a 16-hex digest tail.
        const size_t dash = stem.rfind('-');
        if (dash != std::string::npos && stem.size() - dash - 1 == 16) {
            bool hex = true;
            for (size_t i = dash + 1; i < stem.size(); ++i) {
                const char c = stem[i];
                if (!std::isxdigit(static_cast<unsigned char>(c))) {
                    hex = false;
                    break;
                }
            }
            if (hex) {
                ++addressed;
            }
        }
    }
    Check(addressed == int(paks.size()) && !paks.empty(), "e2e.paks-content-addressed");
    const fs::path tapp = publish / "game.tapp";
    Check(fs::exists(tapp), "e2e.manifest-published");

    // ---- 3) the DEPLOYMENT VALIDATION GATE (DeployCheck, headless) --
    smvk::AppManifest manifest;
    std::string err;
    Check(smvk::LoadAppManifest(tapp.string(), manifest, err) && err.empty(),
          "e2e.manifest-parses");
    if (!err.empty()) {
        std::cout << "  manifest err: " << err << "\n";
    }
    Check(!manifest.paks.empty() && !manifest.entryPak.empty(), "e2e.manifest-has-entry");
    bool entryListed = false;
    for (const std::string& p : manifest.paks) {
        if (p == manifest.entryPak) {
            entryListed = true;
        }
    }
    Check(entryListed, "e2e.entry-pak-listed");
    int validated = 0;
    for (const std::string& pak : manifest.paks) {
        std::string vErr;
        if (app::ValidatePakFile((publish / pak).string(), vErr)) {
            ++validated;
        } else {
            std::cout << "  pak " << pak << ": " << vErr << "\n";
        }
    }
    Check(!manifest.paks.empty() && validated == int(manifest.paks.size()),
          "e2e.deploycheck-paks-valid");
    {
        std::string sErr;
        Check(app::ValidateEngineShaderSource(sErr) && sErr.empty(),
              "e2e.deploycheck-shader-source");
        if (!sErr.empty()) {
            std::cout << "  shader source err: " << sErr << "\n";
        }
    }

    // ---- 4) the RUNTIME half (the launch contract, GPU-less) ---------
    auto rtOpt = app::ProjectRuntime::Load(tapp.string(), err);
    if (!rtOpt && !err.empty())
        std::cout << "  (Load err: " << err << ")\n";
    Check(bool(rtOpt) && err.empty(), "e2e.runtime-loads-manifest");
    if (!rtOpt) {
        std::cout << "checks=" << g_checks << " failures=" << g_failures << "\n";
        return 1;
    }
    app::ProjectRuntime& rt = *rtOpt;
    fs::rename(proj / "content/settings.ini", tmp / "saved.ini", ec);
    Check(!ec, "e2e.hide-loose-settings");
    const auto settings = app::LoadSessionSettings(rt.Registry(), true);
    Check(settings.giCycle == std::vector<std::string>{"Packed"} &&
              settings.gi.contains("Packed") &&
              settings.gi.at("Packed").source == tour::SettingsRegistry::GiSource::Pages &&
              settings.source.starts_with("pak:") && settings.digest.starts_with("fnv1a64:"),
          "e2e.pak-only-settings");
    Check(!rt.Registry().Records().empty() && !rt.Manifest().paks.empty(),
          "e2e.release-pointer-loads-records");

    // Check the independently generated pre-cook inventory. The separate
    // catalog fixture compiles the headers and exercises the runtime gates.
    {
        Check(meta.assets.size() == rt.Registry().RecordCount(), "e2e.pre-cook-catalog-size");
        for (const auto& [id, asset] : meta.assets) {
            const auto* row = rt.Asset(id);
            const auto index = asset.pak == "shared" ? 0u : 1u;
            Check(row && row->path == asset.path && row->pak == rt.ManifestPakName(index),
                  "e2e.pre-cook-identity-and-owner");
        }
    }

    // Every VFS-servable row reads its bytes through its pak; the SOUND
    // row byte-compares against the checked-in source (raw .wav at the
    // VFS path — no container wrapping on that kind).
    {
        const std::vector<uint8_t> source = ReadFileBytes(proj / "content/audio/bells.wav");
        bool readAll = true, sawSound = false, sawTexture = false;
        bool soundMatches = false;
        for (const tour::ContentRecord& row : rt.Registry().Records()) {
            tour::PakAssetKind kind;
            if (!tour::CatalogKindToPakKind(row.kind, kind))
                continue; // scenes and meshes load by identity
            std::string rErr;
            auto bytes = rt.ReadAsset(row.id, rErr);
            if (!bytes || bytes->empty() || !rErr.empty()) {
                readAll = false;
                std::cout << "  read " << row.path << ": " << rErr << "\n";
                continue;
            }
            if (row.kind == smvk::kCatalogKindSound) {
                sawSound = true;
                soundMatches = (*bytes == source);
            }
            if (row.kind == smvk::kCatalogKindTexture) {
                sawTexture = true;
            }
        }
        Check(readAll, "e2e.assets-serve-through-paks");
        Check(sawTexture, "e2e.texture-row-served");
        Check(sawSound && soundMatches, "e2e.sound-bytes-match-source");
    }

    // ---- THE DISCOVERY LANE (the .tapp-free deployment acceptance) ----
    // Every published pak carries its OWN identity table (the "#ids"
    // registry blob the build appends post-cook): a FRESH registry —
    // NO manifest — discovers the paks (light mounts + one page read
    // each) and must reach the SAME identities the release-pointer
    // session carries, row for row, and a byte read through the
    // discovered providers (the pager lane — no backends adopted)
    // matches the session's.
    {
        tour::ContentRegistry disc;
        bool allDiscovered = true;
        for (const fs::path& p : paks) {
            std::string dErr;
            if (!disc.DiscoverPak(p.filename().generic_string(), p.generic_string(), dErr)) {
                allDiscovered = false;
                std::cout << "  discover " << p.filename().string() << ": " << dErr << "\n";
            }
        }
        Check(allDiscovered, "e2e.paks-discover-without-manifest");
        Check(app::LoadSessionSettings(disc, true).giCycle == std::vector<std::string>{"Packed"},
              "e2e.discovered-settings");
        {
            // Row-for-row identity parity with the SESSION's records
            // (both sides discovery over the same paks — the
            // release-pointer lane and the no-manifest lane are ONE
            // architecture).
            bool allMatch = true;
            for (const tour::ContentRecord& row : rt.Registry().Records()) {
                const tour::ContentRecord* rec = disc.Find(row.id);
                if (!rec || rec->kind != row.kind || rec->path != row.path ||
                    rec->sceneName != row.sceneName) {
                    allMatch = false;
                    std::cout << "  identity mismatch: session " << row.id << " '" << row.path
                              << "' vs discovered " << (rec ? "row" : "<missing>") << "\n";
                }
            }
            Check(allMatch && disc.RecordCount() == rt.Registry().RecordCount(),
                  "e2e.discovery-matches-manifest-identities");
        }
        {
            uint64_t textureId = 0;
            std::string texturePath;
            for (const tour::ContentRecord& row : rt.Registry().Records())
                if (row.kind == smvk::kCatalogKindTexture) {
                    textureId = row.id;
                    texturePath = row.path;
                    break;
                }
            std::string dErr, tErr;
            auto discBytes = disc.Read(textureId, dErr);
            auto tappBytes = rt.ReadAsset(textureId, tErr);
            Check(discBytes && tappBytes && *discBytes == *tappBytes && dErr.empty() &&
                      tErr.empty(),
                  "e2e.discovery-reads-match-session");
            std::string pErr;
            auto pathBytes = disc.Read(smvk::kCatalogKindTexture, texturePath, pErr);
            Check(pathBytes && discBytes && *pathBytes == *discBytes, "e2e.discovery-forms-agree");
        }
    }

    // The scene leg: the id->scene join over the session's records,
    // then a headless LOAD through the public clusterLoader seam (the
    // GPU-less offline cluster the pak_host tests use; the real
    // deserialize runs on every cooked project launch).
    {
        smvk::OverlayVfs vfs;
        app::ProjectScenes scenes(rt, vfs);
        Check(scenes.Valid() && vfs.Mounts().size() >= paks.size(), "e2e.scenes-ctor-opens-paks");
        if (!scenes.Valid()) {
            std::cout << "  scenes err: " << scenes.OpenError() << "\n";
        }
        // The scene record (the recipe's entry: content/scenes/game.tour).
        uint64_t sceneId = 0;
        bool sawScene = false;
        for (const tour::ContentRecord& row : rt.Registry().Records()) {
            if (row.kind == smvk::kCatalogKindScene) {
                sceneId = row.id;
                sawScene = true;
                break;
            }
        }
        Check(sawScene, "e2e.scene-row-present");
        std::string tErr;
        auto target = scenes.ResolveSceneTarget(sceneId, tErr);
        Check(bool(target) && tErr.empty() && !target->sceneName.empty(),
              "e2e.scene-target-recorded-name");
        if (target) {
            std::cout << "  scene " << target->pak << " / \"" << target->sceneName << "\" @ "
                      << target->sceneIndex << "\n";
        }
        // The offline loader seam: a hand-built cluster registered into
        // the world (the GPU deserialize is the dev-launch lane).
        scenes.clusterLoader = [](tour::World& world,
                                  smvk::ResourceManager* ctx,
                                  const tour::PakReader& reader,
                                  uint32_t sceneIndex,
                                  tour::TextureStreamer* streamer,
                                  std::shared_ptr<const tour::PakImage> imagePin,
                                  const smvk::ExternalTextureResolver* externalTexture,
                                  std::string& loadErr) -> tour::WorldPage* {
            (void)ctx;
            (void)reader;
            (void)sceneIndex;
            (void)streamer;
            (void)imagePin;
            (void)externalTexture;
            (void)loadErr;
            auto c = std::make_unique<tour::WorldPage>(nullptr);
            const int node = addNode(c->m_hierarchy, -1, 0);
            (void)node; // one root node: the fold witness
            tour::WorldPage* raw = c.get();
            world.RegisterPage(std::move(c));
            return raw;
        };
        tour::World world;
        // The clusterLoader stub above builds a hand-built, BVH-less
        // cluster (no cooked static-cull section). The strict cooked-BVH
        // gate in ApplyCookedStaticFlags would abort that as a pre-section
        // pak; the stub only exercises the load/remove plumbing, so opt it
        // into the documented legacy freeze (the same toggle the app path
        // exposes as TOURMALINE_LEGACY_STATIC_FALLBACK=1).
        world.legacyStaticFallback = true;
        std::string lErr;
        app::SceneHandle h = scenes.LoadSceneAdditive(world, nullptr, nullptr, sceneId, lErr);
        Check(bool(h) && lErr.empty(), "e2e.scene-loads");
        Check(scenes.IsLoaded(h) && scenes.FindScene(sceneId) == h &&
                  scenes.SceneContentId(h) == sceneId,
              "e2e.scene-instance-tracked");
        std::string rErr;
        std::vector<uint64_t> released;
        Check(scenes.RemoveScene(h, world, rErr, &released) && rErr.empty(), "e2e.scene-removes");
        Check(!scenes.IsLoaded(h), "e2e.scene-handle-stale-after-remove");
    }

    fs::rename(tmp / "saved.ini", proj / "content/settings.ini", ec);
    Check(!ec, "e2e.restore-loose-settings");
    rtOpt.reset();
    // Refreshing ids is a prerequisite of cooking. Adding a package must
    // invalidate old slots without making the next cook impossible.
    {
        std::ofstream(proj / "content/bonus.shape") << "shape 1\nkind box\n";
        std::ofstream(proj / "game.tourrecipe", std::ios::app)
            << "\n[pak bonus]\noutput bonus.pak\ninclude content/bonus.shape\n";
        const std::string args = " --project \"" + proj.string() + "\" --recipe \"" +
                                 (proj / "game.tourrecipe").string() + "\" --header \"" +
                                 (proj / "project.h").string() + "\"";
        const auto planContains = [&](const char* value) {
            const auto bytes = ReadFileBytes(proj / "project_plans.h");
            return std::string(bytes.begin(), bytes.end()).find(value) != std::string::npos;
        };
        Check(planContains("PlansPakCount = 2u"), "e2e.initial-mounts");
        std::string sysErr;
        Check(RunToolCapture(projectExe,
                             "ids" + args + " --pak-dir \"" + publish.string() + "\"",
                             tmp / "refresh.log",
                             sysErr) == 0 &&
                  planContains("PlansPakCount = 0"),
              "e2e.refresh-invalidates-old-mounts");
        Check(RunToolCapture(projectExe,
                             "build" + args + " --publish \"" + publish.string() + "\"",
                             tmp / "recook.log",
                             sysErr) == 0 &&
                  planContains("PlansPakCount = 3u"),
              "e2e.recook-updates-mounts");
    }
    fs::remove_all(tmp, ec);
    std::cout << "checks=" << g_checks << " failures=" << g_failures << "\n";
    return g_failures ? 1 : 0;
}
