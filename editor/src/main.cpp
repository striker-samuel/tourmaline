// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"
#include "editor_presentation.h"
#include <optional>
#include <string_view>

#include <Engine/Memory/alloc_config.h>
#include <Engine/Memory/memory.h>
#include <Engine/Rendergraph/dlss.h>        // DlssSetStartupEnabled (Streamline never loads here)
#include <Engine/Utils/shader_hot_reload.h> // the dev watched recompile (TOURMALINE_SHADER_RELOAD)
#include <Engine/Utils/shader_library.h>    // the engine shader mount (before the Live view)
#include <Engine/debug_log.h>               // SetTraceEnabled (mute engine dashboards)

#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>

#ifdef _WIN32
// ---------------------------------------------------------------------------
// Crash stack writer (Windows): a vectored exception handler that dumps the
// native call stack of fatal exceptions (AV etc.) to stderr AND
// tourmaline_fatal.log in the working directory. The editor is a GUI app with
// no console — without this, a first-chance access violation's stack is only
// visible under an attached VS debugger (dev crash-chasing sessions kept
// losing it: the observed device-death crashes surface as CPU-side AVs at
// different offsets per run depending on timing). Symbols need the PDB
// (Debug builds have it); Release still prints module+offset frames.
// The handler only OBSERVES (EXCEPTION_CONTINUE_SEARCH) — the default WER
// crash / VS first-chance break behave exactly as before.
// ---------------------------------------------------------------------------
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_video.h>
#include <dbghelp.h>
#include <shobjidl.h>
#include <windows.h>

namespace {

// The launcher supplies the desktop's identity. Never switch desktops or
// move another process's window. Fail closed if the target has gone away.
bool PlaceOnDesktop(SDL_Window* window, const GUID& target) {
    auto hwnd = static_cast<HWND>(SDL_GetPointerProperty(
        SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    if (!hwnd)
        return false;
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(init) && init != RPC_E_CHANGED_MODE)
        return false;
    IVirtualDesktopManager* manager = nullptr;
    HRESULT result =
        CoCreateInstance(CLSID_VirtualDesktopManager, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&manager));
    if (SUCCEEDED(result)) {
        result = manager->MoveWindowToDesktop(hwnd, target);
        GUID actual{};
        if (SUCCEEDED(result))
            result = manager->GetWindowDesktopId(hwnd, &actual);
        if (SUCCEEDED(result) && actual != target)
            result = E_FAIL;
        manager->Release();
    }
    if (SUCCEEDED(init))
        CoUninitialize();
    if (FAILED(result)) {
        std::fprintf(stderr,
                     "[Editor] Cannot open on requested desktop (0x%08lx)\n",
                     static_cast<unsigned long>(result));
        return false;
    }
    std::cerr << "[Editor] Verified virtual desktop before show\n";
    SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
    SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0");
    return true;
}

FILE* g_crashLog = nullptr;

void CrashLogOpen() {
    if (!g_crashLog)
        g_crashLog = std::fopen("tourmaline_fatal.log", "a");
}

void CrashLogPrintf(const char* fmt, ...) {
    va_list a1, a2;
    va_start(a1, fmt);
    va_copy(a2, a1);
    std::vfprintf(stderr, fmt, a1);
    if (g_crashLog)
        std::vfprintf(g_crashLog, fmt, a2);
    va_end(a1);
    va_end(a2);
}

// No C++ objects with destructors here (SEH + unwinding discipline).
// A VEH runs ON the faulting thread with the faulting stack still in
// place, so CaptureStackBackTrace sees the faulting call chain below a
// few handler frames (skipped).
void DumpStack() {
    void* frames[64]{};
    const WORD n = CaptureStackBackTrace(4, 60, frames, nullptr);
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    CrashLogOpen();
    CrashLogPrintf("[Crash] native stack (%u frames):\n", (unsigned)n);
    for (WORD i = 0; i < n; ++i) {
        DWORD64 off = 0;
        char symBuf[sizeof(SYMBOL_INFO) + 256]{};
        SYMBOL_INFO* sym = reinterpret_cast<SYMBOL_INFO*>(symBuf);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        const char* name = "???";
        if (SymFromAddr(GetCurrentProcess(), (DWORD64)frames[i], &off, sym) && sym->Name[0])
            name = sym->Name;
        DWORD lineOff = 0;
        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof(IMAGEHLP_LINE64);
        char where[96] = "";
        if (SymGetLineFromAddr64(GetCurrentProcess(), (DWORD64)frames[i], &lineOff, &line))
            std::snprintf(
                where, sizeof(where), " %s(%lu)", line.FileName, (unsigned long)line.LineNumber);
        HMODULE mod = nullptr;
        char modName[64] = "?";
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR)frames[i],
                               &mod) &&
            mod) {
            char buf[64];
            if (GetModuleFileNameA(mod, buf, sizeof(buf))) {
                const char* slash = std::strrchr(buf, '\\');
                std::snprintf(modName, sizeof(modName), "%s", slash ? slash + 1 : buf);
            }
        }
        CrashLogPrintf("[Crash]   #%02u %s!%s+0x%llx%s\n",
                       (unsigned)i,
                       modName,
                       name,
                       (unsigned long long)off,
                       where);
    }
    if (g_crashLog) {
        std::fflush(g_crashLog);
        std::fclose(g_crashLog);
        g_crashLog = nullptr;
    }
    std::fflush(stderr);
}

LONG WINAPI CrashHandler(EXCEPTION_POINTERS* ep) {
    if (!ep || !ep->ExceptionRecord)
        return EXCEPTION_CONTINUE_SEARCH;
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    // Only fatal faults (not C++ exceptions 0xE06D7363, not breakpoints
    // under a debugger, not MSVC asserts' fastfail which never get here).
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_IN_PAGE_ERROR &&
        code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_PRIV_INSTRUCTION &&
        code != EXCEPTION_STACK_OVERFLOW && code != 0xC0000409 /* stack buffer overrun / fastfail */
        && code != 0x80000004 /* SINGLE_STEP: the Dr0 graph write watchpoint */)
        return EXCEPTION_CONTINUE_SEARCH;
    // Hardware watchpoint report (see App::StartGraphWatchdog): Dr0 watches
    // an 8-byte WRITE on RenderGraph+32 (topoHeap_._Myproxy) during the
    // editor's first frame - a trap here is the STOMPER ITSELF: dump the
    // writer's RIP + registers + the written value + the writer's full
    // stack. Dr6 bit 0 (B0) confirms it is the Dr0 breakpoint.
    if (code == 0x80000004 && ep->ContextRecord && (ep->ContextRecord->Dr6 & 1)) {
        const uintptr_t wpAddr = static_cast<uintptr_t>(ep->ContextRecord->Dr0);
        uint64_t written = 0;
        __try {
            written = *reinterpret_cast<uint64_t*>(wpAddr);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        CrashLogOpen();
        CrashLogPrintf("[Crash] HW WATCHPOINT: WRITE to graph+32 (Dr0=%p) RIP=%p value=0x%llx\n",
                       (void*)wpAddr,
                       (void*)ep->ContextRecord->Rip,
                       (unsigned long long)written);
        CrashLogPrintf(
            "[Crash] writer context: rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx r8=%llx "
            "r9=%llx r10=%llx r11=%llx r12=%llx r13=%llx r14=%llx r15=%llx\n",
            (unsigned long long)ep->ContextRecord->Rax,
            (unsigned long long)ep->ContextRecord->Rbx,
            (unsigned long long)ep->ContextRecord->Rcx,
            (unsigned long long)ep->ContextRecord->Rdx,
            (unsigned long long)ep->ContextRecord->Rsi,
            (unsigned long long)ep->ContextRecord->Rdi,
            (unsigned long long)ep->ContextRecord->R8,
            (unsigned long long)ep->ContextRecord->R9,
            (unsigned long long)ep->ContextRecord->R10,
            (unsigned long long)ep->ContextRecord->R11,
            (unsigned long long)ep->ContextRecord->R12,
            (unsigned long long)ep->ContextRecord->R13,
            (unsigned long long)ep->ContextRecord->R14,
            (unsigned long long)ep->ContextRecord->R15);
        CrashLogPrintf("[Crash] THE STOMPER'S STACK:\n");
        DumpStack();
        // Keep the graph head evidence: also dump the first 48 bytes.
        {
            uint64_t head[6]{};
            uintptr_t graphBase = wpAddr - 32;
            __try {
                std::memcpy(head, (void*)graphBase, sizeof(head));
                CrashLogPrintf("[Crash] graph head after write: [%llx %llx %llx %llx %llx %llx]\n",
                               (unsigned long long)head[0],
                               (unsigned long long)head[1],
                               (unsigned long long)head[2],
                               (unsigned long long)head[3],
                               (unsigned long long)head[4],
                               (unsigned long long)head[5]);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
        if (g_crashLog) {
            std::fflush(g_crashLog);
            std::fclose(g_crashLog);
            g_crashLog = nullptr;
        }
        std::fflush(stderr);
        std::abort();
    }
    CrashLogOpen();
    CrashLogPrintf("[Crash] exception 0x%08lX at %p",
                   (unsigned long)code,
                   ep->ExceptionRecord->ExceptionAddress);
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2)
        CrashLogPrintf(" (AV %s at %p)",
                       ep->ExceptionRecord->ExceptionInformation[0] == 8 ? "execute"
                       : ep->ExceptionRecord->ExceptionInformation[0]    ? "write"
                                                                         : "read",
                       (void*)ep->ExceptionRecord->ExceptionInformation[1]);
    CrashLogPrintf("\n");
    // Null-call forensics: an EXECUTE at 0 (a call through a null/garbage
    // function pointer) leaves the CALLER's return address at [Rsp] in the
    // faulting context — CaptureStackBackTrace sees almost nothing there
    // (the skip eats the shallow frames), so dump the context's raw stack
    // words with symbols: the first module frame below the fault is the
    // caller of the null call.
    if (ep->ContextRecord) {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
        SymInitialize(GetCurrentProcess(), nullptr, TRUE);
        uintptr_t* sp = reinterpret_cast<uintptr_t*>(ep->ContextRecord->Rsp);
        for (int i = 0; i < 24; ++i) {
            uintptr_t v = 0;
            __try {
                v = sp[i];
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                break;
            }
            if (v < 0x10000ull || v > 0x7FFFFFFFFFFFull)
                continue; // not a code-looking address
            DWORD64 off = 0;
            char symBuf[sizeof(SYMBOL_INFO) + 256]{};
            SYMBOL_INFO* sym = reinterpret_cast<SYMBOL_INFO*>(symBuf);
            sym->SizeOfStruct = sizeof(SYMBOL_INFO);
            sym->MaxNameLen = 255;
            const char* name = "???";
            if (SymFromAddr(GetCurrentProcess(), (DWORD64)v, &off, sym) && sym->Name[0])
                name = sym->Name;
            HMODULE mod = nullptr;
            char modName[64] = "?";
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                       GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCWSTR)v,
                                   &mod) &&
                mod) {
                char buf[64];
                if (GetModuleFileNameA(mod, buf, sizeof(buf))) {
                    const char* slash = std::strrchr(buf, '\\');
                    std::snprintf(modName, sizeof(modName), "%s", slash ? slash + 1 : buf);
                }
            }
            CrashLogPrintf("[Crash]   ctx[rsp+%02d] %p %s!%s+0x%llx\n",
                           i * 8,
                           (void*)v,
                           modName,
                           name,
                           (unsigned long long)off);
        }
    }
    DumpStack();
    return EXCEPTION_CONTINUE_SEARCH;
}

void InstallCrashHandler() {
    AddVectoredExceptionHandler(1, &CrashHandler);
}

} // namespace
#endif // _WIN32

#ifndef _WIN32
// ---------------------------------------------------------------------------
// Crash stack writer (Linux): SIGSEGV/SIGBUS/SIGILL/SIGFPE/SIGABRT handlers
// that dump the glibc backtrace to stderr AND tourmaline_fatal.log in the
// working directory - the same evidence contract as the Windows VEH above
// (frame names need the symbol table: build with -g or run under gdb for
// full resolution; module+offset still narrows the fault). The handler
// re-raises with the default disposition afterward so exit status /
// core dumps behave exactly as without it.
// ---------------------------------------------------------------------------
#include <csignal>
#include <cstdarg>
#include <cstdlib>
#include <execinfo.h>

namespace {

FILE* g_crashLog = nullptr;

void CrashLogOpen() {
    if (!g_crashLog)
        g_crashLog = std::fopen("tourmaline_fatal.log", "a");
}

void CrashLogPrintf(const char* fmt, ...) {
    va_list a1, a2;
    va_start(a1, fmt);
    va_copy(a2, a1);
    std::vfprintf(stderr, fmt, a1);
    if (g_crashLog)
        std::vfprintf(g_crashLog, fmt, a2);
    va_end(a1);
    va_end(a2);
}

void DumpStack() {
    void* frames[64]{};
    const int n = backtrace(frames, int(std::size(frames)));
    char** syms = backtrace_symbols(frames, n);
    CrashLogOpen();
    CrashLogPrintf("[Crash] native stack (%d frames):\n", n);
    for (int i = 0; i < n; ++i)
        CrashLogPrintf("[Crash]   #%02d %s\n", i, syms ? syms[i] : "?");
    std::free(syms);
    if (g_crashLog) {
        std::fflush(g_crashLog);
        std::fclose(g_crashLog);
        g_crashLog = nullptr;
    }
    std::fflush(stderr);
}

extern "C" void CrashHandler(int sig) {
    CrashLogOpen();
    CrashLogPrintf("[Crash] signal %d (%s)\n", sig, strsignal(sig));
    DumpStack();
    // Restore the default disposition and re-raise: WER-equivalent
    // behavior (core dump / exit status) stays intact.
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}

void InstallCrashHandler() {
    std::signal(SIGSEGV, &CrashHandler);
    std::signal(SIGBUS, &CrashHandler);
    std::signal(SIGILL, &CrashHandler);
    std::signal(SIGFPE, &CrashHandler);
    std::signal(SIGABRT, &CrashHandler);
}

} // namespace
#endif // !_WIN32 (Linux crash-stack writer)

namespace {

void PrintUsage(const char* prog) {
    std::cout
        << "Usage: " << (prog ? prog : "Editor")
        << " --project <dir> [--scene <path.tour|.gltf>] [--out-pak <path.pak>]"
           " [--content-dir <dir>] [--display <n>] [--fullscreen] [--unlit | --matcap] [--strict]"
           " [--present fifo|mailbox|immediate|relaxed] [--max-fps N]"
           " [--editor-tcp PORT [--editor-tcp-actions [--editor-tcp-project]]]\n"
        << "  --editor-publish DIR shares transforms in a new local directory.\n"
        << "  --editor-follow DIR [--spectator-captures NEWDIR] watches matching scene copies "
           "read-only.\n"
        << "  --editor-tcp PORT enables local status on IPv4 loopback (0 for a free port).\n"
        << "  --editor-tcp-project also permits explicit project writes, including bake exports "
           "and registered clip cues.\n"
        << "  --editor-tcp-actions requires TOURMALINE_EDITOR_TCP_TOKEN (64 lowercase hex "
           "digits).\n"
        << "  --matcap[=clay|silver|terracotta] starts terrain relief inspection (Shift+F2).\n"
        << "  --unlit starts the primary viewport in fast editing mode (F2).\n"
        << "  --present selects the editor window presentation mode. Default is immediate (may "
           "tear).\n"
        << "  --max-fps limits interactive rendering to 1..1000 FPS. Default is 0 (uncapped).\n"
        << "  --display selects a connected display by number, starting at 1.\n"
        << "  --fullscreen fills that display at its current resolution.\n"
        << "  --project is REQUIRED: the editor never picks a project\n"
        << "  itself — EditorLauncher.exe owns selection (recents +\n"
        << "  New/Browse) and spawns this exe with --project.\n"
        << "  --scene opens any SOURCE scene at boot (the same dispatch\n"
        << "  as the open dialog: .tour replays the authored scene,\n"
        << "  .gltf/.glb runs the import funnel — glTF is import-only\n"
        << "  content and the editor is the importer). Cooked paks run\n"
        << "  in the App (the editor is the WYSIWYG authoring tool;\n"
        << "  pak opens are refused).\n"
        << "  --strict: resource-pool exhaustion ABORTS with a fatal\n"
        << "  diagnostic instead of degrading silently (dev/diagnosis;\n"
        << "  same as TOURMALINE_STRICT=1 — see AGENTS.md).\n";
}

tour::config::GpuMemoryProfile EditorGpuProfile() {
    using tour::config::GpuMemoryProfile;
    const char* value = std::getenv("TOURMALINE_EDITOR_GPU_PROFILE");
    if (!value || !*value || std::strcmp(value, "editor") == 0)
        return GpuMemoryProfile::Editor;
    if (std::strcmp(value, "runtime") != 0)
        std::fprintf(
            stderr, "[Editor] Unknown TOURMALINE_EDITOR_GPU_PROFILE='%s', using runtime\n", value);
    return GpuMemoryProfile::Runtime;
}

} // namespace

int main(int argc, const char* argv[]) {
    // InitMemory freezes the profile and per-heap overrides on first use.
    tour::config::MemCliOverrides memory{};
    memory.gpuProfile = EditorGpuProfile();
    tour::config::ApplyMemCliOverrides(memory);
    tour::InitMemory();
    // Mute the periodic engine dashboards ([GfxProbe]/[GfxFilter]
    // view + dispatch, [exposure] record/download — SMVK_TRACE_LOG):
    // the editor's terminal is interactive and these every-N-frame
    // status lines are noise there. The App / bench flows keep them
    // (they are the only per-run visibility into the live pipeline);
    // fault/warning lines stay unconditional here too.
    // TOURMALINE_TRACE=1 keeps them ON in the editor too — the live-view
    // hunt's window into the exposure/download machinery.
    if (!([] {
            const char* e = std::getenv("TOURMALINE_TRACE");
            return e && std::atoi(e) != 0;
        }()))
        smvk::SetTraceEnabled(false);
    // Disk pipeline cache OFF in the editor (see impl.cpp's
    // TOURMALINE_PIPELINE_CACHE_DIR contract — "off" = no disk seed or
    // save; the in-process pipeline-object dedup still runs): compute-pipeline
    // creation against a driver-seeded cache still crashes the driver on
    // some configurations (the blob validates — same driver/GPU — but
    // the driver faults on its own cached data anyway). The shipped App
    // keeps the cache (startup speed + bench determinism) on the
    // per-user cache path. An explicit user setting wins —
    // this only defaults when unset, so the cache can be re-enabled
    // for A/B runs without a rebuild.
    if (!std::getenv("TOURMALINE_PIPELINE_CACHE_DIR")) {
#ifdef _WIN32
        _putenv("TOURMALINE_PIPELINE_CACHE_DIR=off");
#else
        setenv("TOURMALINE_PIPELINE_CACHE_DIR", "off", 0);
#endif
    }
    // Async compute RE-ENABLED in the editor: the async-split G1/C submits
    // ride the RenderGraph's OWN split command buffers — G2 records into the
    // Framebuffer's splitCommandBuffer, which EndAndPresent submits with
    // the C-done wait — the host's main command buffer is never cut. The
    // old default-off (the mid-recording G1 submit argument) was a
    // hosted-era hazard. The churn-death bisect that once pointed here
    // ("reproduces with async OFF and one queue, vanishes under submission
    // serialization") was chasing SYMPTOMS of the real root cause, later
    // pinned by the VK_NV_device_diagnostic_checkpoints fault pinpoint:
    // the SSR ray counter's missing creation zero-fill (see ssr.h) — the
    // classify's atomic append started from whatever the allocator recycled
    // into the fresh 8-byte buffer. SERIALIZE=all "survived" by allocator
    // perturbation, not causally: serialized submission timings reshuffle
    // the suballocator's freed-page reuse, so the wild garbage value simply
    // didn't land in the tested window — the queue/split topology was never
    // implicated. TOURMALINE_ASYNC_COMPUTE=0 still kills the split for A/B
    // runs.
    // Crash stack writer (see the comment blocks above): FIRST, before any
    // subsystem init, so any boot-time fault is captured too.
    InstallCrashHandler();
    std::string contentDir;
    const char* scenePath = nullptr;
    const char* feed = nullptr;
    const char* captures = nullptr;
    bool follow = false;
    const char* outPak = nullptr;
    const char* projectDir = nullptr;
    editor::tcp::Config tcp;
    bool tcpActions = false;
    bool strict = false;
    bool fullscreen = false, unlit = false;
    std::optional<tour::TerrainMatCap::Finish> matCap;
    uint32_t display = 0;
    std::optional<unsigned> present, limit;
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        // --scene: the GENERIC source-scene open (any .tour or
        // .gltf/.glb — OpenAnySceneFile's exact dispatch). The old
        // glTF-named flag is GONE: glTF is import-only content, the
        // flag name was a format leak onto a generic surface.
        if (std::strcmp(a, "--scene") == 0 && i + 1 < argc) {
            scenePath = argv[++i];
        } else if (std::strncmp(a, "--scene=", 8) == 0) {
            scenePath = a + 8;
        } else if (std::strcmp(a, "--project") == 0 && i + 1 < argc) {
            projectDir = argv[++i];
        } else if (std::strncmp(a, "--project=", 10) == 0) {
            projectDir = a + 10;
        } else if (std::strcmp(a, "--content-dir") == 0 ||
                   std::strncmp(a, "--content-dir=", 14) == 0) {
            const char* dir = a[13] == '=' ? a + 14 : (i + 1 < argc ? argv[++i] : nullptr);
            if (!dir || !*dir || std::strncmp(dir, "--", 2) == 0) {
                std::cerr << "--content-dir requires a directory.\n";
                return EXIT_FAILURE;
            }
            contentDir = dir;
        } else if (std::strcmp(a, "--out-pak") == 0 && i + 1 < argc) {
            outPak = argv[++i];
        } else if (std::strncmp(a, "--out-pak=", 10) == 0) {
            outPak = a + 10;
        } else if ((std::strcmp(a, "--editor-publish") == 0 ||
                    std::strcmp(a, "--editor-follow") == 0) &&
                   !feed && i + 1 < argc) {
            follow = std::strcmp(a, "--editor-follow") == 0;
            feed = argv[++i];
        } else if (std::strcmp(a, "--spectator-captures") == 0 && !captures && i + 1 < argc) {
            captures = argv[++i];
        } else if (std::strcmp(a, "--editor-tcp") == 0 ||
                   std::strncmp(a, "--editor-tcp=", 13) == 0) {
            const char* port = a[12] == '=' ? a + 13 : (i + 1 < argc ? argv[++i] : "");
            if (!tcp.parsePort(port)) {
                PrintUsage(argv[0]);
                return EXIT_FAILURE;
            }
        } else if (std::strcmp(a, "--editor-tcp-actions") == 0 && !tcpActions) {
            tcpActions = true;
        } else if (std::strcmp(a, "--editor-tcp-project") == 0 && !tcp.projectWrites) {
            tcp.projectWrites = true;
        } else if (std::strcmp(a, "--unlit") == 0) {
            unlit = true;
            matCap.reset();
        } else if (std::strcmp(a, "--matcap") == 0 || std::strncmp(a, "--matcap=", 9) == 0) {
            using Finish = tour::TerrainMatCap::Finish;
            const std::string_view choice = a[8] ? a + 9 : "clay";
            if (choice == "clay")
                matCap = Finish::Clay;
            else if (choice == "silver")
                matCap = Finish::Silver;
            else if (choice == "terracotta")
                matCap = Finish::Terracotta;
            else {
                std::cerr << "Expected clay, silver or terracotta for --matcap.\n";
                return EXIT_FAILURE;
            }
            unlit = false;
        } else if (std::strcmp(a, "--present") == 0 || std::strncmp(a, "--present=", 10) == 0) {
            const char* value = a[9] == '=' ? a + 10 : (i + 1 < argc ? argv[++i] : "");
            const auto mode = editor::presentation::Parse(value);
            if (present || !mode) {
                std::cerr << "Provide one --present mode (fifo, mailbox, immediate or relaxed).\n";
                return EXIT_FAILURE;
            }
            present = mode;
        } else if (std::strcmp(a, "--max-fps") == 0 || std::strncmp(a, "--max-fps=", 10) == 0) {
            const char* value = a[9] == '=' ? a + 10 : (i + 1 < argc ? argv[++i] : "");
            const auto fps = editor::presentation::ParseLimit(value);
            if (limit || !fps) {
                std::cerr << "Provide one --max-fps limit in 0..1000.\n";
                return EXIT_FAILURE;
            }
            limit = fps;
        } else if (std::strcmp(a, "--fullscreen") == 0) {
            fullscreen = true;
        } else if (std::strcmp(a, "--display") == 0 || std::strncmp(a, "--display=", 10) == 0) {
            const char* value = a[9] == '=' ? a + 10 : (i + 1 < argc ? argv[++i] : "");
            const char* end = value + std::strlen(value);
            const auto [last, error] = std::from_chars(value, end, display);
            if (error != std::errc{} || last != end || !display) {
                std::cerr << "--display requires a positive display number.\n";
                return EXIT_FAILURE;
            }
        } else if (std::strcmp(a, "--strict") == 0) {
            // STRICT RESOURCES (see AGENTS.md): resource-pool exhaustion
            // aborts with a fatal diagnostic instead of degrading
            // silently. Dev/diagnosis flag — the default stays graceful
            // so editing sessions survive budget pressure.
            strict = true;
        } else if (std::strcmp(a, "--help") == 0 || std::strcmp(a, "-h") == 0) {
            PrintUsage(argv[0]);
            return EXIT_SUCCESS;
        } else {
            std::cerr << "Unknown argument: " << a << "\n";
            PrintUsage(argv[0]);
            return EXIT_FAILURE;
        }
    }
    // THE PROJECT ARG IS REQUIRED (the editor/launcher split): the editor
    // never picks a project itself — the launcher (EditorLauncher.exe)
    // owns selection (recents + New/Browse) and spawns this exe with
    // --project. The old in-editor blocking modal is gone with the flow.
    if ((feed && (!*feed || !scenePath || !*scenePath)) || (captures && (!follow || !*captures)) ||
        (follow && (tcpActions || std::getenv("TOURMALINE_EDITOR_BRUSH_REPLAY") ||
                    std::getenv("TOURMALINE_EDITOR_OPEN_AT")))) {
        std::cerr << "Transform sharing requires --scene. Spectators cannot edit or replay.\n";
        return EXIT_FAILURE;
    }
    if (tcp.projectWrites && !tcpActions) {
        PrintUsage(argv[0]);
        return EXIT_FAILURE;
    }
    if (tcpActions) {
        const auto* key = std::getenv("TOURMALINE_EDITOR_TCP_TOKEN");
        if (!key || !tcp.setToken(key)) {
            PrintUsage(argv[0]);
            return EXIT_FAILURE;
        }
        // Child processes launched from Editor must not inherit the control key.
#ifdef _WIN32
        _putenv_s("TOURMALINE_EDITOR_TCP_TOKEN", "");
#else
        unsetenv("TOURMALINE_EDITOR_TCP_TOKEN");
#endif
    }
    if (!projectDir || !*projectDir) {
        std::cerr << "Editor: no project (--project <dir> required; the "
                     "EditorLauncher picks one)\n";
        PrintUsage(argv[0]);
        return EXIT_FAILURE;
    }
    if (strict) {
        smvk::SetStrictResources(true);
        std::cerr << "[STRICT] resources: pool exhaustion will abort "
                     "with a diagnostic (see AGENTS.md)\n";
    }

    auto run = tour::RunConfig::Parse();
    if (!run.PrepareContentDir(contentDir))
        return EXIT_FAILURE;

    // NO NVIDIA Streamline in the editor (DLSS + Reflex/PCL): the editor is
    // the authoring tool, not a latency-sensitive game — it never loads the
    // SL interposer, so no SL proxy sits in its Vulkan call chain and no
    // DLSS/Reflex feature ever initializes. Must run BEFORE app.Run()
    // (App::Initialize consults the flag before DlssStartup / pointing volk
    // at the interposer; after that the decision is locked in). Same
    // contract as the App's --no-dlss. The shipped App keeps its DLSS.
    smvk::DlssSetStartupEnabled(false);

    // The engine shader library mounts BEFORE any graphics/editor Live
    // view initialization: the exe-relative engine-shaders.pak (the
    // mandatory production source) + the dev content/shaders/
    // override. Every later shader read (the Live view's full
    // WorldRenderer included) serves through it.
    tour::Init();
    // TOURMALINE_SHADER_RELOAD=1 (dev): arm the watched recompile
    // service — engine/shaders/ edits recompile in-process and land
    // in the dev override tree; the Live view's frame tick consumes
    // the change log. Never on by default.
    if (std::getenv("TOURMALINE_SHADER_RELOAD")) {
        namespace fs = std::filesystem;
        fs::path srcDir;
        if (const char* src = std::getenv("TOURMALINE_SHADER_RELOAD_SRC"))
            srcDir = fs::path(src);
        else
            srcDir =
                (fs::current_path() / ".." / ".." / ".." / "engine" / "shaders").lexically_normal();
        const std::string outDir =
            (fs::current_path() / "content" / "shaders").lexically_normal().generic_string();
        std::string rErr;
        if (!smvk::shader_reload::Start(srcDir.lexically_normal().generic_string(), outDir, rErr))
            std::cerr << "[shader-reload] not armed: " << rErr << "\n";
    }

    editor::EditorApp app;
#if defined(TOURMALINE_EDITOR_PLAY_V1_LINKED)
    app.SetGameEntry(&tourmaline_play_v1);
#elif defined(TOURMALINE_EDITOR_GAME_LINKED)
    app.SetGameEntry(&TourmalineEditorEntry);
#endif
    app.SetEditorGpuProfile(memory.gpuProfile == tour::config::GpuMemoryProfile::Editor);
    if (feed)
        app.ConfigureSessionFeed(feed, follow, captures);
    app.ConfigureTcp(std::move(tcp));
    if (unlit || matCap)
        app.StartEditingView(matCap);
    static_assert(int(smvk::PresentMode::Fifo) == 0 && int(smvk::PresentMode::Mailbox) == 1 &&
                  int(smvk::PresentMode::Immediate) == 2 &&
                  int(smvk::PresentMode::FifoRelaxed) == 3);
    // Editor-only defaults. Leave player hosts and benchmark pacing independent.
    app.SetPresentMode(present ? smvk::PresentMode(*present) : smvk::PresentMode::Immediate);
    app.SetMaxFps(limit.value_or(0u));
    app.SetFullscreen(fullscreen);
    app.SetStartupDisplay(display);
    if (!app.ConfigureBrushReplay(std::getenv("TOURMALINE_EDITOR_BRUSH_REPLAY"))) {
        std::cerr << "Brush replay requires TOURMALINE_EDITOR_PREFS_DIR and 1..1000 cycles "
                     "or tcp-assets, tcp, tcp-path, tcp-box, tcp-path-box or tcp-windows with "
                     "authenticated "
                     "editor actions.\n";
        return EXIT_FAILURE;
    }
#ifdef _WIN32
    if (const wchar_t* desktop = _wgetenv(L"TOURMALINE_EDITOR_DESKTOP_GUID"); desktop && *desktop) {
        GUID target{};
        if (FAILED(IIDFromString(desktop, &target)) || target == GUID_NULL) {
            std::cerr << "Invalid TOURMALINE_EDITOR_DESKTOP_GUID.\n";
            return EXIT_FAILURE;
        }
        app.SetWindowPlacement([target](SDL_Window* w) { return PlaceOnDesktop(w, target); });
    }
#endif
    app.SetHitchLogMs(run.hitchLogMs);
    // The REQUIRED project (checked above): the launcher's pick. Opens at
    // Initialize (replacing the old prefs auto-reopen + the modal).
    app.SetBootProject(projectDir, run);
    if (scenePath) {
        // Same dispatch as the open dialog (OpenAnySceneFile): .tour
        // files replay through the tour-open path instead of failing the
        // glTF import; also gives headless smoke runs the exact dialog
        // flow (crash repros must not diverge by entry point).
        const std::string entry = run.ResolveContentPath(scenePath);
        if (!app.OpenAnySceneFile(entry.c_str())) {
            std::cerr << "Editor: failed to queue scene '" << scenePath << "'\n";
            return EXIT_FAILURE;
        }
    }
    if (outPak)
        app.SetOutPak(outPak);
    try {
        if (!app.Run() || !app.BrushReplaySucceeded() || app.SessionFeedFailed())
            return EXIT_FAILURE;
    } catch (const std::exception& e) {
        std::cerr << "\nERROR: " << e.what() << std::endl;
        std::cerr << "\nPress Enter to exit...";
        std::cin.get();
        return EXIT_FAILURE;
    }
    tour::ShutdownMemory(); // footprint report (used/committed/reserved)
    return EXIT_SUCCESS;
}
