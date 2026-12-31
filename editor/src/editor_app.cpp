// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// EditorApp: init / frame loop / scene loading / frame-data upload.
// Rendering passes live in editor_render.cpp, UI in editor_ui.cpp.

// Editor app implementation. NOMINMAX must precede EVERY include: the
// prefs path helper pulls <shlobj.h> -> <windows.h>, whose min/max
// macros would poison every std::min/std::max in this TU.
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "editor_app.h"
#include <Engine/Memory/gpu_residency.h>
#include "editor_brush_trace.h"
#include "editor_camera_gestures.h"
#include "editor_gpu_profile.h"
#include "editor_change_ui.h"
#include "editor_hierarchy.h"
#include "editor_particle_stage.h"
#include "editor_workshop.h"
#include <Engine/App/input_sdl3.h>
#include <Engine/Asset/content_registry.h>
#include <Engine/Asset/prefab_reference.h>
#include <Engine/Memory/alloc_config.h>

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>

#if defined(_WIN32)
#include <shlobj.h> // SHGetKnownFolderPath/FOLDERID_Documents (prefs path)
#endif

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/gtx/matrix_decompose.hpp>

#include <Engine/Asset/bake_asset.h>
#include <Engine/Asset/cluster_serializer.h>
#include <Engine/Asset/pak.h>
#include <Engine/GI/cubemap_volume.h>
#include <Engine/Profile/profile.h>
#include <Engine/Renderer/mesh.h>
#include <Engine/core.h>
#include <source_import/gltf.h>
#include <stb_image_write.h> // PNG writers (probe previews)

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_filesystem.h> // SDL_GetBasePath: font independent of working dir
#include <SDL3/SDL_rect.h>
#include <SDL3/SDL_video.h> // multi-display window recovery
#include <imgui.h>

namespace editor {

namespace {
struct EditorTheme {
    const char* name;
    bool light;
    int text, muted, window, child, border;
    int title, activeTitle, menu;
    int field, fieldHover, fieldActive;
    int button, buttonHover, buttonActive;
    int header, headerHover, headerActive;
    int tab, dimmedSelection, selectedTab, tabHover;
    int accent, dimmedAccent, grab, preview, empty, dim;
};

// The first entry is the fallback for new and unknown preferences.
constexpr EditorTheme kThemes[] = {
    {"Graphite", false,    0xF5F6F7, 0x9CA6AE, 0x25282B, 0x1C1F22, 0x41464B, 0x191B1D,
     0x31363B,   0x1A1D20, 0x15181B, 0x353C42, 0x424B52, 0x3A4046, 0x505A63, 0x515C66,
     0x3F5163,   0x47515B, 0x566879, 0x191C1F, 0x34393E, 0x41474D, 0x494F55, 0xFFFFFF,
     0x727D86,   0xADB6BE, 0xCCD4DA, 0x141619, 0x06080B},
    {"Light",  true,     0x182637, 0x526173, 0xF2F4F7, 0xE6EAF0, 0xB3BFCD, 0xDDE4EC,
     0xD2E2F2, 0xE8ECF2, 0xFFFFFF, 0xE3EFFC, 0xD1E4F9, 0xDDE5EF, 0xC8DDF4, 0xBDD6F1,
     0xC3DBF5, 0xD6E7F9, 0xBCD5F0, 0xDDE4EC, 0xECF0F6, 0xFFFFFF, 0xCEDFF3, 0x094779,
     0x526D89, 0x436786, 0x357BC0, 0xD3DAE4, 0x162332},
    {"Midnight", false,    0xEEF4FF, 0xA1B2CD, 0x182239, 0x111A2D, 0x394C68, 0x10182A,
     0x263859,   0x121B30, 0x0D1425, 0x243A58, 0x30496B, 0x283C5D, 0x354F74, 0x405B80,
     0x254B73,   0x2D4466, 0x375A80, 0x10192C, 0x243654, 0x2D4467, 0x374F71, 0xA3DBFF,
     0x628CB7,   0x83BBEA, 0x7FC7FF, 0x0B1120, 0x050B17},
    {"Evergreen", false,    0xEAF6EF, 0xA2BCB0, 0x192D2A, 0x132321, 0x38534A, 0x10211E,
     0x28463D,    0x132622, 0x0C1C19, 0x26433C, 0x32554B, 0x2B463F, 0x375A4E, 0x3B6254,
     0x235645,    0x305044, 0x376450, 0x10221E, 0x233F37, 0x2D4D43, 0x35594D, 0xA3F4CC,
     0x619F85,    0x83CCAA, 0x7ADCAF, 0x091916, 0x06120F},
};
static_assert(std::size(kThemes) == themeNames.size());
} // namespace

void EditorApp::SetEditorTheme(size_t index) {
    if (index >= std::size(kThemes) || index == m_theme)
        return;
    m_theme = index;
    m_palettePending = true;
}

void EditorApp::DrawThemeMenu() {
    if (!ImGui::BeginMenu("Theme"))
        return;
    for (size_t i = 0; i < std::size(kThemes); ++i) {
        const char* label = i == 0 ? "Graphite (default)" : kThemes[i].name;
        if (ImGui::MenuItem(label, nullptr, m_theme == i))
            SetEditorTheme(i);
    }
    ImGui::EndMenu();
}

bool EditorApp::IsLightTheme() const {
    return kThemes[m_theme].light;
}

void EditorApp::ApplyEditorColors() {
    const auto& theme = kThemes[m_theme];
    auto& style = ImGui::GetStyle();
    if (theme.light)
        ImGui::StyleColorsLight(&style);
    else
        ImGui::StyleColorsDark(&style);
    const auto surface = m_swapchain->GetSurfaceFormat();
    auto* c = style.Colors;
    // Packed vertex colors go straight to the attachment. An sRGB swapchain
    // encodes them on write, so decode the authored swatches once here.
    const bool srgb = surface == smvk::Format::BGRA8_SRGB || surface == smvk::Format::RGBA8_SRGB;
    auto rgb = [srgb](int hex, float alpha = 1.f) {
        auto channel = [srgb](int value) {
            float x = float(value & 255) / 255.f;
            return !srgb ? x : x <= .04045f ? x / 12.92f : std::pow((x + .055f) / 1.055f, 2.4f);
        };
        return ImVec4(channel(hex >> 16), channel(hex >> 8), channel(hex), alpha);
    };
    if (theme.light)
        ui::changeColors = {rgb(0x814000), rgb(0x583595), rgb(0xA52322)};
    else
        ui::changeColors = {rgb(0xFFAD54), rgb(0xC4ABFF), rgb(0xFF897F)};
    ui::feedbackColors = theme.light ? ui::FeedbackColors{rgb(0x655000), rgb(0x16603D)}
                                     : ui::FeedbackColors{rgb(0xFFDE74), rgb(0x90E7B5)};
    c[ImGuiCol_Text] = rgb(theme.text);
    c[ImGuiCol_TextDisabled] = rgb(theme.muted);
    c[ImGuiCol_WindowBg] = rgb(theme.window);
    c[ImGuiCol_ChildBg] = rgb(theme.child);
    c[ImGuiCol_PopupBg] = rgb(theme.window);
    c[ImGuiCol_Border] = c[ImGuiCol_Separator] = rgb(theme.border);
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgCollapsed] = rgb(theme.title);
    c[ImGuiCol_TitleBgActive] = rgb(theme.activeTitle);
    c[ImGuiCol_MenuBarBg] = rgb(theme.menu);
    c[ImGuiCol_FrameBg] = rgb(theme.field);
    c[ImGuiCol_FrameBgHovered] = rgb(theme.fieldHover);
    c[ImGuiCol_FrameBgActive] = rgb(theme.fieldActive);
    c[ImGuiCol_Button] = rgb(theme.button);
    c[ImGuiCol_ButtonHovered] = rgb(theme.buttonHover);
    c[ImGuiCol_ButtonActive] = rgb(theme.buttonActive);
    c[ImGuiCol_Header] = rgb(theme.header);
    c[ImGuiCol_HeaderHovered] = rgb(theme.headerHover);
    c[ImGuiCol_HeaderActive] = rgb(theme.headerActive);
    c[ImGuiCol_Tab] = c[ImGuiCol_TabDimmed] = rgb(theme.tab);
    c[ImGuiCol_TabDimmedSelected] = rgb(theme.dimmedSelection);
    c[ImGuiCol_TabSelected] = rgb(theme.selectedTab);
    c[ImGuiCol_TabHovered] = rgb(theme.tabHover);
    c[ImGuiCol_TabSelectedOverline] = c[ImGuiCol_CheckMark] = c[ImGuiCol_SliderGrabActive] =
        c[ImGuiCol_SeparatorActive] = c[ImGuiCol_ResizeGripActive] = rgb(theme.accent);
    c[ImGuiCol_TabDimmedSelectedOverline] = rgb(theme.dimmedAccent);
    c[ImGuiCol_SliderGrab] = c[ImGuiCol_SeparatorHovered] = rgb(theme.grab);
    c[ImGuiCol_DockingPreview] = rgb(theme.preview, .48f);
    c[ImGuiCol_DockingEmptyBg] = rgb(theme.empty);
    c[ImGuiCol_ModalWindowDimBg] = rgb(theme.dim, .53f);
}

bool EditorApp::HasPakExtension(const std::string& path) {
    if (path.size() < 4)
        return false;
    const std::string ext = path.substr(path.size() - 4);
    return ext == ".pak" || ext == ".PAK" || ext == ".Pak";
}

bool EditorApp::SceneEmpty() const {
    // The "a scene worth acting on" gate (replaces the old m_hasGltfModel
    // gates — a .tour definition just references ASSET UUIDs, so "has a
    // source glTF" was the wrong question): true when no world is loaded
    // or the merged scene carries no content (no meshes, no lights, no
    // cameras — a sourceless tour with no bound references). With pak
    // opens gone (paks run in the App), every non-empty editor scene is
    // definition-backed by construction.
    return !m_world || (!m_landscape.loaded() && m_world->m_hierarchy.tables.meshes.empty() &&
                        m_world->m_hierarchy.tables.lights.empty() &&
                        m_world->m_hierarchy.tables.cameras.empty());
}

bool EditorApp::OpenScene(const std::string& path) {
    // Queued when called before Initialize (CLI path); otherwise loads now.
    // SOURCE scenes only: the editor is the WYSIWYG authoring tool — cooked
    // paks run in the App (Run in App), never read back here.
    if (!m_context) {
        m_pendingGltf = path;
        return true;
    }
    if (HasPakExtension(path)) {
        Log("Pak scenes run in the App (Run in App) — the editor authors "
            "source scenes (WYSIWYG): '" +
            path + "'");
        return false;
    }
    // The .gltf redirect happens INSIDE LoadGltfIntoWorld (the session
    // funnel — direct opens AND tour-recorded sources both land there; see
    // its head).
    if (!LoadGltfIntoWorld(path))
        return false;
    // Project outputs follow the project (unless customized), and the
    // source joins the asset directory (GUID sidecar issued on demand).
    PrimeProjectCookDefaults();
    AdoptProjectAsset(path);
    return true;
}

// Open-dialog dispatch: .tour files replay into the stack (source auto-
// loads when it differs); everything else is a scene open.
bool EditorApp::OpenAnySceneFile(const std::string& path) {
    // Queue before-boot opens (CLI path) like OpenScene: a tour open must
    // not run either — OpenTourFile drives the FULL definition build
    // (LoadGltfIntoWorld -> ApplySceneReferences -> mesh uploads), which
    // needs the booted context (a pre-boot run built a ctx-null cluster,
    // took the GPU-less import branch and crashed vmaVirtualAllocate on
    // the never-allocated static heap). A live scene switch also waits
    // until the next boundary so no recording can retain the old images.
    if (!m_context || (!m_worldBoundary && (m_world || m_wysiwyg || m_frameCounter))) {
        m_pendingGltf = path;
        return true;
    }
    if (path.size() >= 5) {
        const std::string ext = path.substr(path.size() - 5);
        if (ext == ".tour" || ext == ".TOUR")
            return OpenTourFile(path);
    }
    return OpenScene(path);
}

EditorApp::EditorApp() : m_guidResolver(*this) {
    // The live editor already holds several viewport/preview targets.
    // EVSM's six RGBA32F images per atlas can exhaust VRAM when the
    // quality toggle allocates both full-resolution atlases at once.
    // Cap EVSM ONLY (not the PCF atlas or standalone App defaults).
    m_renderQuality.evsmDirTileLimit = 512;
    m_renderQuality.evsmLocalTileLimit = 256;
}

bool EditorApp::Initialize() {
    if (!Super::Initialize())
        return false;
    // Use the physical device selected by Vulkan, before loading any project.
    uint64_t capacity = 0;
    for (const auto& heap : m_context->GetGpuMemoryInfo())
        if (heap.deviceLocal)
            capacity = std::max(capacity, heap.heapSizeBytes);
    const char* raw = std::getenv("TOURMALINE_EDITOR_GPU_PROFILE");
    const std::string_view pin = raw ? raw : "";
    if (!pin.empty() && pin != "auto" && pin != "runtime" && pin != "editor" && pin != "8gb" &&
        pin != "16gb")
        std::fprintf(stderr, "[Editor] Unknown GPU profile '%s', using 8 GB tier\n", raw);
    const auto requested = EditorGpuProfile(capacity, pin);
    const auto& residency = tour::config::GpuResidency(requested);
    std::fprintf(stderr,
                 "[Editor] GPU heap %llu MiB, fixed tier %s (%s)\n",
                 static_cast<unsigned long long>(capacity / tour::config::kMiB),
                 residency.profile == tour::config::GpuMemoryProfile::Editor ? "16 GB" : "8 GB",
                 pin.empty() ? "auto" : raw);
    // Fibers backend (the editor's ONLY off-main-thread lane — the
    // cook/bake workers ride it; see editor_fibers.h). Before anything
    // that can Post a job.
    m_fibers.Start(2);
    // The synchronized-tick WORLD LAYER (see WorldLayer in
    // editor_app.h): the base MainLoop drives its onUpdate (the
    // boundary half — BEFORE this host's DrawFrame/acquire), the base
    // Run attaches it after Initialize returns, and the
    // between-rounds record position (RenderWysiwygLayer) runs from
    // RenderFrame's drive slot. The base pump's rebuild check calls
    // its onResize at the sync-legal recreate boundary.
    m_worldLayer = std::make_shared<WorldLayer>(this);
    AddElement(m_worldLayer);
    // Dev quad-layout switch (TOURMALINE_EDITOR_VP_QUAD=1): start in the
    // four-viewport layout so headless smoke runs exercise the per-
    // viewport editor passes. The V toggle keeps working after.
    if (const char* quad = std::getenv("TOURMALINE_EDITOR_VP_QUAD")) {
        if (std::atoi(quad) != 0) {
            m_vpLayout = 1;
            std::cerr << "[Editor] quad viewport layout (dev env)\n";
        }
    }
    {
        namespace fs = std::filesystem;
        char* docs = nullptr;
        // SHGetKnownFolderPath is Windows-specific; fallback to getenv on others
        std::string docsPath;
#if defined(_WIN32)
        PWSTR path = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &path))) {
            docsPath = std::filesystem::path(path).string();
            CoTaskMemFree(path);
        }
#else
        const char* home = std::getenv("HOME");
        if (home)
            docsPath = std::filesystem::path(home) / "Documents";
#endif
        if (!docsPath.empty()) {
            m_prefsPath =
                (std::filesystem::path(docsPath) / "tourmalineEditor" / "editor.prefs").string();
        } else {
            // Fallback: next to the exe
            m_prefsPath = "editor.prefs";
        }
    }
    // Allow isolated authoring sessions and automation to keep their
    // workspace, recent projects and docking state separate.
    if (const char* root = std::getenv("TOURMALINE_EDITOR_PREFS_DIR"); root && *root)
        m_prefsPath = (std::filesystem::path(root) / "editor.prefs").string();
    LoadPrefs(); // tool/project prefs; dock placement uses ImGui ini
    SetRelativeMouseMode(false);
    // Recover *inaccessible* restored windows, not windows intentionally
    // spanning displays. SDL_GetDisplayForWindow selects just one monitor;
    // clamping to it destroys valid multi-monitor editor layouts.
    // The title strip is the accessibility criterion: at least 80 logical
    // pixels of the title bar must be visible on one real display.
    // Gaps between monitors are not valid screen area.
    {
        int wx = 0, wy = 0, ww = 0, wh = 0;
        SDL_GetWindowPosition(window, &wx, &wy);
        SDL_GetWindowSize(window, &ww, &wh);
        const SDL_WindowFlags flags = SDL_GetWindowFlags(window);
        const bool regularWindow =
            (flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED | SDL_WINDOW_MINIMIZED)) == 0;
        int displayCount = 0;
        SDL_DisplayID* displays = SDL_GetDisplays(&displayCount);
        if (regularWindow && displays && displayCount > 0 && ww > 0 && wh > 0) {
            const int titleHeight = std::min(32, wh);
            const int minTitleWidth = std::min(80, ww);
            const SDL_Rect title{wx, wy, ww, titleHeight};
            bool accessible = false;
            SDL_Rect recovery{};
            int64_t bestDistance = INT64_MAX;
            for (int i = 0; i < displayCount; ++i) {
                SDL_Rect usable{};
                if (!SDL_GetDisplayUsableBounds(displays[i], &usable) || usable.w <= 0 ||
                    usable.h <= 0)
                    continue;
                SDL_Rect intersection{};
                if (SDL_GetRectIntersection(&title, &usable, &intersection) &&
                    intersection.w >= minTitleWidth && intersection.h >= std::min(16, titleHeight))
                    accessible = true;
                // Choose the recovery display requiring the least translation,
                // not simply SDL's dominant-overlap display.
                const int nx =
                    std::clamp(wx, usable.x, usable.x + usable.w - std::min(ww, usable.w));
                const int ny =
                    std::clamp(wy, usable.y, usable.y + usable.h - std::min(wh, usable.h));
                const int64_t dx = int64_t(nx) - wx;
                const int64_t dy = int64_t(ny) - wy;
                const int64_t distance = dx * dx + dy * dy;
                if (distance < bestDistance) {
                    bestDistance = distance;
                    recovery = usable;
                }
            }
            const bool haveRecovery = bestDistance != INT64_MAX;
            if (const char* e = std::getenv("TOURMALINE_WINDOW_CLAMP_DIAG")) {
                if (std::atoi(e) != 0)
                    std::fprintf(
                        stderr,
                        "[WINDOW-RECOVERY] %dx%d@%d,%d displays=%d accessible=%d recovery=%d\n",
                        ww,
                        wh,
                        wx,
                        wy,
                        displayCount,
                        accessible ? 1 : 0,
                        haveRecovery ? 1 : 0);
            }
            if (!accessible && haveRecovery) {
                // Only resize if the unreachable window cannot fit on the
                // recovery display; never resize an accessible spanning window.
                const int cw = std::min(ww, recovery.w);
                const int ch = std::min(wh, recovery.h);
                if (cw != ww || ch != wh)
                    SDL_SetWindowSize(window, cw, ch);
                SDL_SetWindowPosition(window,
                                      std::clamp(wx, recovery.x, recovery.x + recovery.w - cw),
                                      std::clamp(wy, recovery.y, recovery.y + recovery.h - ch));
            }
        }
        if (displays)
            SDL_free(displays);
    }

    // THE BOOT PROJECT (the --project arg — REQUIRED since the
    // editor/launcher split): EditorLauncher owns selection (recents +
    // New/Browse) and spawns the editor with the pick; the old
    // prefs-auto-reopen + the blocking in-editor project modal are GONE
    // with that flow. A failed open fails the launch (the editor cannot
    // run project-less — the artifact cache, the asset registry and the
    // import pipeline are all project-bound). CLEARED first so the full
    // open runs even when the prefs carried the same dir (OpenProject's
    // already-open early-out would skip cache.db + the asset registry).
    m_projectRoot.clear();
    m_projectName.clear();
    if (!OpenProject(m_bootProject)) {
        Log("Boot project '" + m_bootProject +
            "' cannot open (not a "
            "project / unreadable — see log). Failing the launch.");
        return false;
    }

    m_imgui = tour::MakeProcess<smvk::ImGuiOverlay>();
    smvk::ImGuiOverlayDesc imguiDesc{};
    // Use the repository's existing polished medium-weight UI face,
    // staged exe-relative for the editor only (game UI is unchanged).
    // The launcher may start Editor from an arbitrary working directory.
    // Keep this path alive for ImGuiOverlay's font descriptor lifetime.
    static const std::string editorFontPath =
        (std::filesystem::path(SDL_GetBasePath() ? SDL_GetBasePath() : ".") /
         "content/fonts/Roboto-Medium.ttf")
            .string();
    imguiDesc.fontPath = editorFontPath.c_str();
    imguiDesc.fontBaseSize = 16.0f;
    // A hidden replay must keep modal dialogs inside its offscreen host.
    imguiDesc.enableViewports = !benchHidden_ || m_replay.windows;
    if (!m_imgui->Init(*m_context, *m_swapchain, window, imguiDesc)) {
        std::cerr << "[Editor] ImGui init failed, continuing without UI\n";
        m_imgui.reset();
    } else {
        if (m_replay.windows) {
            // Exercise the real SDL/Vulkan secondary windows without showing
            // them or stealing focus during the authenticated replay.
            auto& platform = ImGui::GetPlatformIO();
            platform.Platform_ShowWindow = [](ImGuiViewport*) {};
            platform.Platform_SetWindowFocus = [](ImGuiViewport*) {};
        }
        // Only the editor opts into the project's pinned Dear ImGui docking
        // branch. Never change ImGui defaults for standalone game hosts.
        // Keep window placement next to the editor tool preferences.
        m_dockIniPath = std::filesystem::path(m_prefsPath).replace_extension(".imgui.ini").string();
        // ImGui writes its ini lazily; ensure fresh editor installations
        // have a directory before the first automatic layout save.
        const std::filesystem::path dockDir = std::filesystem::path(m_dockIniPath).parent_path();
        if (!dockDir.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(dockDir, ec);
        }
        ImGuiIO& io = ImGui::GetIO();
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        // Alt+LMB is viewport orbit. Never let ImGui interpret a drag
        // starting in an editor panel's CONTENT as a window move.
        io.ConfigWindowsMoveFromTitleBarOnly = true;
        io.IniFilename = m_dockIniPath.c_str();
        // A detached panel owns its native keys. The host intentionally
        // does not forward those keys to AcceptLiveInput. Observe Escape
        // here as well, even while ImGui input is suspended by a work unit.
        io.UserData = this;
        imguiEventHook_ = [](const void* input) {
            const auto& event = *static_cast<const SDL_Event*>(input);
            if (event.type == SDL_EVENT_KEY_DOWN && event.key.key == SDLK_ESCAPE &&
                !event.key.repeat && ImGui::GetCurrentContext()) {
                auto* editor = static_cast<EditorApp*>(ImGui::GetIO().UserData);
                if (editor && editor->m_tcpOwner) {
                    editor->m_tcpInterrupt = true;
                    return true;
                }
            }
            return smvk::ImGuiOverlay::ProcessEvent(input);
        };
        // The editor owns its opaque workspace palette. The shared
        // overlay preserves these colors when DPI scaling resets dimensions.
        ApplyEditorColors();
        ImGuiStyle& style = ImGui::GetStyle();
        style.WindowRounding = style.ChildRounding = 0;
        style.FrameRounding = style.TabRounding = 2;
        style.PopupRounding = 4;
        style.WindowPadding = {9, 8};
        style.FramePadding = {6, 4};
        style.ItemSpacing = {6, 5};
        style.ItemInnerSpacing = {5, 4};
        style.IndentSpacing = 16;
        style.ScrollbarSize = 12;
        style.DockingSeparatorSize = 4;
        style.TabBarOverlineSize = 2;
        // SVG icon set (asset browser grid): the Vulkan backend must
        // be up for the ImGui user-texture registration.
        EnsureSvgIcons();
    }

    // Default editor cameras (Perspective / Top ortho / Side ortho).
    SetupDefaultCameras();

    // Tourmaline Editor branding: window title + generated logo icon.
    ApplyTourmalineBranding();

    // NOTE: no second LoadPrefs() here — prefs (incl. the kept project)
    // loaded once above, before the project/scratch open. Re-reading
    // would restore stale values over the live state.
    if (!m_pendingGltf.empty()) {
        const std::string p = m_pendingGltf;
        m_pendingGltf.clear();
        // Dispatch through the open-dialog path: a queued .tour must
        // replay (OpenScene alone fails the tour as a glTF import).
        if (!OpenAnySceneFile(p)) {
            std::cerr << "[Editor] failed to load '" << p << "'\n";
            if (!m_sessionFeed.folder.empty())
                return false;
        }
    }

    if (!StartSessionFeed()) {
        std::cerr
            << "[Editor] Cannot open transform session. Check the source scene and directories.\n";
        m_discardOnExit = true;
        return false;
    }
    if (m_tcpConfig.port) {
        std::string error;
        if (!m_tcp.start(m_tcpConfig, error)) {
            std::cerr << "Editor TCP startup failed: " << error << "\n";
            m_discardOnExit = true;
            return false;
        }
        std::fill(m_tcpConfig.token.begin(), m_tcpConfig.token.end(), '\0');
        m_tcpConfig.token.clear();
        std::fprintf(stderr, "TOURMALINE_EDITOR_TCP v1 127.0.0.1 %u\n", unsigned(m_tcp.port()));
        std::fflush(stderr);
    }
    Log("Tourmaline Editor ready. File > Open scene... to load a scene.");
    return true;
}

// Explicit scratch documents retain Save As and crash recovery. Project
// startup by itself must leave the world and terrain renderer unallocated.
void EditorApp::OpenScratchScene() {
    if (m_world)
        return;
    if (!m_startupTempTour.empty()) {
        OpenTourFile(m_startupTempTour);
        return;
    }
    std::error_code tempError;
    const auto tempDir = std::filesystem::temp_directory_path(tempError);
    if (!tempError) {
        const auto tempScene = tempDir / ("tourmaline-editor-" + tour::GenerateUuid() + ".tour");
        tour::Doc emptyScene;
        std::string saveError;
        if (tour::SaveTour(tempScene.string(), emptyScene, saveError)) {
            if (OpenTourFile(tempScene.string()))
                m_startupTempTour = tempScene.string();
            else
                Log("Startup scene: could not open temporary scene '" + tempScene.string() + "'.",
                    console::Level::Error);
        } else {
            Log("Startup scene: could not write temporary scene: " + saveError,
                console::Level::Error);
        }
    } else {
        Log("Startup scene: could not locate temporary directory: " + tempError.message(),
            console::Level::Error);
    }
}

void EditorApp::Shutdown() {
    m_tcp.stop();
    if (m_terrainExchange.worker.valid()) {
        m_terrainExchange.worker.wait();
        PollTerrainExchange();
    }
    if (m_terrainCopy.worker.valid()) {
        m_terrainCopy.worker.wait();
        PollTerrainCopy();
    }
    m_tcpClip = {}; // Join any outstanding parse and discard its staging file.
    StopGamePlay(); // game state dies before authored scene
    EndBrush(m_discardOnExit ? tour::brush::StrokeEnd::Cancel : tour::brush::StrokeEnd::Commit);
    // Flush the working tour to the project .tour on exit (per-edit
    // saves went to the %APPDATA% autosave) — same contract as
    // CloseScene, so closing the editor never loses edits. The explicit
    // Discard exit (#215's unsaved-exit flow) skips the flush AND the
    // scratch preservation below — a deliberate discard leaves nothing
    // behind.
    const bool preserveScratch = !m_startupTempTour.empty() && TourTarget() == m_startupTempTour &&
                                 TourDirty() && !m_discardOnExit;
    if (!m_discardOnExit && m_world && TourDirty() && !TourTarget().empty())
        SaveTour();
    // An untouched startup scratch is disposable. If it contains unsaved
    // edits and was not saved into the project, retain the flushed file
    // rather than silently destroying the user's work on shutdown.
    if (!m_startupTempTour.empty()) {
        if (preserveScratch)
            Log("Unsaved temporary scene preserved for recovery: " + m_startupTempTour,
                console::Level::Warning);
        else {
            std::error_code ec;
            std::filesystem::remove(m_startupTempTour, ec);
        }
        m_startupTempTour.clear();
    }
    if (!m_discardOnExit && m_ecotopes.dirty() && !m_ecotopes.save())
        Log("Ecotope shutdown save failed: " + m_ecotopes.message, console::Level::Error);
    SavePrefs(); // save editor pr on close
    // Same shutdown contract as the parent scene: flush unsaved prefab
    // source edits before destroying the second world. Explicit Revert
    // is available in the prefab pane before closing the application.
    if (!m_discardOnExit && m_prefab.world && m_prefab.dirty && !SavePrefab())
        Log("Prefab: automatic shutdown save failed: " + m_prefab.error, console::Level::Error);
    // The secondary .tour world and its renderer share the RHI:
    // tear them down before device resources and ImGui are destroyed.
    ClosePrefabWorld();
    StopWysiwyg();
    WaitForDeviceIdle();
    // ImGui owns the descriptor; release it while the backend still lives.
    DropParticleStage();
    DropPrefabTexture(m_matBallPreviewTex);
    m_thumbnails.reset();
    DropLegacyStageTexture();
    if (!m_legacyStageLogical.empty()) {
        m_rendergraph->FreeImageView(m_legacyStageLogical);
        m_legacyStageLogical = {};
    }
    m_legacyStageView = {};
    m_legacyStageImage = {};
    for (auto& patch : m_lightGround) {
        if (!patch.logical.empty())
            m_rendergraph->FreeBuffer(patch.logical);
        patch = {};
    }
    m_clayProgram = smvk::ShaderProgram();
    m_clayGroundProgram = smvk::ShaderProgram();
    m_clayFs = {};
    m_clayGroundVs = {};
    m_textureStreamer.reset();
    // Fibers shutdown: deliver any queued completions, wait for
    // in-flight jobs (workers drain them), deliver the rest — all
    // BEFORE the teardown below (completions touch task-window state;
    // a cook's own data died with the tools). Polls are gone (the
    // finish logic rides the completion callbacks now).
    m_fibers.Pump();
    m_fibers.Stop();
    m_fibers.Pump();
    m_imgui.reset();
    m_depth = smvk::DepthTarget{};
    // Preview HDR + tonemapper teardown (see m_sceneHdr in editor_app.h).
    m_sceneHdr.Destroy(*m_rendergraph);
    m_previewTonemap.DestroyShaders();
    m_frameUniforms = {};
    m_insetFrameUniforms = {};
    m_materialsBuf = {};
    m_lightsBuf = {};
    m_cascadeBuf = {};
    ClearSglmLayers();
    m_vsModule = {};
    m_unlitFsModule = {};
    m_litFsModule = {};
    m_wireFsModule = {};
    m_bakedFsModule = {};
    m_lineVsModule = {};
    m_lineFsModule = {};
    m_gizmoLines = {};
    m_lmExportLines = {};
    m_lmExportLinesCap = 0;
    m_lmExportLinesCount = 0;
    if (!m_lmExportLogical.empty()) {
        m_rendergraph->FreeImageView(m_lmExportLogical);
        m_lmExportLogical = {};
    }
    if (!m_lmExportDepthLogical.empty()) {
        m_rendergraph->FreeImageView(m_lmExportDepthLogical);
        m_lmExportDepthLogical = {};
    }
    m_lmExportView = {};
    m_lmExportImage = {};
    m_lmExportDepthView = {};
    m_lmExportDepth = {};
    // (ShaderProgram() - the paren value-init form: GCC rejects the brace
    // temporary; see the NOTE at struct ShaderProgram in smvk.h.)
    m_unlitProgram = smvk::ShaderProgram();
    m_litProgram = smvk::ShaderProgram();
    m_bakedProgram = smvk::ShaderProgram();
    m_wireProgram = smvk::ShaderProgram();
    m_lineProgram = smvk::ShaderProgram();
    Super::Shutdown();
}

void EditorApp::LoadPrefs() {
    m_theme = 0;
    // Tool/project prefs only: dock geometry lives in editor.imgui.ini
    // (the old custom splitter widths and bottom-dock height are retired).
    m_selMode = SelMode::Mesh;
    m_gizmoMode = GizmoMode::Translate;
    m_mode = EditorMode::Layout;
    if (m_prefsPath.empty())
        return;
    std::ifstream in(m_prefsPath);
    if (!in)
        return;
    std::string section;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty() || line[0] == '#' || line[0] == ';')
            continue;
        if (line.front() == '[' && line.back() == ']') {
            section = line.substr(1, line.size() - 2);
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue; // unknown line: defaults stand
        const std::string key = line.substr(0, eq);
        const std::string val = line.substr(eq + 1);
        try {
            // TOOLBAR MODES PERSIST: the select level, the gizmo mode and
            // the editor mode restore across sessions (the toolbar's
            // sections are the state's UI — same keys the letters show).
            if (section == "appearance" && key == "theme") {
                m_theme = 0;
                for (size_t i = 0; i < std::size(kThemes); ++i)
                    if (val == themeNames[i] || val == kThemes[i].name)
                        m_theme = i;
            } else if (section == "tools" && key == "sel")
                m_selMode = SelMode(std::clamp(std::stoi(val), 0, 2));
            else if (section == "tools" && key == "gizmo")
                m_gizmoMode = GizmoMode(std::clamp(std::stoi(val), 0, 2));
            else if (section == "tools" && key == "mode")
                m_mode = std::stoi(val) == 1 ? EditorMode::Lighting : EditorMode::Layout;
            else if (section == "tools" && key == "gridCell") {
                const float cell = std::stof(val);
                if (std::isfinite(cell))
                    m_gridSize = std::clamp(cell, .05f, 50.f);
            } else if (section == "tools" && key == "gridExtent")
                m_gridExtent = uint32_t(std::clamp(std::stoi(val), 2, 512));
            else if (section == "tools" && key == "gridVisible")
                m_showGrid = std::stoi(val) != 0;
            // [scratch] dir retired: no scratch disk anymore (the cache
            // is project-owned) — a stale entry is ignored.
            else if (section == "project" && key == "dir")
                m_projectRoot = val;
            // [renderQuality] retired: the GI/shadow renderer knobs are
            // SESSION-ONLY now (live on the WYSIWYG view, nothing saved);
            // a stale prefs section falls through ignored.
            // Recents (most recent first; recentN index-ordered).
            else if (section == "projects" && key.rfind("recent", 0) == 0 && key.size() > 6) {
                const int idx = std::atoi(key.c_str() + 6);
                if (idx >= 0 && idx < 12 && !val.empty()) {
                    if (size_t(idx) >= m_recentProjects.size())
                        m_recentProjects.resize(size_t(idx) + 1);
                    m_recentProjects[size_t(idx)] = val;
                }
            }
            // preview key retired: the editor passes are the
            // viewport driver unconditionally (no toggle to persist).
        } catch (...) {
            // corrupt value: keep the default
        }
    }
}

void EditorApp::SavePrefs() {
    if (m_sessionFeed.receive)
        return;
    if (m_prefsPath.empty())
        return;
    std::filesystem::create_directories(std::filesystem::path(m_prefsPath).parent_path());
    std::ofstream out(m_prefsPath);
    if (!out)
        return;
    out << "# Tourmaline Editor prefs (dock layout: editor.imgui.ini)\n";
    out << "[appearance]\ntheme=" << themeNames[m_theme] << "\n";
    out << "[tools]\nsel=" << int(m_selMode) << "\ngizmo=" << int(m_gizmoMode)
        << "\nmode=" << int(m_mode) << "\ngridCell=" << m_gridSize
        << "\ngridExtent=" << m_gridExtent << "\ngridVisible=" << int(m_showGrid) << "\n";

    if (!m_projectRoot.empty())
        out << "[project]\ndir=" << m_projectRoot << "\n";
    if (!m_recentProjects.empty()) {
        out << "[projects]\n";
        for (size_t i = 0; i < m_recentProjects.size(); ++i)
            out << "recent" << i << "=" << m_recentProjects[i] << "\n";
    }
}

bool EditorApp::OpenCacheDb() {
    m_cacheDb.Close();
    m_store.reset();
    m_texCacheAdapter.reset();
    // Project-only: the artifact cache lives in the project's
    // .tourmaline/ dir (cache.db + assets.db + pak/ per-class paks). Without
    // a project the cache stays off — imports/cooks still work (the
    // cache only accelerates processing, never gates it).
    if (m_projectRoot.empty()) {
        Log("Artifact cache off — no project open (File > New / Open "
            "Project...).");
        return false;
    }
    std::string root = ProjectArtifactDir();
    root = smvk::cache::EnsureRegistryRoot(root);
    if (root.empty()) {
        Log("Artifact cache unavailable (cannot create '" + ProjectArtifactDir() +
                "') — cache disabled for this "
                "session.",
            console::Level::Warning);
        return false;
    }
    const std::filesystem::path dbPath = std::filesystem::path(root) / "cache.db";
    std::string err;
    if (!m_cacheDb.Open(dbPath.generic_string(), err)) {
        Log("Artifact cache db open failed: " + err, console::Level::Warning);
        return false;
    }
    m_store = std::make_unique<smvk::cache::ArtifactStore>(root, m_cacheDb);
    m_texCacheAdapter = std::make_unique<StoreArtifactCacheAdapter>(*m_store);
    std::string cerr;
    const uint64_t count = m_cacheDb.Count(cerr);
    Log("Artifact cache: " + root + " (cache.db ready, " + std::to_string(count) +
            " artifact(s) registered)" + " [project '" + m_projectName + "']",
        console::Level::Trace);
    // Editor VFS: register the registry class paks (the cooked-resource
    // overlay the display path resolves through). ONLY tour + registry
    // mount here — never the release content tree (editor -> release
    // is one-way; reading content/paks back would feed stale cooked
    // content into authoring). The scene class is consumed by the
    // App (its own --pak VFS), not by this overlay; these are the
    // resource classes.
    for (const char* klass : {"texture", "mesh", "material", "light", "camera"}) {
        std::vector<uint8_t> img;
        std::string rerr;
        if (!m_store->ReadPakImage(klass, img, rerr))
            continue; // no artifacts of this class yet
        auto image = std::make_shared<const std::vector<uint8_t>>(std::move(img));
        std::string berr;
        auto backend = tour::PakBackend::Open(image, std::string("registry-") + klass, berr);
        if (!backend)
            continue; // stale/corrupt class pak: cache, disposable
        const std::string name = std::string("registry-") + klass;
        m_editorVfs.Unmount(name);
        m_editorVfs.Mount(backend, 20, name);
        Log("Editor VFS: '" + name + "' registered (cooked " + std::string(klass) + " artifacts).",
            console::Level::Trace);
    }
    return true;
}

void EditorApp::CloseScene() {
    if (!AllowHullReplacement())
        return;
    EndBrush(tour::brush::StrokeEnd::Commit);
    RestoreIsolation();
    CancelReferenceRender();
    m_referenceHaveImage = false;
    m_referencePath.clear();
    m_referenceStatus = "No reference render yet";
    StopGamePlay();
    if (!m_world)
        return;
    SavePrefs();
    // Never persist temporary prefab live-preview transforms into the
    // parent document; restore the original source state first.
    RestorePrefabPreview();
    // Commit the live scene BEFORE clearing its world. Previously this
    // save ran after m_world.reset(), making SaveTourTo a no-op.
    if (TourDirty() && !TourTarget().empty())
        SaveTour();
    m_bakeGiCookGuid.clear();
    m_bakeCubemapGuid.clear();
    m_recoverRequested = m_recoverArmed = false;
    ++m_tcpScene;
    m_world.reset();
    m_probeNames = {};
    m_probeContact.reset();
    m_probeStatus = nullptr;
    if (m_tool == Tool::Probe)
        m_tool = Tool::Select;
    m_workspace = Workspace::Assets;
    // The material-page thumbnails' bindings reference the cluster's
    // texture views — the pool dies with the world (see TextureThumb).
    DropTextureThumbs();
    m_gltfPath.clear();
    m_gltfHostPath.clear();
    m_importImages.clear();
    m_hasSglm = false;
    m_sglmPath.clear();
    m_sglmStatus = "no atlas loaded";
    m_sglmBuf[0] = '\0';
    ClearSglmLayers();
    m_giVolumePreviews.clear();
    m_editorGiInjectedPaths.clear();
    m_wysiwygGiReloadPending = false;
    m_giVolumePreviewMode = 0;
    m_overrideRules.clear();
    m_nextOverrideId = 1;
    m_refPlaceholders.clear();
    m_refPlaceholders.shrink_to_fit();
    m_referenceLayout = {};
    m_pendingReference.reset();
    m_references.clear();
    m_materialAssets.clear(); // session pool-import records (fresh scene)
    m_textureAssets.clear();  // cookie/.texture pool imports (fresh scene)
    m_cookieRequest.reset();
    m_cookieDraft = {};
    m_cookieStatus.clear();
    m_lightCookieBakes.clear(); // fixture-cookie recipes (fresh scene)
    m_refPhCluster.clear();
    m_envCurrent = UINT32_MAX;
    m_materialFocus = UINT32_MAX;
    m_materialTrail.clear();
    ClearNonDagSelection();
    m_imageFocus = UINT32_MAX;
    m_sourceSlots.clear();
    m_placement.finishPaint(true);
    m_placement.forgetRayInputs();
    m_placement.paintStamps.clear();
    m_placement.graphs.clear();
    m_placement.extraSettings.clear();
    m_placement.active = 0;
    m_placement.nextGraph = 1;
    m_placement.selected = -1;
    m_placement.selectedLink = -1;
    m_placement.linkFrom = -1;
    m_placement.linkFromPin.clear();
    m_placement.pan[0] = 0.0f;
    m_placement.pan[1] = 0.0f;
    m_placement.undoStack.clear();
    m_placement.undoPos = -1;
    m_placement.preview = {};
    m_placement.showGraph = false;
    m_placement.showOverlay = true;
    m_placement.showRejected = true;
    m_landscape = {};
    m_terrainRefreshPending = false;
    m_tool = Tool::Select;
    m_brushPressed = false;
    m_dragVp = -1;
    m_transposeDrag = 0;
    m_transposeOwner = UINT32_MAX;
    m_terrainGroups.clear();
    m_map = {};
    for (auto& camera : m_editorCams)
        camera.terrainFocus.reset();
    m_mapSceneFocused = m_mapPainting = false;
    m_brushPath.count = 0;
    m_worldMapGroup = UINT32_MAX;
    m_outliner = {};
    m_pickBounds = {};
    m_textureDemand = {};
    m_multiPivot = {};
    m_revealNode = UINT32_MAX;
    m_deletedNodes.clear();
    m_images.clear();
    m_nextImageId = 1;
    m_refIssues.clear();
    m_refResolved.clear();
    m_defaultMatWorld = UINT32_MAX;
    ClearSelection();
    ClearHistory();
    SetTourDirty(false);
    Log("Scene closed.");
}

bool EditorApp::LoadGltfIntoWorld(const std::string& pathIn,
                                  const std::string& tourOverride,
                                  tour::Doc* definition,
                                  bool keepReferenceLayout) {
    if (!AllowHullReplacement())
        return false;
    StopGamePlay(); // all load funnels invalidate active gameplay
    // Empty path = sourceless tour (DEPRECATED source mechanism): no
    // source to import — an empty world whose geometry comes entirely
    // from references. tourOverride pins the reference lookup to the
    // opened tour file (otherwise <stem>.tour next to the source,
    // which does not exist here).
    // THE MESH IMPORTER redirect (the glTF privileges are gone): a
    // mesh source (.gltf/.glb/.obj) NEVER loads as a session — the
    // source routes through
    // the importer (derive-if-stale beside it, ImportMeshArtifactFor)
    // and the SESSION (m_gltfPath identity, the recorded definition
    // reference, SaveTour) names the derived .geometry. Every funnel
    // lands here: direct opens (OpenScene), tour-recorded sources
    // (OpenTourFile / ResolveTourSource) and reloads. A failed import
    // fails the load — NO source-session fallback (sources are
    // import-only; the cooker/baker/session build refuse them
    // outright).
    std::string path = pathIn;
    if (!path.empty()) {
        std::string ext = std::filesystem::path(path).extension().string();
        for (char& c : ext)
            c = char(std::tolower((unsigned char)c));
        if (smvk::assets::IsMeshSourceExtension(ext)) {
            const std::string artifact = ImportMeshArtifactFor(path);
            if (artifact.empty())
                return false; // logged (no source-session fallback)
            path = artifact;
        }
    }
    std::string loadPath = path;
    const bool directOpen = !path.empty(); // direct source open vs tour open
    // Texture-cache key scope for this import (GUID-namespaced when the
    // model lives in a project): identically-NAMED textures across models
    // stop thrashing the one (klass, uri) row. Nested reference imports
    // inherit this scope — consistent across sessions. Cleared at the end;
    // early returns are harmless (the next import re-scopes first).
    if (m_texCacheAdapter)
        m_texCacheAdapter->SetKeyScope(ProjectAssetGuid(loadPath));
    // The PARSE itself happens inside ApplySceneReferences (the import
    // system — per source, nested included); the editor never holds the
    // parsed model, its CPU geometry rides the clusters' retained uploads
    // and its image rows the importer records (m_importImages).
    if (m_worldBoundary)
        StopWysiwyg();
    WaitForDeviceIdle();
    // Fresh streamer per load: entries view the old cluster's stashed
    // payload bytes, so drop them before the world (and its clusters)
    // is replaced. GPU is idle, so teardown is safe.
    m_textureStreamer.reset();
    m_texHandleBySlot.clear();
    m_bindlessBySlot.clear();
    if (m_textureStreamingEnabled && m_texMode != TexMode::Full) {
        tour::TextureStreamerConfig streamCfg;
        streamCfg.budgetBytes = tour::config::GpuResidency().sizes.TextureWorkingSet();
        // Coarsest-only mode pins the floor to the single coarsest mip
        // with no demand and no hysteresis (one Update() decays all).
        streamCfg.minResidentMips = (m_texMode == TexMode::Coarse) ? 1 : 2;
        streamCfg.initialResidentDimCap = 512; // cheapest tail first
        // Editor retargets can synchronously decode/transcode KTX sources. Limit
        // the work burst when the camera moves through geometry.
        streamCfg.maxUpgradesPerFrame = 1;
        streamCfg.maxDowngradesPerFrame = 8;
        streamCfg.evictCooldownFrames = (m_texMode == TexMode::Coarse) ? 0 : 60;
        streamCfg.mipBias = 0.0f;
        // AUTHORING policy (see the config): the editor's clusters stash
        // SOURCE bytes by design (a foreign Basis .ktx2 rides the pool
        // verbatim until the cook converts it), so demand retargets that
        // re-decode the source MUST transcode in place (like the first
        // load does) — correct content with a hitch, never the pink
        // error texture. Cooked runs keep the default (refuse + pink).
        streamCfg.allowRetargetTranscode = true;
        m_textureStreamer = tour::MakeProcess<tour::TextureStreamer>(*m_context, streamCfg);
    }
    // The thumbnails' bindings reference the OLD world's cluster texture
    // views — the fresh world below orphans them (see TextureThumb).
    DropTextureThumbs();
    // A rebuilt world gets new clusters; no payload from the prior world
    // can be retired through the newly created scene's carrier.
    m_editorGiInjectedPaths.clear();
    // The parent world may be rebound while the prefab source remains
    // open (reference reload, project asset watcher, or another scene).
    // Drop temporary per-node preview ownership BEFORE node indices die;
    // the prefab boundary applies unsaved source poses to the new world.
    RestorePrefabPreview();
    RestoreIsolation(); // node ids and saved flags belong to the old scene
    m_recoverRequested = m_recoverArmed = false;
    SetTourDirty(false);
    ++m_tcpScene;
    m_world = tour::MakeProcess<tour::World>();
    // Destruction queues the old images and geometry ranges for later
    // frames. A full replacement must be able to reuse them immediately.
    if (m_worldBoundary)
        WaitIdleAndCollectRetiredResources();
    m_workspace = Workspace::World;
    // Asset-only sessions skip the static geometry heap. Allocate it
    // before any scene or prefab import can reach WorldPage::UploadMesh.
    tour::AllocateStaticVertexFmt(*m_context);
    tour::WorldPage& cluster = m_world->LoadPage(*m_context);
    // CPU geometry mirror (the editor's picking/UV/placement source):
    // every mesh this import lands keeps a retained MeshData
    // (WorldPage::GetRetainedUpload) — THE replacement for the old kept
    // tinygltf::Model (picking walks the world's asset registry).
    cluster.SetRetainUploads(true);
    // THE DEFINITION BUILD: the world assembles from the tour doc.
    // Reference #0 is the source glTF itself (a ROOT reference — no
    // placeholder, no namespace, cluster ids match a direct import
    // exactly); every other reference inlines beneath it; the command
    // log replays on top (below). No side imports: `path` non-empty
    // is a direct glTF open (its file IS the root reference's
    // source); empty means the opened tour carries the source.
    addNode(cluster.m_hierarchy, -1, 0); // empty scene root
    Log(std::string("Binding scene definition (textures: ") +
            (m_textureStreamer ? (m_texMode == TexMode::Coarse ? "coarsest-only" : "streaming")
                               : "full") +
            ")...",
        console::Level::Trace);
    if (!keepReferenceLayout)
        m_referenceLayout = {};
    m_references.clear();
    m_materialAssets.clear(); // rebuilt from the tour's records below
    m_textureAssets.clear();  // cookie/.texture imports (rebuilt below)
    m_refPlaceholders.clear();
    m_refPhCluster.clear();
    m_refIssues.clear();
    m_refResolved.clear();
    std::string rootSource; // bound source ("" = sourceless scene)
    {
        tour::Doc localDoc;
        auto& refDoc = definition ? *definition : localDoc;
        std::string refErr;
        std::vector<std::string> refWarns;
        // The tour FILE (never the autosave): recovery from an autosave
        // is an explicit user choice (recovery dialog), never silent.
        // An explicit tourOverride (definition-tour opens / temp
        // reloads) pins the lookup to that file; otherwise
        // <stem>.tour next to the source.
        std::filesystem::path masterTour = tourOverride.empty()
                                               ? std::filesystem::path(path)
                                               : std::filesystem::path(tourOverride);
        if (tourOverride.empty())
            masterTour.replace_extension(".tour");
        const std::string latestTour = masterTour.string();
        const bool haveDoc = definition || (!latestTour.empty() &&
                                            tour::LoadTour(latestTour, refDoc, refErr, &refWarns));
        if (haveDoc)
            for (auto& w : refWarns)
                Log(w, console::Level::Warning);
        // The root reference leads the definition. Direct opens carry
        // the source (the file the user opened wins over any recorded
        // variant); tour opens take the doc's root reference as-is.
        if (directOpen) {
            tour::ReferenceCmd rootRef{};
            rootRef.root = true;
            rootRef.parent = 0;
            rootRef.source = loadPath;
            // The root reference's GUID = the SOURCE CONTENT identity
            // (smvk::assets::SourceAssetGuid — the same one the derived
            // .meta records): project sessions and from-zero re-imports
            // agree on ONE identity. (The project DB's guid is separate
            // bookkeeping — the tex cache scope above; the artifact
            // identity is the source's, not the DB's.)
            rootRef.guid = smvk::assets::SourceAssetGuid(loadPath);
            rootRef.name = std::filesystem::path(loadPath).stem().string();
            if (haveDoc && !refDoc.references.empty() && refDoc.references[0].root)
                refDoc.references[0] = rootRef;
            else
                refDoc.references.insert(refDoc.references.begin(), rootRef);
        }
        if (!refDoc.references.empty()) {
            // Meshlets + LOD siblings at import (the live world renders
            // through the same GPU filter + LOD selection as cooked paks
            // - the editor view modes match the App's, and the F3/F5
            // views work on live worlds). Configs mirror the cooker
            // defaults (meshlets 64v/64t — the kMeshletMax constants —
            // and LOD ratios 60/30/12%) and ride
            // into every nested reference (ApplySceneReferences forwards
            // them). Kill-switches for giant imports
            // (TOURMALINE_EDITOR_MESHLETS=0 / TOURMALINE_EDITOR_LODS=0).
            smvk::MeshOptConfig importMeshOpt{}; // weld/cache/overdraw/fetch on
            importMeshOpt.generateLods = true;   // sibling blobs <base>/lodN
            smvk::MeshletConfig importMeshlets{};
            importMeshlets.enabled = true;
            if (const char* e = std::getenv("TOURMALINE_EDITOR_MESHLETS")) {
                if (std::atoi(e) == 0)
                    importMeshlets.enabled = false;
            }
            if (const char* e = std::getenv("TOURMALINE_EDITOR_LODS")) {
                if (std::atoi(e) == 0)
                    importMeshOpt.generateLods = false;
            }
            // Importer data out (see SourceImportImage): one row per
            // referenced image (loaded AND failed, users included) —
            // the path editor's texture rows replace the parsed model.
            m_importImages.clear();
            const size_t applied = ApplySceneReferences(
                cluster,
                refDoc,
                (loadPath.empty() ? masterTour : std::filesystem::path(loadPath))
                    .parent_path()
                    .generic_string(),
                m_context.get(),
                m_textureStreamer.get(),
                nullptr /* host files — cook-parity resolution */,
                importMeshOpt,
                importMeshlets,
                0,
                &m_refPhCluster,
                &m_refIssues,
                &m_refResolved,
                /*autoKtx=*/true,
                /*fileNodes=*/nullptr,
                /*artifactCache=*/m_texCacheAdapter.get(),
                /*guidResolver=*/&m_guidResolver,
                /*outImages=*/&m_importImages,
                // Content root: project-relative tour sources resolve
                // against the PROJECT tree first (the editor's own
                // convention — "a relative marker resolves against the
                // project root"), never the editor's CWD (the build dir
                // carries its own synced content/ copy that would win).
                /*contentRoot=*/m_projectRoot,
                nullptr,
                nullptr,
                &m_referenceLayout);
            Log("Definition: bound " + std::to_string(applied) + " reference subtree(s) (" +
                std::to_string(refDoc.references.size()) + " top-level).");
            // Editor-side mirror of the definition (save round-trip).
            m_references = refDoc.references;
            ResolvePrefabIds(m_references);
            if (m_references[0].root) {
                rootSource = m_references[0].source;
                // Canonical host path the source bound to (picking,
                // Run-in-App, rebinds).
                loadPath = (!m_refResolved.empty() && !m_refResolved[0].empty()) ? m_refResolved[0]
                                                                                 : rootSource;
            }
        }
    }
    // (Tour-opened scenes need no extra parse: the definition's imports
    // landed retained uploads + m_importImages rows; the source binds
    // inside ApplySceneReferences.)
    m_context->FlushUploads();
    Log("Resolving world...");
    if (m_world->pages.size() == 1 && !cluster.isDynamic)
        ReserveAuthoringSlots(m_world->m_hierarchy, cluster.m_hierarchy);
    m_world->ResolveAndFixup_pages();
    // (No LOD world-error finalize here anymore: sibling simplifyError
    // stays MESH-LOCAL (scale-free) in the cluster + the artifact, and the
    // renderer applies each INSTANCE's own world scale at pick time -
    // per-instance exact everywhere, including multi-reference worlds,
    // and immune to the cross-run compounding the cook-time scaling
    // pass had.)
    // Import geometry summary: meshlets + LOD chains feed the GPU filter
    // (F3 meshlets view, HZB culling) and the LOD selection (F5 view) on
    // live worlds, matching cooked paks.
    {
        uint32_t meshedMeshes = 0, meshletTotal = 0;
        cluster.staticMeshes.forEachHandle([&](tour::WorldPageStaticMeshHandle h) {
            if (const tour::StaticMesh* m = cluster.staticMeshes.get(h)) {
                if (m->meshlets && !m->meshlets->empty()) {
                    ++meshedMeshes;
                    meshletTotal += static_cast<uint32_t>(m->meshlets->meshlets.size());
                }
            }
        });
        uint32_t lodChains = 0, lodSiblings = 0;
        for (const smvk::LodInfo& li : m_world->meshLodInfos) {
            if (li.candidateCount > 1) {
                ++lodChains;
                lodSiblings += li.candidateCount - 1;
            }
        }
        char mbuf[256];
        std::snprintf(mbuf,
                      sizeof(mbuf),
                      "Import geometry: %u meshes with meshlets (%u meshlets), "
                      "%u LOD chains (%u siblings)",
                      meshedMeshes,
                      meshletTotal,
                      lodChains,
                      lodSiblings);
        Log(mbuf);
    }
    RebuildTexHandleMap();
    if (m_textureStreamer) {
        const tour::TextureStreamingStats stats = m_textureStreamer->GetStats();
        char sbuf[256];
        std::snprintf(sbuf,
                      sizeof(sbuf),
                      "Textures: %u streamed, resident %.1f MiB / full %.1f MiB (%u full-res)",
                      stats.textureCount,
                      double(stats.residentBytes) / (1024.0 * 1024.0),
                      double(stats.fullBytes) / (1024.0 * 1024.0),
                      stats.fullResidentCount);
        Log(sbuf);
    }

    // Scene identity: the opened path (direct opens keep their identity,
    // scheme paths included); tour opens take the definition's root
    // reference source.
    m_gltfPath = path.empty() ? rootSource : path;
    m_gltfHostPath = loadPath;
    m_hullIssue = nullptr;
    m_tourPath = TourPath(); // fresh scene: default target (save-as changes it)
    m_hasSglm = false;
    m_sglm = tour::SgLightmapAtlas{};
    m_sglmPath.clear();
    ClearSglmLayers();
    m_sglmStatus = "no atlas loaded (glTF source has no bake)";
    m_selected = UINT32_MAX;
    ClearHistory();
    m_landscape = {};
    m_terrainRefreshPending = false;
    m_tool = Tool::Select;
    m_placement.finishPaint(true);
    m_brushPressed = false;
    m_dragVp = -1;
    m_transposeDrag = 0;
    m_transposeOwner = UINT32_MAX;
    m_terrainGroups.clear(); // fresh world: stale group grids die with it
    m_map = {};
    m_mapSceneFocused = m_mapPainting = false;
    m_brushPath.count = 0;
    m_worldMapGroup = UINT32_MAX;
    m_outliner = {};
    m_pickBounds = {};
    m_textureDemand = {};
    m_multiPivot = {};
    m_revealNode = UINT32_MAX;
    m_deletedNodes.clear(); // fresh world: deletes die with it
    m_images.clear();       // fresh world: image defs die with it
    m_nextImageId = 1;
    // (m_refIssues/m_refResolved are NOT cleared here: the reference
    // bind above just filled them for THIS world — clearing would wipe
    // the panel's reporting. They reset at load start/close instead.)
    m_defaultMatWorld = UINT32_MAX;
    m_overrideRules.clear();
    m_nextOverrideId = 1;
    // Scene-backed env nodes are restored by LoadTour (tour env blocks);
    // only the selection resets here.
    m_envCurrent = UINT32_MAX;
    m_materialFocus = UINT32_MAX; // inspector navigation state
    m_materialTrail.clear();
    m_imageFocus = UINT32_MAX;
    ClearSelection();
    // A flat world has no synthetic parent. Use the actual merge result,
    // including retired slots, for references and for both directions of replay.
    m_sourceSlots.assign(m_world->m_hierarchy.hierarchy.size(), UINT32_MAX);
    if (!m_world->pageMergedNodes.empty()) {
        const auto& merged = m_world->pageMergedNodes.front();
        for (uint32_t slot = 0; slot < merged.size(); ++slot)
            if (merged[slot] < m_sourceSlots.size())
                m_sourceSlots[merged[slot]] = slot;
    }
    if (!m_refPhCluster.empty()) {
        m_refPlaceholders.clear();
        const auto& merged = m_world->pageMergedNodes.front();
        for (int cn : m_refPhCluster)
            m_refPlaceholders.push_back(size_t(cn) < merged.size() ? merged[size_t(cn)]
                                                                   : UINT32_MAX);
        m_refPhCluster.clear();
    }
    // Node indexing died with the kept glTF (picking resolves through the
    // world's asset registry + retained uploads); the tour replays next.
    Log("Loading tour...");
    if (definition) {
        m_tourPath = tourOverride;
        if (!ReplayTourDoc(*definition, m_gltfPath))
            return false;
    } else if (!tourOverride.empty()) {
        // Temp-doc reload (reference Reload): the snapshot — not the
        // on-disk file — is the document. No autosave offer either:
        // the temp already IS the latest working state.
        tour::Doc tmpDoc;
        std::string tmpErr;
        std::vector<std::string> tmpWarns;
        if (tour::LoadTour(tourOverride, tmpDoc, tmpErr, &tmpWarns)) {
            for (auto& w : tmpWarns)
                Log(w, console::Level::Warning);
            ReplayTourDoc(tmpDoc, path);
        } else {
            Log("reload snapshot unreadable (" + tmpErr + ") — falling back to the tour file.",
                console::Level::Warning);
            LoadTour();
            CheckAutosaveOffer();
        }
    } else {
        LoadTour(); // replays <stem>.tour into the undo stack when present
        // Auto-seed the exportSettings singleton (idempotent; a replayed
        // tour that already carries the node is untouched).
        EnsureExportSettingsNode();
        // A newer (or orphan) autosave never loads silently: offer recovery
        // as an explicit choice instead (recovery dialog).
        CheckAutosaveOffer();
    }
    // Reference checkbox = the placeholder visibility AUTHORITY, applied
    // AFTER the tour replay: disabled refs hide their subtrees (nodes
    // kept, ids stable — the per-frame visibility filters stop draws/
    // picks and the outliner drops the tree), enabled refs clear any
    // stale inherited/legacy hidden state (an old session's visibility
    // command must never outvote the checkbox). Runs here because the
    // placeholder WORLD ids (m_refPlaceholders) only resolve above.
    RebuildDisabledRefHides();
    // Texture relinks ride the SOURCE assets' .meta input plugs now (the
    // importer applies them during the definition build above) — no
    // post-import material-slot patching.
    // Bake-output probes for the live view extras (scene-id keyed, never
    // pak siblings — paks run in the App, not the editor).
    TryLoadSceneSglm();
    TryLoadGiVolumes();
    RebuildCookedLights();   // census + seeds the viewport sun from the scene
    EnsureDefaultMaterial(); // editor fallback material (editor://default)

    // Fit the default perspective camera to the scene bounds.
    const ::tour::Aabb bounds = m_world->ComputeSceneBounds();
    if (!m_landscape.loaded() && bounds.mx.x >= bounds.mn.x) {
        const glm::vec3 center = (bounds.mn + bounds.mx) * 0.5f;
        const float radius = glm::length(bounds.mx - bounds.mn) * 0.5f;
        SetupDefaultCameras();
        EditorCam& fitCam = m_editorCams[m_viewports[0].camIdx];
        fitCam.target = center;
        fitCam.dist = std::max(radius * 2.2f, 1.0f);
    }
    // Import finished: commit any texture-conversion artifacts the
    // import staged into the project's artifact cache (one pak grow
    // per touched class — a flush per import batch, not per texture).
    // Cache-off or an empty stage = a no-op.
    if (m_store && m_store->StagedCount() > 0) {
        const size_t stagedCount = m_store->StagedCount();
        std::string flushErr;
        if (m_store->Flush(flushErr))
            Log("Artifact cache: " + std::to_string(stagedCount) + " texture artifact(s) flushed.",
                console::Level::Trace);
        else
            Log("Artifact cache flush failed: " + flushErr +
                    " (artifacts stay staged; nothing is lost).",
                console::Level::Warning);
    }
    char buf[512];
    std::snprintf(buf,
                  sizeof(buf),
                  "Loaded '%s' (nodes=%zu meshes=%zu materials=%zu)",
                  path.c_str(),
                  m_world->m_hierarchy.hierarchy.size(),
                  m_world->meshLocations.size(),
                  m_world->materialLocations.size());
    Log(buf);
    // Import done: drop the texture-cache key scope (bare-uri keys for
    // anything importing outside this path).
    if (m_texCacheAdapter)
        m_texCacheAdapter->SetKeyScope({});
    return true;
}

std::string EditorApp::GuidResolverHook::PathForGuid(const std::string& guid) {
    if (!app.m_assetDb.IsOpen())
        return {};
    auto current = [&]() -> std::string {
        std::string path;
        if (!app.m_assetDb.PathForGuid(guid, path) || path.empty())
            return {};
        // A file can be replaced at exactly the old path between rescans.
        // Never bind a different prefab to an existing identity.
        if (std::filesystem::path(path).extension() == ".tour") {
            std::string actual, error;
            if (!app.InProjectDir(path) || !smvk::cache::ReadAssetMeta(path, actual, error) ||
                actual != guid)
                return {};
        }
        return path;
    };
    if (auto path = current(); !path.empty())
        return path;
    std::string err;
    smvk::cache::RescanStats stats;
    return app.m_assetDb.RescanProject(stats, err) ? current() : std::string{};
}

std::string EditorApp::SceneIdForHost() const {
    // Scene id (the open scene's stem; the resolved source
    // wins — paks never open here). Shared by the launch and the in-place
    // rebind (the GI bake loaders resolve gi/<id>.* through the
    // project-aware VFS).
    namespace fs = std::filesystem;
    if (!m_gltfHostPath.empty())
        return fs::path(m_gltfHostPath).stem().string();
    if (!m_gltfPath.empty())
        return fs::path(m_gltfPath).stem().string();
    return std::string("scene");
}

bool EditorApp::TryLoadSceneSglm() {
    m_hasSglm = false;
    m_sglm = tour::SgLightmapAtlas{};
    m_sglmPath.clear();
    // Candidate stems: the clusters' lightmap Gi bindings first (the
    // live-view rebind resolved the bake stems), then the scene id (the
    // stable bake-path convention). Candidate ROOTS mirror the binding
    // resolution: the project content first, the bundled content second.
    std::vector<std::string> stems;
    if (m_world) {
        for (const auto& clusterPtr : m_world->pages) {
            if (!clusterPtr)
                continue;
            for (const tour::GiBinding& b : clusterPtr->giBindings) {
                if (b.kind == tour::GiBinding::Kind::Lightmap && !b.name.empty() &&
                    std::find(stems.begin(), stems.end(), b.name) == stems.end())
                    stems.push_back(b.name);
            }
        }
    }
    const std::string stem = SceneIdForHost();
    if (!stem.empty() && std::find(stems.begin(), stems.end(), stem) == stems.end())
        stems.push_back(stem);
    std::vector<std::string> roots;
    if (!m_projectRoot.empty())
        roots.push_back(m_projectRoot);
    roots.push_back(m_runConfig.LooseContentRoot());
    std::vector<std::string> candidates;
    for (const std::string& r : roots) {
        for (const std::string& s : stems)
            candidates.push_back(
                (std::filesystem::path(r) / "gi" / (s + ".sglm")).lexically_normal().string());
    }
    for (const std::string& c : candidates) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(c, ec))
            continue;
        if (LoadSglm(c))
            return true;
    }
    // No atlas for THIS scene: drop any previous scene's GPU layers too.
    // The failure path used to leave them (and m_lmGpu) live, so F8 kept
    // rendering the PREVIOUS atlas over the new scene — a translucent
    // foreign texture misplaced on every model. The layers/textures are
    // per-scene state; a missing atlas must read as "no baked view",
    // not "the last one still counts".
    ClearSglmLayers();
    m_sglmStatus = "no baked atlas found for '" + stem + "' (tried " +
                   std::to_string(candidates.size()) + " paths)";
    return false;
}

bool EditorApp::LoadSglm(const std::string& sglmPath) {
    tour::SgLightmapAtlas atlas;
    std::string err;
    if (!tour::SgLightmapAtlas::ReadFile(sglmPath, atlas, err)) {
        m_hasSglm = false;
        m_sglmStatus = "sglm load failed: " + err;
        Log("Lightmap atlas load failed '" + sglmPath + "': " + err, console::Level::Error);
        return false;
    }
    m_sglm = std::move(atlas);
    m_sglmPath = sglmPath;
    m_hasSglm = true;
    std::snprintf(m_sglmBuf, sizeof(m_sglmBuf), "%s", sglmPath.c_str());
    uint32_t l5 = 0, l6 = 0, l9 = 0, l12 = 0;
    for (const auto& c : m_sglm.chunks) {
        if (c.lobeCount == 5)
            ++l5;
        else if (c.lobeCount == 6)
            ++l6;
        else if (c.lobeCount == 9)
            ++l9;
        else
            ++l12;
    }
    char buf[512];
    std::snprintf(buf,
                  sizeof(buf),
                  "Lightmap atlas '%s': %ux%u chunks=%zu (5:%u 6:%u 9:%u 12:%u) gpu=%.1f MiB",
                  sglmPath.c_str(),
                  m_sglm.width,
                  m_sglm.height,
                  m_sglm.chunks.size(),
                  l5,
                  l6,
                  l9,
                  l12,
                  double(m_sglm.GpuBytes()) / (1024.0 * 1024.0));
    m_sglmStatus = buf;
    Log(m_sglmStatus);
    UploadSglmLayers();
    return true;
}

void EditorApp::ClearSglmLayers() {
    for (auto& l : m_lmLayers)
        l = {};
    for (auto& s : m_lmLayerSlots)
        s = UINT32_MAX;
    m_lmLayerKind = 0;
    m_lmGpu = false;
}

// ---------------------------------------------------------------------------
// GI volume preview data (probes-only pivot). Loads the
// gi/<scene>.givolumemanifest + .givolume BAKE files (project content first,
// bundled content second — the same roots the live view's bindings
// resolve) and builds each volume's hull: the bake AABB (gridMin..
// gridMin + dims*spacing) clipped by the volume's plane set (3D
// Sutherland-Hodgman). The hull feeds the LIGHTING-mode view option
// (wireframe / translucent fill / probe grid — draw lives in
// DrawGiVolumePreviewOverlay (editor_viewports.cpp); the probe-grid data
// (strided sample + coverage counts) is built here alongside the hull.
// ---------------------------------------------------------------------------
bool EditorApp::TryLoadGiVolumes() {
    std::vector<GiVolumePreview> freshPreviews;
    namespace fs = std::filesystem;
    // The HARD identification (no stems, no manifests): each authored
    // GI volume carries its baked .givolume ON THE LIVE SCENE
    // (::tour::SceneGiVolume::bakeSource — the tour's giAsset givolume record, resolved
    // by ReplayTourDoc and kept current by the bake flows' stamp
    // read-back). Volumes without a binding = authored but never baked
    // (honest miss, named per volume). The binding paths are
    // content-relative VFS paths — resolved against the project root
    // (the content tree's owner), absolute host paths pass through.
    if (!m_world)
        return false;
    struct Bound {
        uint32_t node;
        std::string path;
    };
    std::vector<Bound> bound;
    for (const ::tour::GiVolumeRow& row : m_world->m_hierarchy.tables.giVolumes)
        if (!row.volume.bakeSource.empty())
            bound.push_back({row.node, row.volume.bakeSource});
    if (bound.empty()) {
        const bool hasGiVolumes = !m_world->m_hierarchy.tables.giVolumes.empty();
        Log(hasGiVolumes ? "Convex GI volumes: authored but none baked (bake via "
                           "Bake GI / the cook; the bake stamps the tour's giAsset "
                           "records)"
                         : "Convex GI volumes: none authored (Create > Convex volume "
                           "in LIGHTING)");
        return false;
    }
    // The project is a loose content provider. Discover and read through
    // ContentRegistry, the same resolver used by the deployed runtime:
    // no stem-based guesses or second filesystem/manifest scanner.
    tour::ContentRegistry content;
    std::string discoveryError;
    if (m_projectRoot.empty() ||
        !content.AddLooseOverride("editor-project", m_projectRoot, discoveryError)) {
        Log("GI content discovery unavailable: " + discoveryError, console::Level::Warning);
        return false;
    }
    // Stage an entire new generation before changing the borrowed
    // renderer's byte/binding channel. Invalid or missing replacements
    // must not discard the last valid GI set.
    if (m_world->pages.empty() || !m_world->pages.front())
        return false;
    std::vector<std::pair<std::string, std::vector<uint8_t>>> staged;
    int loaded = 0;
    for (const Bound& b : bound) {
        fs::path volPath(b.path);
        if (volPath.is_relative() && !m_projectRoot.empty())
            volPath = (fs::path(m_projectRoot) / volPath).lexically_normal();
        std::string err;
        const std::optional<std::vector<uint8_t>> bytes = content.ReadPath(b.path, err);
        if (!bytes) {
            Log("Convex volume discovery failed '" + b.path + "': " + err, console::Level::Error);
            continue;
        }
        tour::GiVolume vol;
        if (!vol.ReadFromMemory(*bytes, err)) {
            Log("Convex volume load failed '" + volPath.string() + "': " + err,
                console::Level::Error);
            continue;
        }
        if (vol.bc6hFormat && vol.coeffs.empty() && !vol.DecodeBc6hCoeffs(err)) {
            Log("Convex volume decode failed '" + b.path + "': " + err, console::Level::Error);
            continue;
        }
        GiVolumePreview pv;
        pv.name = volPath.stem().string();
        pv.priority = vol.def.priority;
        pv.gridMin = vol.gridMin;
        pv.gridMax = vol.gridMin + glm::vec3(vol.dims[0], vol.dims[1], vol.dims[2]) * vol.spacing;
        // Probe-grid preview data (the "Probes" cycle mode): full-volume
        // coverage counts + a strided sample lattice (the stride keeps
        // huge grids ImGui-cheap — 526k voxels draw as ~4k dots).
        {
            constexpr uint32_t kCvSampleCap = 4096;
            const uint32_t lobes = tour::kSgLobeCount;
            for (int a = 0; a < 3; ++a)
                pv.sampleStep[a] = 1;
            auto samples = [&]() {
                uint64_t n = 1;
                for (int a = 0; a < 3; ++a)
                    n *= (vol.dims[a] + pv.sampleStep[a] - 1) / pv.sampleStep[a];
                return n;
            };
            while (samples() > kCvSampleCap) {
                // Grow the step on the axis carrying the most samples.
                int worst = 0;
                for (int a = 1; a < 3; ++a)
                    if ((vol.dims[a] + pv.sampleStep[a] - 1) / pv.sampleStep[a] >
                        (vol.dims[worst] + pv.sampleStep[worst] - 1) / pv.sampleStep[worst])
                        worst = a;
                ++pv.sampleStep[worst];
            }
            for (int a = 0; a < 3; ++a)
                pv.sampleCount[a] = (vol.dims[a] + pv.sampleStep[a] - 1) / pv.sampleStep[a];
            pv.sampleState.assign(size_t(pv.sampleCount[0]) * pv.sampleCount[1] * pv.sampleCount[2],
                                  0);
            pv.sampleLum.assign(pv.sampleState.size(), 0.0f);
            pv.sampleLumMax = 1e-6f;
            auto lumOf = [&](const glm::vec3& c) {
                return 0.2126f * std::abs(c.r) + 0.7152f * std::abs(c.g) + 0.0722f * std::abs(c.b);
            };
            const uint32_t nx = vol.dims[0], ny = vol.dims[1];
            size_t si = 0;
            for (uint32_t z = 0; z < vol.dims[2]; z += pv.sampleStep[2])
                for (uint32_t y = 0; y < vol.dims[1]; y += pv.sampleStep[1])
                    for (uint32_t x = 0; x < vol.dims[0]; x += pv.sampleStep[0], ++si) {
                        // coeffs are voxel-major, lobe-minor:
                        // [(z*Ny + y)*Nx + x][lobe]. The per-sample SG
                        // value = the sum of the 9 lobe luminances (the
                        // [GIV] coeffs readout's scalar, so the preview
                        // ramp and the App's stderr stats agree).
                        const glm::vec3* c =
                            vol.coeffs.data() + (size_t((z * ny) + y) * nx + x) * lobes;
                        float lum = 0.0f;
                        uint8_t nz = 0;
                        for (uint32_t l = 0; l < lobes; ++l) {
                            const float ll = lumOf(c[l]);
                            lum += ll;
                            if (ll > 1e-6f)
                                nz = 1;
                        }
                        pv.sampleState[si] = nz;
                        pv.sampleLum[si] = lum;
                        pv.sampleLumMax = std::max(pv.sampleLumMax, lum);
                    }
            pv.probeSpacing = vol.spacing;
            pv.voxTotal = vol.VoxelCount();
            pv.voxNonzero = 0;
            const size_t vox = size_t(pv.voxTotal);
            for (size_t v = 0; v < vox; ++v) {
                const glm::vec3* c = vol.coeffs.data() + v * lobes;
                for (uint32_t l = 0; l < lobes; ++l)
                    if (glm::dot(c[l], c[l]) > 0.0f) {
                        ++pv.voxNonzero;
                        break;
                    }
            }
        }
        // Hull: start with the 6 AABB faces, clip every polygon by every
        // plane (inside: n.P + d <= 0). Orientation does not matter for
        // the preview (wireframe + X-ray fill).
        {
            const glm::vec3 mn = pv.gridMin, mx = pv.gridMax;
            const glm::vec3 q[8] = {
                {mn.x, mn.y, mn.z},
                {mx.x, mn.y, mn.z},
                {mx.x, mx.y, mn.z},
                {mn.x, mx.y, mn.z},
                {mn.x, mn.y, mx.z},
                {mx.x, mn.y, mx.z},
                {mx.x, mx.y, mx.z},
                {mn.x, mx.y, mx.z},
            };
            static const int kFaces[6][4] = {
                {0, 1, 2, 3},
                {5, 4, 7, 6},
                {4, 0, 3, 7},
                {1, 5, 6, 2},
                {3, 2, 6, 7},
                {4, 5, 1, 0},
            };
            std::vector<std::vector<glm::vec3>> polys;
            for (int f = 0; f < 6; ++f)
                polys.push_back(
                    {q[kFaces[f][0]], q[kFaces[f][1]], q[kFaces[f][2]], q[kFaces[f][3]]});
            for (const tour::GiVolumePlane& plane : vol.def.planes) {
                const auto inside = [&](const glm::vec3& p) {
                    return glm::dot(plane.normal, p) + plane.d <= 0.0f;
                };
                std::vector<std::vector<glm::vec3>> clipped;
                for (std::vector<glm::vec3>& poly : polys) {
                    if (poly.size() < 3)
                        continue;
                    std::vector<glm::vec3> out;
                    out.reserve(poly.size() + 1);
                    for (size_t i = 0; i < poly.size(); ++i) {
                        const glm::vec3& a = poly[i];
                        const glm::vec3& b = poly[(i + 1) % poly.size()];
                        const bool inA = inside(a), inB = inside(b);
                        if (inA)
                            out.push_back(a);
                        if (inA != inB) {
                            const float da = glm::dot(plane.normal, a) + plane.d;
                            const float db = glm::dot(plane.normal, b) + plane.d;
                            const float t = da / (da - db);
                            out.push_back(glm::mix(a, b, std::clamp(t, 0.0f, 1.0f)));
                        }
                    }
                    if (out.size() >= 3)
                        clipped.push_back(std::move(out));
                }
                polys = std::move(clipped);
                if (polys.empty())
                    break;
            }
            pv.polys = std::move(polys);
        }
        glm::vec3 centroidSum(0.0f);
        int centroidCount = 0;
        for (const auto& poly : pv.polys)
            for (const glm::vec3& p : poly) {
                centroidSum += p;
                ++centroidCount;
            }
        pv.center = centroidCount > 0 ? centroidSum / float(centroidCount) : pv.gridMin;
        freshPreviews.push_back(std::move(pv));
        staged.emplace_back(b.path, *bytes);
        ++loaded;
    }
    if (loaded != static_cast<int>(bound.size())) {
        Log("Convex GI volumes: " + std::to_string(loaded) + "/" + std::to_string(bound.size()) +
            " decoded; keeping previous "
            "GI generation and previews");
        return false;
    }
    // Commit the complete generation only after the registry delivered
    // and the CPU validated every bound volume.
    tour::WorldPage& carrier = *m_world->pages.front();
    for (const std::string& stale : m_editorGiInjectedPaths)
        carrier.RemoveBakePayload(stale);
    m_editorGiInjectedPaths.clear();
    carrier.giBindings.erase(std::remove_if(carrier.giBindings.begin(),
                                            carrier.giBindings.end(),
                                            [](const tour::GiBinding& b) {
                                                return b.kind == tour::GiBinding::Kind::GiVolume;
                                            }),
                             carrier.giBindings.end());
    for (auto& entry : staged) {
        carrier.AddBakePayload(entry.first, std::move(entry.second));
        carrier.RegisterGiBinding(tour::GiBinding::Kind::GiVolume, entry.first);
        m_editorGiInjectedPaths.push_back(entry.first);
    }
    m_giVolumePreviews = std::move(freshPreviews);
    if (loaded > 0) {
        Log("Convex GI volumes: loaded " + std::to_string(loaded) +
            " from the scene's giAsset bindings (J in LIGHTING toggles " + "the preview)");
        return true;
    }
    return false;
}

void EditorApp::UploadSglmLayers() {
    // GPU mirror of the CPU atlas for the F8 baked-irradiance view (App
    // parity): the sglm v3 BC6H payload uploads verbatim as one
    // BC6H_UFloat texture per lobe (kind 1); v1/v2 files go through
    // SgLightmapAtlas::PackGpuLayers into 9 RGBA16F stream layers
    // (kind 0). Without a device (pre-Initialize) the CPU atlas still
    // serves the stats panel; the layers upload on the next LoadSglm.
    ClearSglmLayers();
    if (!m_context || !m_hasSglm || m_sglm.chunks.empty() || m_sglm.width == 0 ||
        m_sglm.height == 0)
        return;
    const bool bc6h = m_sglm.compression != tour::SgLightmapCompression::Uncompressed;
    if (bc6h) {
        const size_t blockBytes = size_t(m_sglm.width / 4) * (m_sglm.height / 4) * 16;
        for (uint32_t l = 0; l < m_sglm.bc6hLobes; ++l) {
            smvk::ImageCreateInfo ci{};
            ci.extent = {m_sglm.width, m_sglm.height, 1};
            ci.format = smvk::Format::BC6H_UFloat;
            ci.usage = smvk::ImageUsage::Sampled | smvk::ImageUsage::TransferDst;
            ci.mipLevels = 1;
            ci.arrayLayers = 1;
            ci.name = "editor sglm bc6h lobe";
            m_lmLayers[l] =
                m_context->CreateTexture(ci, m_sglm.bc6hBlocks.data() + size_t(l) * blockBytes);
            if (m_lmLayers[l].empty()) {
                Log("Lightmap BC6H upload failed at lobe " + std::to_string(l),
                    console::Level::Error);
                ClearSglmLayers();
                return;
            }
            m_lmLayerSlots[l] = m_context->GetTextureBindlessIndex(m_lmLayers[l]);
        }
        m_lmLayerKind = 1;
    } else {
        std::vector<uint16_t> layers[tour::kLightmapLayerCount];
        m_sglm.PackGpuLayers(layers);
        for (uint32_t t = 0; t < tour::kLightmapLayerCount; ++t) {
            smvk::ImageCreateInfo ci{};
            ci.extent = {m_sglm.width, m_sglm.height, 1};
            ci.format = smvk::Format::RGBA16_Float;
            ci.usage = smvk::ImageUsage::Sampled | smvk::ImageUsage::TransferDst;
            ci.mipLevels = 1;
            ci.arrayLayers = 1;
            ci.name = "editor sglm atlas layer";
            m_lmLayers[t] = m_context->CreateTexture(ci, layers[t].data());
            if (m_lmLayers[t].empty()) {
                Log("Lightmap GPU upload failed at layer " + std::to_string(t),
                    console::Level::Error);
                ClearSglmLayers();
                return;
            }
            m_lmLayerSlots[t] = m_context->GetTextureBindlessIndex(m_lmLayers[t]);
        }
        m_lmLayerKind = 0;
    }
    m_lmGpu = true;
    char buf[256];
    std::snprintf(buf,
                  sizeof(buf),
                  "Lightmap GPU: %s %ux%u (%.1f MiB, F8 = baked view)",
                  bc6h ? "BC6H, per-lobe" : "9x RGBA16F",
                  m_sglm.width,
                  m_sglm.height,
                  double(m_sglm.GpuBytes()) / (1024.0 * 1024.0));
    Log(buf);
}

void EditorApp::UpdateTextureStreaming(smvk::Extent2D renderExtent) {
    brush_trace::Span stream(&brush_trace::Sample::streaming);
    if (!m_textureStreamingEnabled || !m_textureStreamer || !m_world)
        return;
    const uint32_t streamFrame = static_cast<uint32_t>(m_frameCounter);
    // Handle-based demand (NOT RequestMipsByDistance: that matches caller
    // keys against bindless slots, but MaterialValues::textures stores RHI
    // pool indices — equal only by creation-order coincidence. Resolving
    // the live handle per slot is exact either way). Coarsest-only mode
    // files no demand so Update() decays everything to the 1-mip floor.
    if ((m_frameCounter & 3u) == 0u && m_texMode == TexMode::Streaming &&
        !m_texHandleBySlot.empty()) {
        brush_trace::Span demand(&brush_trace::Sample::demand);
        const auto minDist = m_textureDemand.BySlot(*m_world, EditorCamEye(ActiveCam()));
        // Per-entry chain shape for the mip math (fresh each demand tick;
        // entries only change on retarget, ~15 Hz scan over a few hundred).
        std::unordered_map<uint64_t, std::pair<uint32_t, uint32_t>> chain;
        chain.reserve(256);
        for (const auto& d : m_textureStreamer->GetEntriesDebug()) {
            const uint64_t key = (static_cast<uint64_t>(d.handleGen) << 32) | d.handleIndex;
            const uint32_t baseLong = std::max(d.residentWidth << std::min(d.residentBase, 24u),
                                               d.residentHeight << std::min(d.residentBase, 24u));
            chain[key] = {d.fullMips, std::max(baseLong, 1u)};
        }
        const float fovY = glm::radians(kEditorFovYDeg);
        const float bias = m_textureStreamer->GetConfig().mipBias;
        for (const auto& [slot, dist] : minDist) {
            auto hit = m_texHandleBySlot.find(slot);
            if (hit == m_texHandleBySlot.end() || hit->second.empty())
                continue;
            const uint64_t key =
                (static_cast<uint64_t>(hit->second.gen()) << 32) | hit->second.index();
            auto cit = chain.find(key);
            if (cit == chain.end())
                continue;
            const uint32_t want =
                tour::TextureStreamer::WantedMipForDistance(cit->second.first,
                                                            cit->second.second,
                                                            dist,
                                                            static_cast<float>(renderExtent.height),
                                                            fovY,
                                                            2.0f,
                                                            bias);
            m_textureStreamer->RequestMip(hit->second, want, streamFrame);
        }
    }
    m_textureStreamer->Update(streamFrame);
    const tour::TextureStreamingStats stats = m_textureStreamer->GetStats();
    if (stats.upgradesLastUpdate > 0 || stats.downgradesLastUpdate > 0)
        m_context->FlushUploads();
}

void EditorApp::RebuildTexHandleMap() {
    m_texHandleBySlot.clear();
    m_bindlessBySlot.clear();
    if (!m_world || !m_context)
        return;
    uint32_t mismatched = 0;
    for (const auto& clusterPtr : m_world->pages) {
        if (!clusterPtr)
            continue;
        for (const auto& [uri, h] : clusterPtr->ListTextureUris()) {
            m_texHandleBySlot[h.index()] = h;
            const uint32_t bindless = m_context->GetTextureBindlessIndex(h);
            m_bindlessBySlot[h.index()] = bindless;
            if (bindless != h.index())
                ++mismatched;
        }
    }
    if (!m_texHandleBySlot.empty()) {
        char buf[256];
        std::snprintf(buf,
                      sizeof(buf),
                      "Texture slots: %zu registered, %u pool!=bindless%s",
                      m_texHandleBySlot.size(),
                      mismatched,
                      mismatched ? " (remapped at material upload)" : "");
        Log(buf);
    }
}

bool EditorApp::ApplyTexMode() {
    // A re-openable scene identity is required (the switch reimports; the
    // streamer must exist at import). Sourceless scenes have nothing to
    // reimport through.
    if (!m_world || m_gltfPath.empty()) {
        Log("Texture mode: only imported scenes can switch.");
        return false;
    }
    // The streamer must exist at import, so every switch reimports (the
    // tour file is current — every edit saves it — so edits replay back).
    Log("Texture mode switch: reimporting scene...");
    return OpenScene(m_gltfPath);
}

void EditorApp::DumpStreamerStats() {
    if (!m_textureStreamer) {
        Log("Streamer: none (full-resident textures).");
        return;
    }
    const tour::TextureStreamingStats stats = m_textureStreamer->GetStats();
    char buf[256];
    std::snprintf(
        buf,
        sizeof(buf),
        "Streamer: %u textures, resident %.1f MiB / full %.1f MiB, %u full-res (+%u/-%u last)",
        stats.textureCount,
        double(stats.residentBytes) / (1024.0 * 1024.0),
        double(stats.fullBytes) / (1024.0 * 1024.0),
        stats.fullResidentCount,
        stats.upgradesLastUpdate,
        stats.downgradesLastUpdate);
    Log(buf);
    auto entries = m_textureStreamer->GetEntriesDebug();
    uint32_t shown = 0;
    for (const auto& d : entries) {
        if (++shown > 12)
            break;
        std::snprintf(buf,
                      sizeof(buf),
                      "  %-40.40s base=%u want=%u %ux%u",
                      d.name.c_str(),
                      d.residentBase,
                      d.desiredBase,
                      d.residentWidth,
                      d.residentHeight);
        Log(buf);
    }
    if (entries.size() > 12) {
        std::snprintf(buf, sizeof(buf), "  ... +%zu more", entries.size() - 12);
        Log(buf);
    }
}

void EditorApp::UpdateCamera(float dt) {
    (void)dt;
    // The empty-selection orbit also uses an unmodified left drag.
    if (m_focusPick.armed || m_focusPick.dragging)
        return;
    // Orbit-only cameras (no WASD/QE fly: held movement keys leaked into
    // text fields and fought the editor). Navigate with Alt+LMB/MMB/RMB,
    // the wheel, and F / Shift+F framing. Everything acts on the ACTIVE
    // viewport's camera. ORTHOGRAPHIC cameras (Top/Side) keep their axis
    // lock: tumble is disabled so controls can never coerce them into
    // angled perspective-like views — only the Projection combo changes
    // the type. Ortho zoom scales the half-height.
    SetupDefaultCameras();
    // UV editor window retired — the wheel + MMB always drive the 3D
    // orbit camera (the canvas-hover gate went with the window).
    // Locked look-through: orbit navigation is parked while the active
    // viewport follows a live camera node (move the node via gizmo or
    // the transform inspector — the view tracks it). A lost node falls
    // back to orbit, where navigation works again.
    {
        BoundCameraPose locked{};
        if (BoundCameraPoseFor(m_activeVp, locked))
            return;
    }
    EditorCam& cam = ActiveCam();
    const float maxZoom =
        m_world && m_world->terrainSource.hasTerrain ? std::max(500.f, cam.farClip * .9f) : 500.f;
    // Docked Viewport is an ImGui window, not a tool: orbit gestures
    // still belong to the scene when its content is hovered.
    const bool sceneHovered = (!m_uiMode || m_dockViewportVisible) &&
                              (m_viewports[m_activeVp].hovered || m_dockViewportDragCaptured);
    // Match RecordMainPass: an old drag cannot bypass input capture
    // when a floating panel or popup is over the viewport.
    const bool imguiEats =
        !sceneHovered || (m_imgui && m_imgui->WantsCaptureMouse() &&
                          !(m_uiMode && m_dockViewportHovered && m_viewports[m_activeVp].hovered));
    if (imguiEats)
        return;
    const bool drag = !m_gizmoDragging && !m_transposeDrag && !m_brushPressed;
    const bool alt =
        m_input.isKeyHeld(tour::TOUR_KEY_LEFT_ALT) || m_input.isKeyHeld(tour::TOUR_KEY_RIGHT_ALT);
    const bool ctrl =
        m_input.isKeyHeld(tour::Key::LeftControl) || m_input.isKeyHeld(tour::Key::RightControl);
    const bool right = m_input.isMouseButtonHeld(tour::TOUR_MOUSE_BUTTON_RIGHT);
    const bool left = m_input.isMouseButtonHeld(tour::TOUR_MOUSE_BUTTON_LEFT);
    // A normal left press starts picking or box selection later in this
    // frame. Its accumulated hover delta must never start an orbit.
    const bool emptyOrbit = !BrushActive() && m_selected == UINT32_MAX && !m_vpBoxDragging &&
                            !m_input.isMouseButtonPressed(tour::TOUR_MOUSE_BUTTON_LEFT);
    OrbitGesture{float(m_input.getMouseDeltaX()),
                 float(m_input.getMouseDeltaY()),
                 float(m_input.getScrollDeltaY()),
                 drag && (right || (left && ((alt && !BrushActive()) || emptyOrbit))),
                 drag && alt && m_input.isMouseButtonHeld(tour::TOUR_MOUSE_BUTTON_MIDDLE),
                 drag && right && (ctrl || alt)}
        .apply(cam, maxZoom);
}

bool EditorApp::FrameBounds(const tour::Aabb& bounds) {
    const auto& vp = m_viewports[m_activeVp];
    BoundCameraPose bound;
    if (bounds.mx.x < bounds.mn.x || BoundCameraPoseFor(m_activeVp, bound) ||
        vp.viewMode == ViewMode::FlatUv0 || vp.viewMode == ViewMode::FlatUv1)
        return false;
    SetupDefaultCameras();
    auto& cam = ActiveCam();
    const float aspect = vp.rect.w > 0 && vp.rect.h > 0 ? float(vp.rect.w) / vp.rect.h : 1.f;
    const bool ortho = cam.type == EditorCam::Type::Orthographic;
    // Use a unit orbit for the basis so a previously distant target cannot
    // round away a short eye offset.
    auto basis = cam;
    basis.target = glm::vec3(0.f);
    basis.dist = 1.f;
    const auto fit = gizmo::FitBox((bounds.mx - bounds.mn) * .5f,
                                   glm::mat3(EditorCamView(basis)),
                                   aspect,
                                   cam.fovYDeg,
                                   cam.nearClip,
                                   cam.farClip,
                                   ortho);
    cam.terrainFocus.reset();
    cam.target = bounds.centroid();
    cam.dist = fit.distance;
    cam.farClip = fit.farClip;
    if (ortho)
        cam.orthoHalfH = fit.halfHeight;
    return true;
}

bool EditorApp::FrameSelection() {
    if (m_galleryWorld && m_prefabDocked) {
        AuthorTools().framing = Workshop::Frame::Pick;
        return true;
    }
    if (!m_world)
        return false;
    tour::Aabb bounds;
    if (SelectionBox(bounds))
        return FrameBounds(bounds);
    auto& cam = ActiveCam();
    if (m_landscape.loaded() && cam.terrainFocus) {
        // F after a terrain click frames the working patch. Never zoom out
        // from a close inspection. Shift+F still fits the whole document.
        const auto point = *cam.terrainFocus;
        const float local = BrushActive() ? BrushRadius(1.f) : 10.f;
        const bool ortho = cam.type == EditorCam::Type::Orthographic;
        if (m_viewports[m_activeVp].boundNode >= 0)
            return false;
        const float range = glm::distance(EditorCamEye(cam), point);
        cam.target = point;
        if (ortho)
            cam.orthoHalfH = std::min(cam.orthoHalfH, local * 1.25f);
        else
            cam.dist =
                std::min(std::max(cam.nearClip * 2.f, range),
                         std::max(cam.nearClip * 2.f,
                                  local * 1.25f / std::tan(glm::radians(cam.fovYDeg * .5f))));
        return true;
    }
    return FrameAll();
}

tour::Aabb EditorApp::NodeBox(uint32_t node) const {
    auto bounds = m_world->ComputeSubtreeBounds(node).world;
    if (bounds.mx.x < bounds.mn.x && node < m_world->m_hierarchy.globalTransform.size())
        bounds.expand(glm::vec3(m_world->m_hierarchy.globalTransform[node][3]));
    return bounds;
}

bool EditorApp::SelectionBox(tour::Aabb& bounds) {
    if (!m_world || !tour::IsLiveSlot(m_world->m_hierarchy, m_selected))
        return false;
    if (m_selection.size() <= 1) {
        bounds = NodeBox(m_selected);
        return bounds.mn.x <= bounds.mx.x;
    }
    const auto& scene = m_world->m_hierarchy;
    auto& pivot = m_multiPivot;
    if (pivot.topology != m_world->gpuSceneTopologyRevision ||
        pivot.geometry != m_world->meshBoundsRevision ||
        pivot.transforms != scene.globalTransformRevision || pivot.roots != m_selection) {
        // Overlapping selections share descendants. Mark on visit, including
        // each root itself, and visit every mesh at most once.
        constexpr uint8_t visited = 1, hasGeometry = 2;
        std::vector<uint8_t> seen(scene.hierarchy.size());
        std::vector<uint32_t> pending(m_selection);
        pivot.bounds = tour::Aabb::empty();
        while (!pending.empty()) {
            const uint32_t n = pending.back();
            pending.pop_back();
            if (!tour::IsLiveSlot(scene, n) || (seen[n] & visited))
                continue;
            seen[n] |= visited;
            for (int c = scene.hierarchy[n].firstChild; c >= 0; c = scene.hierarchy[c].nextSibling)
                pending.push_back(uint32_t(c));
            const auto* row = FindMesh(scene, n);
            const auto* mesh = row ? m_world->GetMesh(row->mesh) : nullptr;
            if (mesh && n < scene.globalTransform.size()) {
                const auto& g = mesh->geometry;
                const tour::Aabb box{g.aabbMin, g.aabbMax};
                const auto transformed = box.transformed(scene.globalTransform[n]);
                if (transformed.mn.x > transformed.mx.x)
                    continue;
                pivot.bounds.expand(transformed);
                // A selected locator without mesh descendants contributes its
                // origin even in a mixed selection. Avoid dragging a populated
                // group's distant parent origin into its actual geometry.
                for (uint32_t p = n; p < seen.size() && !(seen[p] & hasGeometry);
                     p = uint32_t(scene.hierarchy[p].parent))
                    seen[p] |= hasGeometry;
            }
        }
        for (auto node : m_selection)
            if (node < scene.globalTransform.size() && tour::IsLiveSlot(scene, node) &&
                !(seen[node] & hasGeometry))
                pivot.bounds.expand(glm::vec3(scene.globalTransform[node][3]));
        pivot.roots = m_selection;
        pivot.topology = m_world->gpuSceneTopologyRevision;
        pivot.geometry = m_world->meshBoundsRevision;
        pivot.transforms = scene.globalTransformRevision;
    }
    bounds = pivot.bounds;
    return bounds.mn.x <= bounds.mx.x;
}

bool EditorApp::FrameAll() {
    if (m_galleryWorld && m_prefabDocked) {
        AuthorTools().framing = Workshop::Frame::All;
        return true;
    }
    return m_world && FrameBounds(m_world->ComputeLiveSceneBounds());
}

void EditorApp::DrawFrame() {
    if (m_tcpActions) {
        m_tcpPreview = {};
        m_tcpGpuRetired = {};
    }
    brush_trace::Frame brushFrame(m_frameCounter);
    // Optick: the editor frame's own orchestration split (update /
    // acquire / render / present / boundary wait / job pump) — the host
    // App::MainLoop owns the frame marker; these scopes break the
    // editor frame's CPU cost apart. The boundary wait especially: a
    // large spike that has nothing to do with rendering.
    SMVK_PROFILE_FUNCTION();
    // Frame-arena + dt live in the HOST loop (App::MainLoop resets the
    // arena + advances the clock every frame — see app.cpp).
    // Frame-time histogram hook (View menu only; zero cost while
    // disabled): the single record per editor frame.
    tour::profiler::RecordFrameTime(real_delta_time_s * 1000.0);
    daynight::Advance(m_dayNight, float(real_delta_time_s));
    {
        SMVK_PROFILE_SCOPE("Editor_Update");
        if (m_sessionFeed.receive)
            PollSessionFeed();
        Update();
    }
    // Dev crash-repro vehicle (TOURMALINE_EDITOR_OPEN_AT=
    // "<frame>:<file>[;<frame>:<file>...]"): opens scene files MID-LOOP at
    // the given frame indices — the exact open-DIALOG timing (the open
    // completes during a frame). Multiple entries
    // drive sequences (e.g. a plain open first, then a tour open over a
    // loaded scene — the user-crash shape). The --gltf CLI path opens
    // at Initialize time instead (before any present), so driver bugs
    // that need "presents happened before the open" never fire there.
    {
        struct OpenAt {
            int frame = -1;
            std::string path;
            bool done = false;
        };
        static std::vector<OpenAt> sOpens = []() {
            std::vector<OpenAt> out;
            const char* e = std::getenv("TOURMALINE_EDITOR_OPEN_AT");
            if (!e || !*e)
                return out;
            std::string spec(e);
            size_t pos = 0;
            while (pos < spec.size()) {
                const size_t semi = spec.find(';', pos);
                const std::string one =
                    spec.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos);
                pos = (semi == std::string::npos) ? spec.size() : semi + 1;
                const size_t colon = one.find(':');
                if (colon == std::string::npos || colon == 0)
                    continue;
                OpenAt o;
                o.frame = std::atoi(one.substr(0, colon).c_str());
                o.path = one.substr(colon + 1);
                if (o.frame >= 0 && !o.path.empty())
                    out.push_back(std::move(o));
            }
            return out;
        }();
        for (OpenAt& o : sOpens) {
            if (o.done || o.frame < 0 || int(m_frameCounter) != o.frame)
                continue;
            o.done = true;
            std::cerr << "[OPEN_AT] frame " << o.frame << ": opening '" << o.path
                      << "' (mid-loop, open-dialog timing)\n";
            std::fflush(stderr);
            OpenAnySceneFile(o.path);
            std::cerr << "[OPEN_AT] open returned\n";
            std::fflush(stderr);
        }
    }
    // Dev selection pin (TOURMALINE_EDITOR_SELECT=<node>|list, one-shot at
    // the first frame a world exists): headless box-vs-mesh diagnostics
    // (see the [SELBOX] trace in RecordGizmoPass) need a selection
    // without input. "list" prints every draw item's node + global
    // basis (the rotated-frame hunt). Absent = off.
    {
        static const char* selRaw = std::getenv("TOURMALINE_EDITOR_SELECT");
        static const bool selList = selRaw && std::strcmp(selRaw, "list") == 0;
        static const int selNode = selRaw ? std::atoi(selRaw) : -1;
        static bool selDone = false;
        if (!selDone && m_world && selRaw) {
            if (selList) {
                selDone = true;
                for (const auto& item : m_world->drawItems) {
                    const glm::mat4& g = m_world->m_hierarchy.globalTransform[item.node];
                    std::fprintf(stderr,
                                 "[SELLIST] node=%u parent=%d basis "
                                 "x=(%.3f,%.3f,%.3f) y=(%.3f,%.3f,%.3f) "
                                 "z=(%.3f,%.3f,%.3f)\n",
                                 item.node,
                                 m_world->m_hierarchy.hierarchy[item.node].parent,
                                 g[0][0],
                                 g[0][1],
                                 g[0][2],
                                 g[1][0],
                                 g[1][1],
                                 g[1][2],
                                 g[2][0],
                                 g[2][1],
                                 g[2][2]);
                }
                std::fflush(stderr);
            } else if (selNode >= 0 && selNode < int(m_world->m_hierarchy.hierarchy.size())) {
                selDone = true;
                m_selected = uint32_t(selNode);
                std::cerr << "[SELECT] dev pin: node " << selNode << " selected ("
                          << m_world->m_hierarchy.hierarchy.size() << " nodes)\n";
                std::fflush(stderr);
            }
        }
    }
    // Dev crash-repro vehicle #2 (TOURMALINE_EDITOR_OPEN_AT2="<frame>:
    // <file>"): same as OPEN_AT but fires AFTER the deferred block, so
    // the pending live-view launch consumes one frame LATER — the exact
    // dialog shape from the user's crash log (one editor frame renders
    // with the new world between the open and the launch).
    {
        struct OpenAt2 {
            int frame = -1;
            std::string path;
            bool done = false;
        };
        static std::vector<OpenAt2> sOpens = []() {
            std::vector<OpenAt2> out;
            const char* e = std::getenv("TOURMALINE_EDITOR_OPEN_AT2");
            if (!e || !*e)
                return out;
            const std::string spec(e);
            const size_t colon = spec.find(':');
            if (colon == std::string::npos || colon == 0)
                return out;
            OpenAt2 o;
            o.frame = std::atoi(spec.substr(0, colon).c_str());
            o.path = spec.substr(colon + 1);
            if (o.frame >= 0 && !o.path.empty())
                out.push_back(std::move(o));
            return out;
        }();
        for (OpenAt2& o : sOpens) {
            if (o.done || o.frame < 0 || int(m_frameCounter) != o.frame)
                continue;
            o.done = true;
            std::cerr << "[OPEN_AT2] frame " << o.frame << ": opening '" << o.path
                      << "' (post-deferred — launch lags one frame)\n";
            std::fflush(stderr);
            OpenAnySceneFile(o.path);
            std::cerr << "[OPEN_AT2] open returned\n";
            std::fflush(stderr);
        }
    }
    // Dev crash-repro vehicle #3 (TOURMALINE_EDITOR_AUTO_QUICKBAKE=<frame>):
    // fires CookCubemapsNow() (the cubemap-only quick bake, GiBaker
    // skipped) MID-LOOP at the given frame — the exact
    // "Update cubemaps now" button timing for headless repros (pairs
    // with OPEN_AT/OPEN_AT2 to have a scene loaded first).
    {
        static int sFrame = []() {
            const char* e = std::getenv("TOURMALINE_EDITOR_AUTO_QUICKBAKE");
            return (e && *e) ? std::atoi(e) : -1;
        }();
        static bool sDone = false;
        if (!sDone && sFrame >= 0 && int(m_frameCounter) == sFrame) {
            sDone = true;
            std::cerr << "[AUTO_QUICKBAKE] frame " << sFrame << ": cooking cubemaps\n";
            std::fflush(stderr);
            CookCubemapsNow();
            std::cerr << "[AUTO_QUICKBAKE] posted\n";
            std::fflush(stderr);
        }
    }
    // ---- frame sync: acquire -> editor passes -> present (the host pump
    // shape, driven editor-side for the custom frame flow). ----
    // The pump's REBUILD CHECK (the base DrawFrame's shape — the
    // sync-legal recreate boundary, BEFORE the acquire): the WM's
    // resize (the OnFramebufferResized flag) recreates the swapchain
    // HERE and the element stack's onResize rides it — the WorldLayer
    // invalidates the world renderer's swap mirrors (the inline
    // target's format-mirror + the swap views) with NOTHING in flight,
    // instead of the old mid-frame discovery. The boundary quiesce
    // below then drains the frames that were submitted under the old
    // swap before the next frame's chain re-ensure.
    // Compare requests, not the driver's active fallback. An unavailable
    // mode must not trigger a rebuild every frame. Coalesce with a resize.
    if (m_swapchain->FramebufferResized() || GetPresentMode() != m_swapchain->GetPresentMode()) {
        brush_trace::Span recreate(&brush_trace::Sample::recreate);
        SMVK_PROFILE_SCOPE_COLOR("Editor_SwapchainRecreate", Optick::Color::OrangeRed);
        m_swapchain->SetPresentMode(GetPresentMode());
        m_swapchain->Recreate();
        m_swapchain->ClearFramebufferResized();
        if (m_worldLayer) {
            const auto ext = m_swapchain->GetExtent();
            m_worldLayer->onResize(ext);
        }
    }
    smvk::Framebuffer fb{};
    {
        SMVK_PROFILE_SCOPE_COLOR("Editor_Acquire", Optick::Color::SteelBlue);
        brush_trace::Span acquire(&brush_trace::Sample::acquire);
        bool detailed = brush_trace::level() >= 2;
#if defined(DS_DEBUG_VIZ)
        detailed |= m_lightReport.active() && m_lightReport.performance;
#endif
        if (detailed != m_brushTimers) {
            m_swapchain->SetDetailedGpuPassTiming(detailed);
            m_brushTimers = detailed;
        }
        smvk::FrameAcquireTimings timings;
        fb = m_swapchain->AcquireFramebuffer(brush_trace::current ? &timings : nullptr);
        if (auto* sample = brush_trace::current) {
            sample->fence = timings.fenceMs;
            sample->readback = timings.readbackMs;
            sample->image = timings.imageMs;
        }
    }
    {
        if (fb.imageIndex >= 0 && brush_trace::current) {
            const auto gpu = m_swapchain->GetRetiredGpuTimings();
            brush_trace::current->retiredGpu = gpu.frameMs;
            if (brush_trace::level() >= 2 && m_frameCounter % 60 == 0) {
                for (const auto& pass : gpu.passes)
                    if (pass.valid)
                        std::fprintf(stderr,
                                     "[BrushPass] retiredAt=%llu ms=%.4f %s\n",
                                     static_cast<unsigned long long>(m_frameCounter),
                                     pass.milliseconds,
                                     pass.name.c_str());
            }
        }
        SMVK_PROFILE_RENDER("Editor_Render");
        if (fb.imageIndex >= 0) {
            RenderFrame(fb);
            if (m_tcpActions && fb.frameIndex < m_tcpGpuFlights.size()) {
                auto& slot = m_tcpGpuFlights[fb.frameIndex];
                m_tcpGpuRetired = slot;
                slot = {m_tcpPreview.scene, m_frameCounter, m_tcpPreview.mode};
                if (LiveViewViewport() == 0 && m_wysiwyg) {
                    slot.profile = m_previewUnlit ? "editing" : "full";
                    slot.scale = m_previewScale;
                }
            }
        }
    }
    {
        SMVK_PROFILE_SCOPE_COLOR("Editor_Present", Optick::Color::SteelBlue);
        brush_trace::Span present(&brush_trace::Sample::present);
        m_swapchain->EndAndPresentFramebuffer(fb);
        // ImGui's Vulkan backend owns independent swapchains for detached
        // tools. Render/present them after the main rendergraph submission.
        if (fb.imageIndex >= 0 && m_imgui && m_imgui->IsInitialized()) {
            SMVK_PROFILE_SCOPE_COLOR("Editor_PlatformWindows", Optick::Color::Orange);
            // Enable TOURMALINE_WINDOW_TIMING=1 to separate slow secondary
            // presents from main-frame rendering and GPU boundary drains.
            static const bool timing = [] {
                const char* e = std::getenv("TOURMALINE_WINDOW_TIMING");
                return e && std::atoi(e) != 0;
            }();
            const auto start = std::chrono::steady_clock::now();
            m_imgui->RenderPlatformWindows();
            if (m_sdlInput) {
                // SDL3 stores the window ID in PlatformHandle. Wait until
                // UpdatePlatformWindows has created the native host.
                const auto* host = StageHost();
                m_sdlInput->SetSceneWindow(
                    m_uiMode && m_dockViewportVisible && m_dockStageDetached
                        ? SDL_WindowID(reinterpret_cast<uintptr_t>(host->PlatformHandle))
                        : 0);
            }
            if (timing) {
                const auto ms = std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - start)
                                    .count();
                if (ms > 4.0)
                    std::fprintf(
                        stderr, "[WINDOW-TIMING] secondary platform windows %.2f ms\n", ms);
            }
        }
    }
    if (m_fixtureCapture)
        FinishFixtureCookie();
    // BOUNDARY QUIESCE (the frame-boundary-aware extent-change wait):
    // any frame that recreated (or queued a recreate of) the world
    // layer's inline target — the boundary half's extent drift, the
    // layer's onResize (the pump's rebuild above), the relaunch —
    // flags this. Waiting HERE (the frame boundary: the present landed,
    // every command buffer closed, nothing mid-recording) drains both
    // timelines (the swapchain's AND the graphics Submitter's that the
    // world's own readback submits ride) so the NEXT boundary settle's
    // chain destroys nothing in flight. The element tick sets the flag
    // from UpdateWysiwygBoundary/onResize; the quiesce itself is a
    // conservative guard (the death needed more than this — see the
    // hunt record in docs/target_heap_packing.md).
    if (m_wysiwygBoundaryQuiesce) {
        // The frame-boundary device-idle drain — its own scope because
        // it can produce a large spike unrelated to actual rendering.
        SMVK_PROFILE_SCOPE_COLOR("Editor_BoundaryWait", Optick::Color::Red);
        m_wysiwygBoundaryQuiesce = false;
        const auto start = std::chrono::steady_clock::now();
        // The completed frame can leave a whole set of superseded render
        // targets in the retirement queue. A second resize before the
        // timeline margin elapses can otherwise exhaust the view shard.
        WaitIdleAndCollectRetiredResources();
        DropPrefabTexture(m_retiredPrefabTexture);
        if (const char* e = std::getenv("TOURMALINE_WINDOW_TIMING")) {
            if (std::atoi(e) != 0) {
                const auto ms = std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - start)
                                    .count();
                std::fprintf(stderr, "[WINDOW-TIMING] boundary device idle %.2f ms\n", ms);
            }
        }
    }
    // Fibers pump (main thread): deliver job completions (cook/bake
    // finish logic runs here, after the frame is presented).
    {
        SMVK_PROFILE_SCOPE("Editor_Pump");
        m_fibers.Pump();
        PollCookProcess();
        PollBakeProcess();
        PollTerrainCopy();
    }
    if (m_tcpConfig.port)
        PumpTcp();
}

void EditorApp::Log(const std::string& s, console::Level severity) {
    m_console.append(severity, s);
    // Keep trace collection available to the authenticated editor client
    // without forcing every trace through a flushed stream.
    if (severity <= m_console.level)
        std::fprintf(stderr, "[Editor] %s\n", s.c_str());
}

} // namespace editor
