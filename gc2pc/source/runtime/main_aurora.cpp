#ifndef GAME_NAME
#define GAME_NAME "game"
#endif
/* Windowed entry point: loads settings + the translated game image, then runs the recompiled game. */
/* standard headers first: they must not be pulled in inside extern "C" (MSVC's STL headers contain templates) */
#include <cmath>
#include <exception>
#include <csignal>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
extern "C" {
#include "hle.h"
int rt_load_image(const char*, u32*);
void rt_watch_init(void); void rt_watch_dump(FILE*);
int rt_mem_init(void);
void hle_init_lowmem(Ctx*);
void dvdfs_set_root(const char*);
void rt_run(Ctx* c, u32 entry);   /* T99z17 (rt.c) */
}
#include "achievements.h"   /* T99z98 gc2pc_retroach */
#include <aurora/main.h>        /* maps main -> aurora_main (Aurora provides the real entry point) */
#include "platform_aurora.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <SDL3/SDL.h>
extern "C" Ctx* g_main_ctx;
extern "C" char g_card_b[1024];   /* T62: memory card slot B (hle/card.c) */
#ifdef _WIN32
#include <direct.h>
#define CHDIR _chdir
#else
#include <unistd.h>
#define CHDIR chdir
#endif

#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
extern "C" const char* g_last_gx;
extern "C" void hle_dump_guest_threads(FILE* f);
static void print_stack() {
    void* frames[32]; USHORT n = CaptureStackBackTrace(0, 32, frames, nullptr);
    for (USHORT i = 0; i < n; i++) {
        HMODULE m2 = nullptr; char nm[MAX_PATH] = "?";
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)frames[i], &m2);
        if (m2) GetModuleFileNameA(m2, nm, sizeof nm);
        const char* base = strrchr(nm, '\\'); fprintf(stderr, "    #%u %s +0x%llx\n", i, base ? base + 1 : nm, (unsigned long long)((char*)frames[i] - (char*)m2));
    }
}
static LONG WINAPI crash_filter(EXCEPTION_POINTERS* ep) {
    static volatile LONG once = 0; if (InterlockedExchange(&once, 1)) return EXCEPTION_CONTINUE_SEARCH;
    void* addr = ep->ExceptionRecord->ExceptionAddress; HMODULE mod = nullptr; char name[MAX_PATH] = "?";
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)addr, &mod);
    if (mod) GetModuleFileNameA(mod, name, sizeof name);
    fprintf(stderr, "\n*** CRASH: exception 0x%08lx at %p (%s +0x%llx)\n    last GX call: %s\n", ep->ExceptionRecord->ExceptionCode, addr, name,
            (unsigned long long)((char*)addr - (char*)mod), g_last_gx);
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2)
        fprintf(stderr, "    access violation: %s address %p\n", ep->ExceptionRecord->ExceptionInformation[0] ? "writing" : "reading", (void*)ep->ExceptionRecord->ExceptionInformation[1]);
    print_stack();
    hle_dump_guest_threads(stderr);
    rt_watch_dump(stderr);
    fflush(stderr);
    HANDLE f = CreateFileA("crash.dmp", GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION mei = {GetCurrentThreadId(), ep, FALSE};
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f, MiniDumpNormal, &mei, nullptr, nullptr);
        CloseHandle(f);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static LONG WINAPI veh(EXCEPTION_POINTERS* ep) {
    switch (ep->ExceptionRecord->ExceptionCode) {
    case 0xC0000005: case 0xC00000FD: case 0xC000001D: case 0xC0000094: case 0xC0000374: case 0xC0000409: case 0xC0000096: case 0xC000008C:
        return crash_filter(ep);
    default: return EXCEPTION_CONTINUE_SEARCH;
    }
}
#include <tlhelp32.h>
extern "C" volatile long g_heartbeat; extern "C" volatile int g_pe_stalled; extern "C" int hle_dvd_active_within_ms(unsigned ms);
/* If the game stops presenting frames for 4 s, log where every thread is stuck (the window would otherwise just say "not responding"). */
static DWORD WINAPI watchdog(LPVOID) {
    long last = -1; int stuck = 0; DWORD self = GetCurrentThreadId();
    for (;;) {
        Sleep(1000);
        fflush(stderr);   /* T64: the log is buffered */
        long h = g_heartbeat;
        if (h != last) { last = h; stuck = 0; continue; }
        ++stuck;
        /* T91: a loading screen with the disc drive at work is not a game stuck on its GPU interrupts.  With the console-speed drive
         * (T88) ordinary loads often show no frame for 2 s, and each such load switched every later draw-done/token interrupt on for
         * the rest of the run (13 of the 2026-11-14 logs).  The switch now waits until the drive has been idle for 1.5 s.
         * GC2PC_PESTALL_ANY=1: as before. */
        if (stuck >= 2 && h > 0 && !g_pe_stalled) {
            static int any = -1; if (any < 0) any = getenv("GC2PC_PESTALL_ANY") != NULL;
            if (any || !hle_dvd_active_within_ms(1500)) { g_pe_stalled = 1; fprintf(stderr, "[pe] no frame for %d s%s: delivering the game's own draw-done/token interrupts from now on\n", stuck, any ? "" : " with the drive idle"); }
            else if (stuck == 2) fprintf(stderr, "[pe] no frame for 2 s while the disc drive is busy (loading): interrupts left as they are\n");
        }
        /* report after 4 s without a frame (8 s before the first one, while loading), and again at 20 s */
        if (stuck != (h == 0 ? 8 : 4) && stuck != 20) continue;
        fprintf(stderr, "\n*** HANG: no frame presented for %d s%s; last GX call: %s\n", stuck, h == 0 ? " (none presented yet)" : "", g_last_gx);
        hle_dump_guest_threads(stderr);   /* where the game itself is waiting */
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        THREADENTRY32 te; te.dwSize = sizeof te;
        if (snap != INVALID_HANDLE_VALUE && Thread32First(snap, &te)) do {
            if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == self) continue;
            HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
            if (!th) continue;
            if (SuspendThread(th) != (DWORD)-1) {
                CONTEXT c; memset(&c, 0, sizeof c); c.ContextFlags = CONTEXT_FULL;
                if (GetThreadContext(th, &c)) {
                    fprintf(stderr, "  thread %lu:\n", te.th32ThreadID);
                    STACKFRAME64 sf; memset(&sf, 0, sizeof sf);
                    sf.AddrPC.Offset = c.Rip; sf.AddrPC.Mode = AddrModeFlat; sf.AddrFrame.Offset = c.Rbp; sf.AddrFrame.Mode = AddrModeFlat; sf.AddrStack.Offset = c.Rsp; sf.AddrStack.Mode = AddrModeFlat;
                    for (int i = 0; i < 24; i++) {
                        if (i && !StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), th, &sf, &c, nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr)) break;
                        if (!sf.AddrPC.Offset) break;
                        HMODULE m2 = nullptr; char nm[MAX_PATH] = "?";
                        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)sf.AddrPC.Offset, &m2);
                        if (m2) GetModuleFileNameA(m2, nm, sizeof nm);
                        const char* base = strrchr(nm, '\\'); fprintf(stderr, "    #%d %s +0x%llx\n", i, base ? base + 1 : nm, (unsigned long long)(sf.AddrPC.Offset - (DWORD64)m2));
                    }
                }
                ResumeThread(th);
            }
            CloseHandle(th);
        } while (Thread32Next(snap, &te));
        if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap);
        fflush(stderr);
    }
    return 0;
}
/* T63: built-in sampling profiler (on by default; GC2PC_PROFILE=0 turns it off).  About 500 times a second it pauses each
 * thread of the program for a moment and notes where it was; every 10 s the log gets, for the busiest threads, the functions
 * they spent their time in ("[prof]" lines: ttyd = the program itself; f_8xxxxxxx = the game's own translated code, hle_ =
 * the host replacements of Nintendo's functions; other names are the renderer, the driver or Windows).  Time a thread spent
 * waiting (ntdll!Nt...) is counted apart.  This tells which code makes a game slow, so frame-rate problems can be fixed from
 * the log alone.  Names come from the .pdb next to the .exe. */
#include <unordered_map>
#include <vector>
#include <algorithm>
extern "C" void rt_report(FILE* f, const char* why);   /* T99u: runtime/rt.c */
static std::string prof_name(HANDLE proc, DWORD64 a, std::unordered_map<DWORD64, std::string>& cache) {
    auto it = cache.find(a); if (it != cache.end()) return it->second;
    HMODULE m = nullptr; char path[MAX_PATH] = "?";
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m);
    if (m) GetModuleFileNameA(m, path, sizeof path);
    const char* base = strrchr(path, '\\'); std::string mod = base ? base + 1 : path;
    size_t dot = mod.rfind('.'); if (dot != std::string::npos) mod.resize(dot);
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256]; SYMBOL_INFO* si = (SYMBOL_INFO*)buf; memset(buf, 0, sizeof buf);
    si->SizeOfStruct = sizeof(SYMBOL_INFO); si->MaxNameLen = 255; DWORD64 disp = 0;
    std::string r = mod + "!" + (SymFromAddr(proc, a, &disp, si) ? std::string(si->Name) : std::string("?"));
    cache.emplace(a, r); return r;
}
static bool prof_is_wait(const std::string& n) {
    return n.rfind("ntdll!Nt", 0) == 0 || n.rfind("ntdll!Zw", 0) == 0 || n.rfind("win32u!NtUser", 0) == 0 || n.rfind("win32u!NtGdi", 0) == 0;
}
static DWORD WINAPI profiler(LPVOID) {
    { const char* e = getenv("GC2PC_PROFILE"); if (e && *e == '0') return 0; }
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    HANDLE proc = GetCurrentProcess(); const DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
    struct Th { DWORD id; HANDLE h; };
    std::vector<Th> ths; std::vector<std::pair<DWORD, DWORD64>> batch; batch.reserve(256);
    std::unordered_map<DWORD, std::unordered_map<DWORD64, unsigned>> hits;
    std::unordered_map<DWORD64, std::string> names; bool symok = false;
    ULONGLONG last_list = 0, last_report = GetTickCount64(); long frame0 = g_heartbeat;
    for (;;) {
        ULONGLONG now = GetTickCount64();
        if (now - last_list >= 1000) {   /* the list of threads, once a second */
            last_list = now;
            for (auto& t : ths) CloseHandle(t.h);
            ths.clear();
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); THREADENTRY32 te; te.dwSize = sizeof te;
            if (snap != INVALID_HANDLE_VALUE && Thread32First(snap, &te)) do {
                if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
                HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
                if (h) ths.push_back({te.th32ThreadID, h});
            } while (Thread32Next(snap, &te));
            if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap);
        }
        batch.clear();
        for (auto& t : ths) {   /* nothing that allocates or locks while a thread is paused */
            if (SuspendThread(t.h) == (DWORD)-1) continue;
            CONTEXT c; c.ContextFlags = CONTEXT_CONTROL; BOOL ok = GetThreadContext(t.h, &c);
            ResumeThread(t.h);
            if (ok && batch.size() < batch.capacity()) batch.emplace_back(t.id, (DWORD64)c.Rip);
        }
        for (auto& b : batch) hits[b.first][b.second]++;
        if (now - last_report >= 10000) {
            last_report = now;
            if (!symok) { SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS); symok = SymInitialize(proc, NULL, TRUE) != FALSE; }
            struct Row { DWORD id; unsigned total, busy; std::vector<std::pair<std::string, unsigned>> top; };
            std::vector<Row> rows;
            for (auto& th : hits) {
                std::unordered_map<std::string, unsigned> by; unsigned total = 0, busy = 0;
                for (auto& h : th.second) { std::string n = prof_name(proc, h.first, names); total += h.second; if (!prof_is_wait(n)) { busy += h.second; by[n] += h.second; } }
                Row r{th.first, total, busy, {}}; for (auto& b : by) r.top.emplace_back(b.first, b.second);
                std::sort(r.top.begin(), r.top.end(), [](auto& x, auto& y) { return x.second > y.second; });
                if (r.top.size() > 14) r.top.resize(14);
                rows.push_back(std::move(r));
            }
            std::sort(rows.begin(), rows.end(), [](const Row& x, const Row& y) { return x.busy > y.busy; });
            long f1 = g_heartbeat;
            fprintf(stderr, "[prof] frames %ld-%ld (%.1f fps): the busiest threads and where they spent their time (%% of that thread's samples)\n", frame0, f1, (f1 - frame0) / 10.0);
            /* T99u: no new frame for 10 s (and again at 60 s): the game is frozen; where every guest thread is and the last host
             * calls (a game that freezes is usually closed from the task bar, so the report at close never comes) */
            { static int still = 0; if (f1 == frame0 && f1 > 0) { if (++still == 1 || still == 6) rt_report(stderr, "no new frame for 10 seconds or more (frozen): where the game is"); } else still = 0; }
            int shown = 0;
            for (auto& r : rows) {
                if (shown >= 4 || !r.total || r.busy * 20 < r.total) break;   /* threads busy at least 5% of the time */
                fprintf(stderr, "[prof]   thread %lu: busy %u%% of %u samples:", (unsigned long)r.id, r.busy * 100 / r.total, r.total);
                for (auto& t : r.top) { if (t.second * 200 < r.total) break; fprintf(stderr, " %.1f%% %s |", t.second * 100.0 / r.total, t.first.c_str()); }
                fprintf(stderr, "\n"); shown++;
            }
            fflush(stderr);
            hits.clear(); frame0 = f1;
        }
        Sleep(1);
    }
}
static void on_exit_log() { fprintf(stderr, "[exit] process exiting normally (atexit); last GX call: %s\n", g_last_gx); fflush(stderr); }
static void on_abort(int) { fprintf(stderr, "[abort] SIGABRT raised; last GX call: %s\n", g_last_gx); print_stack(); hle_dump_guest_threads(stderr); fflush(stderr); _exit(3); }
static void on_terminate() {
    fprintf(stderr, "[terminate] uncaught C++ exception; last GX call: %s\n", g_last_gx);
    try { throw; } catch (const std::exception& e) { fprintf(stderr, "    what(): %s\n", e.what()); } catch (...) { fprintf(stderr, "    (non-standard exception)\n"); }
    print_stack(); fflush(stderr); _exit(4);
}
static void on_invalid_param(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) { fprintf(stderr, "[crt] invalid parameter; last GX call: %s\n", g_last_gx); fflush(stderr); }
#endif

extern "C" int gc2pc_smoothoff_helper(int argc, char** argv); extern "C" int gc2pc_smoothoff_start(void);   /* T99z58 (win_restart.cpp) */
extern "C" int ttyd_spawn_restart(void);
int main(int argc, char** argv) {
    if (const char* base = SDL_GetBasePath()) (void)CHDIR(base);   /* settings, image and saves live next to the executable */
    { const int so = gc2pc_smoothoff_helper(argc, argv); if (so >= 0) return so; }   /* T99z58: the elevated driver-profile run (before the log is opened) */
    bool warm = false;   /* T99z67 gc2pc_warmshaders: the converter's shader warm-up run (platform_aurora.cpp) */
    for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "--gc2pc-warm-shaders")) warm = true;
    if (!freopen(warm ? GAME_NAME "_warm.log" : GAME_NAME ".log", "w", stderr)) { /* keep console */ }
    /* T64: the log is buffered (256 KB) and written out every second by the watchdog, and at once by every crash and exit
     * path.  Unbuffered, every traced line (each heap allocation, disc read, ignored register access) was several
     * separate writes to the disk; games that log a lot spent much of each frame waiting on them. */
    setvbuf(stderr, nullptr, _IOFBF, 1u << 18);
    #ifdef _WIN32
    _putenv("TTYD_TRACE=1");
    #else
    setenv("TTYD_TRACE", "1", 0);
    #endif
    #ifdef _WIN32
    SetUnhandledExceptionFilter(crash_filter);
    if (!warm) CreateThread(nullptr, 0, watchdog, nullptr, 0, nullptr);
    if (!warm) CreateThread(nullptr, 0, profiler, nullptr, 0, nullptr);   /* T63: "[prof]" lines every 10 s (GC2PC_PROFILE=0: off) */
    AddVectoredExceptionHandler(1, veh);
    { ULONG g = 64 * 1024; SetThreadStackGuarantee(&g); }
    atexit(on_exit_log); signal(SIGABRT, on_abort); std::set_terminate(on_terminate); _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT); _set_invalid_parameter_handler(on_invalid_param);
    #endif
    TtydConfig cfg; ttyd_config_defaults(&cfg);
    const char* ini = GAME_NAME ".ini";
    for (int i = 1; i + 1 < argc; i++) if (!strcmp(argv[i], "--config")) ini = argv[i + 1];
    if (!ttyd_config_load(&cfg, ini)) fprintf(stderr, "note: %s not found, using defaults\n", ini);
    /* T62 (testing): GC2PC_SET="aspect=16:9;msaa=1" overrides settings for this run only, without touching the .ini */
    if (const char* set = getenv("GC2PC_SET")) {
        if (FILE* t = fopen("gc2pc_set.tmp", "w")) { for (const char* q = set; *q; q++) fputc(*q == ';' ? '\n' : *q, t); fputc('\n', t); fclose(t);
            ttyd_config_load(&cfg, "gc2pc_set.tmp"); remove("gc2pc_set.tmp"); fprintf(stderr, "[ttyd] settings overridden for this run: %s\n", set); }
    }
    for (int i = 1; i + 1 < argc; i++) {
        if (!strcmp(argv[i], "--game")) snprintf(cfg.game_dir, sizeof cfg.game_dir, "%s", argv[i + 1]);
        else if (!strcmp(argv[i], "--image")) snprintf(cfg.image, sizeof cfg.image, "%s", argv[i + 1]);
    }
    if (warm) {   /* T99z67: no game, only the renderer: build the shaders earlier runs used, then quit */
        #ifdef _WIN32
        _putenv("GC2PC_NO_PIPETHROTTLE=1");   /* (this process only) full speed: nothing to keep smooth */
        #else
        setenv("GC2PC_NO_PIPETHROTTLE", "1", 1);
        #endif
        gc2pc_dlss_start(&cfg.dlss);   /* the same renderer the game gets (Direct3D 11 with DLSS) */
        const int r = platform_warm_shaders(&cfg, argc, argv); fflush(stderr); return r;
    }
    snprintf(g_card_b, sizeof g_card_b, "%s", cfg.card_b);
    if (g_card_b[0]) fprintf(stderr, "[card] slot B: %s\n", g_card_b);
    if (!rt_mem_init()) return 1;
    u32 entry;
    if (!rt_load_image(cfg.image, &entry)) { fprintf(stderr, "cannot load translated game image '%s' (run the setup step first)\n", cfg.image); return 1; }
    rt_watch_init();   /* T63: watch memory noted by an earlier crash (rt.c) */
    std::string root = std::string(cfg.game_dir) + "/files";
    dvdfs_set_root(root.c_str());
    if (gc2pc_smoothoff_start() == 1) {   /* T99z58 gc2pc_smoothoff: NVIDIA Smooth Motion was on for this exe: off now, start again */
        #ifdef _WIN32
        _putenv("GC2PC_SMOOTHOFF_RESTARTED=1");
        #endif
        fflush(stderr); if (ttyd_spawn_restart()) return 0;
    }
    gc2pc_dlss_start(&cfg.dlss);   /* T99z49 gc2pc_dlss: ReShade + DLSS 5 when dlss=1 (before the renderer starts; win_restart.cpp) */
    if (!platform_init(&cfg, argc, argv)) return 1;
    gc2pc_ra_start(cfg.game_dir);   /* T99z98 gc2pc_retroach: RetroAchievements (Casual), when signed in with the gc2pc launcher */
    static Ctx ctx;
    g_main_ctx = &ctx;
    hle_init_lowmem(&ctx);
    rt_run(&ctx, entry);   /* T99z17: rt_run starts the next program after a program switch */
    fprintf(stderr, "[exit] the game's main() returned (the game asked to quit)\n"); fflush(stderr);
    return 0;
}
