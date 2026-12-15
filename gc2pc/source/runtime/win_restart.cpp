/* Windows-only helpers kept out of platform_aurora.cpp (windows.h clashes with the game's type names). */
#ifdef _WIN32
#include <windows.h>
#include <stdio.h>
extern "C" int ttyd_spawn_restart(void) {
    char exe[MAX_PATH * 2]; DWORD n = GetModuleFileNameA(nullptr, exe, (DWORD)sizeof exe);
    if (!n || n >= sizeof exe) return 0;
    char pid[32]; snprintf(pid, sizeof pid, "%lu", (unsigned long)GetCurrentProcessId());
    SetEnvironmentVariableA("TTYD_RESTART_WAIT_PID", pid);   /* the new process waits for this one to finish exiting */
    char cmd[MAX_PATH * 2 + 4]; snprintf(cmd, sizeof cmd, "\"%s\"", exe);
    STARTUPINFOA si = {}; si.cb = sizeof si; PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessA(exe, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    SetEnvironmentVariableA("TTYD_RESTART_WAIT_PID", nullptr);
    if (!ok) return 0;
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return 1;
}
extern "C" void ttyd_wait_for_parent(void) {
    char b[32]; DWORD n = GetEnvironmentVariableA("TTYD_RESTART_WAIT_PID", b, (DWORD)sizeof b);
    if (!n || n >= sizeof b) return;
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)strtoul(b, nullptr, 10));
    if (h) { WaitForSingleObject(h, 10000); CloseHandle(h); }
    SetEnvironmentVariableA("TTYD_RESTART_WAIT_PID", nullptr);
}
#else
extern "C" int ttyd_spawn_restart(void) { return 0; }
extern "C" void ttyd_wait_for_parent(void) {}
#endif

/* ------------------------------------------------------------------------------------------------------------------------
 * T99z49 gc2pc_dlss: DLSS 5 with neural rendering (see gc2pc_dlss.h).  The game folder holds the DLSS pack (Installer.ps1):
 * ReShade64.dll (official ReShade 6.8.0 add-on build), dlss5-feed.addon64 (DLSS5-Feeder 0.15.1), renodx-dlss5.addon64
 * (RenoDX DLSS5 v4.7), nvngx_dlss.dll + nvngx_dlssnr.dll (310.8.0) and reshade-shaders\ (Feeder + LumeniteFX shaders).
 * - Start: the RenoDX/ReShade/Feeder settings from the game's .ini are written into ReShade.ini and dlss5-feed.cfg, then
 *   ReShade64.dll is loaded.  ReShade hooks the system dxgi.dll (already loaded: the exe imports it) and d3d11.dll (loaded
 *   later by Dawn), and loads the two add-ons when the renderer creates its device.  platform_init then asks for D3D11.
 * - Neural rendering on/off while playing: RenoDX switches it when its toggle key goes down (it polls GetAsyncKeyState
 *   once per frame).  Its toggle key is set to F24 (no keyboard has it, and F5/F6 are gc2pc keys), and RenoDX's own
 *   GetAsyncKeyState import is pointed at gc2pc_dlss_key, which reports F24 as pressed once when the F1 menu asks.
 * - Feeder settings (work resolution, upscale filter, sharpness) are written to dlss5-feed.cfg; the Feeder reads it again
 *   every 60 frames.
 * T99z50 gc2pc_dlsslive: every RenoDX setting (lighting style, preset, intensities, masks) is changed while the game runs, the
 *   way RenoDX's own overlay does it: an atomic write of the setting in RenoDX's memory, then its "settings changed" flag (and
 *   for the preset / neural on, its re-arm function).  Those places are only used after a fingerprint check: the instructions
 *   of RenoDX's own overlay that write them must be where v4.7 has them and point at the same addresses.  A different RenoDX
 *   build falls back to the key hook (neural on/off live, the rest after a restart).  GC2PC_NO_DLSSLIVE=1: key hook only. */
#include "gc2pc_dlss.h"
#ifdef _WIN32
#include <string>
#include <cstring>
#include <cctype>
#include <vector>
#include <algorithm>
static int g_dlss_state = 0;
static int g_dlss_nr_avail = 0;   /* T99z90 gc2pc_dlssnropt: 1 = both neural-rendering files here, 2 = nvngx_dlssnr.dll missing, 3 = renodx-dlss5.addon64 missing */
static const int k_dlss_toggle_vk = 0x87;   /* VK_F24: RenoDX NRToggleKey */
static const int k_dlss_shot_vk = 0x86;     /* VK_F23: RenoDX NRScreenshotKey (its default F5 is gc2pc's disc-read key) */
typedef SHORT (WINAPI* GaksFn)(int);
static GaksFn g_dlss_real_gaks = nullptr;
static volatile LONG g_dlss_force = 0, g_dlss_nr = 0, g_dlss_hooked = 0;
static int g_dlss_latch = 0, g_dlss_poll_n = 0;
static volatile LONG g_dlss_vk_seen[4] = {0, 0, 0, 0};
static int g_dlss_vk_logged = 0;

static std::string dlss_read(const char* p) {
    std::string t; if (FILE* f = fopen(p, "rb")) { char b[4096]; size_t n; while ((n = fread(b, 1, sizeof b, f)) > 0) t.append(b, n); fclose(f); }
    return t;
}
static bool dlss_write(const char* p, const std::string& t) {   /* write a temporary file, then replace: a reader never sees half a file */
    std::string tmp = std::string(p) + ".gc2pc_tmp";
    FILE* f = fopen(tmp.c_str(), "wb"); if (!f) return false;
    bool ok = fwrite(t.data(), 1, t.size(), f) == t.size(); ok = fclose(f) == 0 && ok;
    if (!ok || !MoveFileExA(tmp.c_str(), p, MOVEFILE_REPLACE_EXISTING)) { DeleteFileA(tmp.c_str()); return false; }
    return true;
}
static std::string dlss_lower(std::string s) { for (auto& c : s) c = (char)tolower((unsigned char)c); return s; }
static std::string dlss_trim(const std::string& s) { size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n"); return a == std::string::npos ? "" : s.substr(a, b - a + 1); }
/* key=value in [sec] of an .ini text (sec == nullptr: the lines before the first section).  keep_user: leave an existing value. */
static void dlss_ini_put(std::string& t, const char* sec, const char* key, const std::string& val, bool keep_user) {
    const std::string nl = t.find("\r\n") != std::string::npos ? "\r\n" : "\n";
    const std::string want = sec ? dlss_lower(sec) : "", k = dlss_lower(key);
    bool in = sec == nullptr; size_t pos = 0, insert_at = std::string::npos;
    if (in) insert_at = 0;
    while (pos < t.size()) {
        size_t e = t.find('\n', pos); size_t next = e == std::string::npos ? t.size() : e + 1;
        std::string line = dlss_trim(t.substr(pos, next - pos));
        if (!line.empty() && line[0] == '[') {
            if (in) break;   /* end of our section */
            in = dlss_lower(line.substr(1, line.find(']') == std::string::npos ? std::string::npos : line.find(']') - 1)) == want;
            if (in) insert_at = next;
        } else if (in) {
            if (!line.empty()) insert_at = next;
            size_t eq = line.find('=');
            if (eq != std::string::npos && line[0] != ';' && line[0] != '#' && dlss_lower(dlss_trim(line.substr(0, eq))) == k) {
                if (!keep_user) t.replace(pos, next - pos, std::string(key) + "=" + val + (e == std::string::npos ? "" : nl));
                return;
            }
        }
        pos = next;
    }
    if (insert_at != std::string::npos && (in || sec == nullptr || insert_at > 0)) {
        if (insert_at > 0 && t[insert_at - 1] != '\n') { t.insert(insert_at, nl); insert_at += nl.size(); }
        t.insert(insert_at, std::string(key) + "=" + val + nl);
        return;
    }
    if (!t.empty() && t.back() != '\n') t += nl;
    if (!t.empty()) t += nl;
    t += "[" + std::string(sec) + "]" + nl + key + "=" + val + nl;
}
/* T99z90: the value of key in [sec] ("" when missing) */
static std::string dlss_ini_get(const std::string& t, const char* sec, const char* key) {
    const std::string want = dlss_lower(sec), k = dlss_lower(key); bool in = false; size_t pos = 0;
    while (pos < t.size()) {
        size_t e = t.find('\n', pos); size_t next = e == std::string::npos ? t.size() : e + 1;
        std::string line = dlss_trim(t.substr(pos, next - pos));
        if (!line.empty() && line[0] == '[') in = dlss_lower(line.substr(1, line.find(']') == std::string::npos ? std::string::npos : line.find(']') - 1)) == want;
        else if (in) { size_t eq = line.find('='); if (eq != std::string::npos && line[0] != ';' && line[0] != '#' && dlss_lower(dlss_trim(line.substr(0, eq))) == k) return dlss_trim(line.substr(eq + 1)); }
        pos = next;
    }
    return "";
}
static std::string dlss_f(float v) { char b[32]; snprintf(b, sizeof b, "%.3f", v); return b; }

extern "C" void gc2pc_dlss_feed_write(const Gc2pcDlss* d) {
    std::string t = dlss_read("dlss5-feed.cfg");
    if (t.empty())   /* the values the AiO swapper's Feeder route wrote (the tester's DX11 test, 2026-12-04) */
        t = "enabled=1\nmode=2\nhdr=-1\ndepth_inverted=-1\nflags=-1\nreset_every=0\nwarmup_rebuild=180\nrebuild=0\nlog_frames=3\n"
            "create_delay=60\npreset=0\nwork_resolution=100\nmv_scale_x=1.000\nmv_scale_y=1.000\nhost_window=0\nasync_home=1\n";
    int wr = d->work_res < 25 ? 25 : d->work_res > 100 ? 100 : d->work_res;
    dlss_ini_put(t, nullptr, "enabled", "1", false);
    dlss_ini_put(t, nullptr, "work_resolution", std::to_string(wr), false);
    dlss_ini_put(t, nullptr, "work_upscale", std::to_string(d->upscale < 0 ? 0 : d->upscale > 2 ? 2 : d->upscale), false);
    char b[16]; snprintf(b, sizeof b, "%.2f", d->sharpness < 0.f ? 0.f : d->sharpness > 1.f ? 1.f : d->sharpness);
    dlss_ini_put(t, nullptr, "work_sharpness", b, false);
    if (!dlss_write("dlss5-feed.cfg", t)) fprintf(stderr, "[dlss] T99z49: could not write dlss5-feed.cfg\n");
}

/* RenoDX's GetAsyncKeyState: its NR toggle key reads as pressed once when the F1 menu asked for a switch.  The latch
 * follows RenoDX's own (a press counts once, until the key reads as up again), so g_dlss_nr is what RenoDX has. */
static SHORT WINAPI gc2pc_dlss_key(int vk) {
    SHORT r = g_dlss_real_gaks ? g_dlss_real_gaks(vk) : 0;
    for (int i = 0; i < 4; i++) { LONG s = g_dlss_vk_seen[i]; if (s == vk) break; if (!s) { InterlockedCompareExchange(&g_dlss_vk_seen[i], vk, 0); break; } }
    if (vk == k_dlss_toggle_vk) {
        /* a requested press waits for a frame where the key read as up (RenoDX counts a press once until then) */
        if (!g_dlss_latch && InterlockedExchange(&g_dlss_force, 0)) r = (SHORT)(r | 0x8000);
        const int down = (r & 0x8000) != 0;
        if (down && !g_dlss_latch) InterlockedExchange(&g_dlss_nr, !g_dlss_nr);
        g_dlss_latch = down;
    }
    return r;
}
static int dlss_hook_iat(HMODULE m) {
    BYTE* base = (BYTE*)m; IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base; if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return 0;
    FARPROC real = GetProcAddress(GetModuleHandleA("user32.dll"), "GetAsyncKeyState");
    for (IMAGE_IMPORT_DESCRIPTOR* imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; imp++) {
        if (_stricmp((const char*)(base + imp->Name), "user32.dll")) continue;
        IMAGE_THUNK_DATA* ft = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        IMAGE_THUNK_DATA* oft = imp->OriginalFirstThunk ? (IMAGE_THUNK_DATA*)(base + imp->OriginalFirstThunk) : nullptr;
        for (; ft->u1.Function; ft++, oft = oft ? oft + 1 : nullptr) {
            bool match = false;
            if (oft && !IMAGE_SNAP_BY_ORDINAL(oft->u1.Ordinal)) match = !strcmp((const char*)((IMAGE_IMPORT_BY_NAME*)(base + oft->u1.AddressOfData))->Name, "GetAsyncKeyState");
            else match = real && (FARPROC)ft->u1.Function == real;
            if (!match) continue;
            DWORD old; if (!VirtualProtect(&ft->u1.Function, sizeof ft->u1.Function, PAGE_READWRITE, &old)) return 0;
            g_dlss_real_gaks = (GaksFn)ft->u1.Function; ft->u1.Function = (ULONG_PTR)&gc2pc_dlss_key;
            VirtualProtect(&ft->u1.Function, sizeof ft->u1.Function, old, &old);
            return 1;
        }
    }
    return 0;
}

/* RenoDX DLSS5 v4.7 (renodx-dlss5.addon64, sha256 d5adf82e...93952): its overlay's writes of each setting.  Each entry is the
 * instruction's place, its length, and the setting it writes (all relative to the add-on's base). */
struct RenoSite { unsigned site, len, target; };
enum { RS_NR, RS_PRESET, RS_STYLE, RS_DIRTY, RS_INT, RS_GTONE, RS_LTONE, RS_STRUCT, RS_SKIN, RS_MASK, RS_UIC, RS_REARM, RS_COUNT };
static const RenoSite k_reno[RS_COUNT] = {
    {0x2a688, 6, 0x192f68},   /* xchg byte  NeuralUplift (Enable DLSS Neural Rendering) */
    {0x2a762, 6, 0x196b98},   /* xchg dword NRPreset */
    {0x2a7d4, 6, 0x196c2c},   /* xchg dword NRStyle */
    {0x2a7dc, 6, 0x1935e8},   /* xchg byte  "settings changed" flag */
    {0x2aabe, 6, 0x19364c},   /* xchg dword NRIntensity (float) */
    {0x2ad89, 6, 0x193650},   /* xchg dword NRGlobalTone */
    {0x2b054, 6, 0x193654},   /* xchg dword NRLocalTone */
    {0x2b31f, 6, 0x193658},   /* xchg dword NRLocalStructure */
    {0x2b5ed, 6, 0x19365c},   /* xchg dword NRSkinStructure */
    {0x2b648, 6, 0x196c28},   /* xchg byte  NRAutoMask */
    {0x2b6a6, 6, 0x196c30},   /* xchg byte  NRUICorrection */
    {0x2a6b2, 5, 0x428d0},    /* call re-arm (after neural on and a preset change) */
};
static BYTE* g_reno = nullptr;          /* RenoDX's base once the fingerprint matched */
static Gc2pcDlss g_reno_now;            /* what RenoDX has (written at start, then by gc2pc_dlss_apply) */
static int dlss_reno_check(BYTE* base) {
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    if (nt->OptionalHeader.SizeOfImage != 0x1b6000) return 0;
    for (int i = 0; i < RS_COUNT; i++) {
        const BYTE* p = base + k_reno[i].site; const unsigned n = k_reno[i].len;
        const bool ok = i == RS_REARM ? p[0] == 0xe8 : (p[0] == 0x86 || p[0] == 0x87) && p[1] == 0x05;   /* call rel32 / xchg [rip+disp32] */
        if (!ok) return 0;
        int disp; memcpy(&disp, p + n - 4, 4);
        if ((unsigned)(k_reno[i].site + n + disp) != k_reno[i].target) return 0;
    }
    return 1;
}
static void reno_b(int i, int v) { *(char volatile*)(g_reno + k_reno[i].target) = (char)(v != 0); MemoryBarrier(); }   /* x64: a byte store + full barrier = RenoDX's xchg */
static void reno_i(int i, int v) { InterlockedExchange((LONG volatile*)(g_reno + k_reno[i].target), (LONG)v); }
static void reno_f(int i, float v) { LONG b; memcpy(&b, &v, 4); InterlockedExchange((LONG volatile*)(g_reno + k_reno[i].target), b); }
static void reno_rearm() { ((void (*)(void))(g_reno + k_reno[RS_REARM].target))(); }

extern "C" int gc2pc_dlss_start(const Gc2pcDlss* d) {
    g_dlss_state = 0; g_reno_now = *d;
    /* T99z89 gc2pc_reshadelayeroff (GC2PC_NO_RESHADELAYEROFF=1: off): ReShade installed for Vulkan games registers itself as a
     * Vulkan layer for every program (C:\ProgramData\ReShade\ReShade64.dll).  With DLSS off the renderer may use Vulkan, and that
     * ReShade then loaded the DLSS add-ons from the game folder anyway: Paper Mario ran DLSS 5 through Vulkan with DLSS "off" and the
     * GPU was reset (device lost, the game crashed).  gc2pc loads its own ReShade (Direct3D 11) when DLSS is on, so the Vulkan layer is
     * turned off for this program in every case (the layer's own off switch, read when the renderer starts Vulkan). */
    if (!getenv("GC2PC_NO_RESHADELAYEROFF")) {
        SetEnvironmentVariableA("DISABLE_VK_LAYER_reshade_1", "1"); _putenv("DISABLE_VK_LAYER_reshade_1=1");
        fprintf(stderr, "[dlss] T99z89: a ReShade installed for all Vulkan programs is not loaded into this game (its Vulkan layer is off here)\n");
    }
    if (!d->on) return 0;
    if (getenv("GC2PC_NO_DLSS")) { fprintf(stderr, "[dlss] T99z49: GC2PC_NO_DLSS=1: ReShade is not loaded\n"); return g_dlss_state = 4; }
    /* T99z90 gc2pc_dlssnropt: the two neural-rendering files are optional (DLSS Setup, README "DLSS"): without them DLSS
     * (anti-aliasing / upscaling through the Feeder) runs and only neural rendering is off.  GC2PC_NO_DLSSNROPT=1: all six needed. */
    static const char* const need[] = {"ReShade64.dll", "dlss5-feed.addon64", "nvngx_dlss.dll", "reshade-shaders\\Shaders\\DLSS5_Feed.fx", "renodx-dlss5.addon64", "nvngx_dlssnr.dll"};
    const int nreq = getenv("GC2PC_NO_DLSSNROPT") ? 6 : 4;
    for (int i = 0; i < nreq; i++)
        if (GetFileAttributesA(need[i]) == INVALID_FILE_ATTRIBUTES) {
            fprintf(stderr, "[dlss] T99z49: DLSS is on in the settings, but %s is not in the game folder (run DLSS Setup, or convert the game again); running without DLSS\n", need[i]);
            return g_dlss_state = 2;
        }
    const bool have_reno = GetFileAttributesA("renodx-dlss5.addon64") != INVALID_FILE_ATTRIBUTES;
    const bool have_nr = GetFileAttributesA("nvngx_dlssnr.dll") != INVALID_FILE_ATTRIBUTES;
    g_dlss_nr_avail = !have_reno ? 3 : !have_nr ? 2 : 1;
    if (g_dlss_nr_avail != 1)
        fprintf(stderr, "[dlss] T99z90: %s is not in the game folder: DLSS runs, neural rendering (Lighting) is off (see README, DLSS)\n",
                !have_reno ? "renodx-dlss5.addon64" : "nvngx_dlssnr.dll");
    if (GetFileAttributesA("dxgi.dll") != INVALID_FILE_ATTRIBUTES)
        fprintf(stderr, "[dlss] T99z49: note: a dxgi.dll is in the game folder (an older ReShade install?); it loads ReShade a second time - delete it\n");
    /* ReShade.ini: where the add-ons and shaders are, and RenoDX's settings from the game's .ini */
    std::string t = dlss_read("ReShade.ini");
    dlss_ini_put(t, "ADDON", "AddonPath", ".\\", true);
    dlss_ini_put(t, "GENERAL", "EffectSearchPaths", ".\\reshade-shaders\\Shaders\\**", true);
    dlss_ini_put(t, "GENERAL", "TextureSearchPaths", ".\\reshade-shaders\\Textures\\**", true);
    dlss_ini_put(t, "GENERAL", "PresetPath", ".\\ReShadePreset.ini", true);
    dlss_ini_put(t, "GENERAL", "PreprocessorDefinitions", "DLSS5_MV_PROVIDER=3", true);   /* LumeniteFX Kernel motion vectors */
    dlss_ini_put(t, "INPUT", "KeyOverlay", "36,0,0,0", true);                              /* Home: ReShade's own overlay */
    dlss_ini_put(t, "OVERLAY", "TutorialProgress", "4", true);
    {   /* T99z90: RenoDX without nvngx_dlssnr.dll is not loaded at all (ReShade's own DisabledAddons list, "name@file"); the user's
         * other entries are kept */
        static const char* const tok = "RenoDX DLSS5@renodx-dlss5.addon64";
        std::string cur = dlss_ini_get(t, "ADDON", "DisabledAddons"), out; size_t p0 = 0;
        while (p0 <= cur.size()) {
            size_t c = cur.find(',', p0); std::string it = dlss_trim(cur.substr(p0, c == std::string::npos ? std::string::npos : c - p0));
            if (!it.empty() && it != tok) out += (out.empty() ? "" : ",") + it;
            if (c == std::string::npos) break;
            p0 = c + 1;
        }
        if (g_dlss_nr_avail == 2) out += (out.empty() ? "" : ",") + std::string(tok);
        if (out != cur) dlss_ini_put(t, "ADDON", "DisabledAddons", out, false);
    }
    const char* S = "RenoDX.DLSS5";
    dlss_ini_put(t, S, "EnableHooks", "2", false);
    dlss_ini_put(t, S, "NeuralUplift", d->neural && g_dlss_nr_avail == 1 ? "1" : "0", false);
    dlss_ini_put(t, S, "NREnableUpscaling", "0", false);
    dlss_ini_put(t, S, "NRStyle", std::to_string(d->style < 0 || d->style > 2 ? 0 : d->style), false);
    dlss_ini_put(t, S, "NRPreset", std::to_string(d->preset < 0 || d->preset > 3 ? 0 : d->preset), false);
    dlss_ini_put(t, S, "NRIntensity", dlss_f(d->intensity), false);
    dlss_ini_put(t, S, "NRGlobalTone", dlss_f(d->global_tone), false);
    dlss_ini_put(t, S, "NRLocalTone", dlss_f(d->local_tone), false);
    dlss_ini_put(t, S, "NRLocalStructure", dlss_f(d->structure), false);
    dlss_ini_put(t, S, "NRSkinStructure", dlss_f(d->skin), false);
    dlss_ini_put(t, S, "NRAutoMask", d->auto_mask ? "1" : "0", false);
    dlss_ini_put(t, S, "NRUICorrection", d->ui_correction ? "1" : "0", false);
    dlss_ini_put(t, S, "NRToggleKey", std::to_string(k_dlss_toggle_vk), false);
    dlss_ini_put(t, S, "NRScreenshotKey", std::to_string(k_dlss_shot_vk), false);
    if (!dlss_write("ReShade.ini", t)) fprintf(stderr, "[dlss] T99z49: could not write ReShade.ini\n");
    if (GetFileAttributesA("ReShadePreset.ini") == INVALID_FILE_ATTRIBUTES)
        dlss_write("ReShadePreset.ini", "\nTechniques=Lumenite_Kernel@lumenite_Kernel.fx,DLSS5_Feed@DLSS5_Feed.fx\n\n"
                                        "TechniqueSorting=Lumenite_Kernel@lumenite_Kernel.fx,DLSS5_Feed@DLSS5_Feed.fx\n\n"
                                        "PreprocessorDefinitions=DLSS5_MV_PROVIDER=3\n\n[DLSS5_Feed.fx]\nPreprocessorDefinitions=DLSS5_MV_PROVIDER=3\n");
    gc2pc_dlss_feed_write(d);
    MoveFileExA("dlss5-feed.log", "dlss5-feed_last_run.log", MOVEFILE_REPLACE_EXISTING);   /* T99z56: dlss5-feed.log then holds only this run */
    wchar_t path[MAX_PATH * 2]; DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH * 2);
    if (!n || n >= MAX_PATH * 2) return g_dlss_state = 3;
    wchar_t* slash = wcsrchr(path, L'\\'); if (!slash) return g_dlss_state = 3;
    wcscpy_s(slash + 1, (size_t)(MAX_PATH * 2 - (slash + 1 - path)), L"ReShade64.dll");
    HMODULE m = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) { fprintf(stderr, "[dlss] T99z49: ReShade64.dll could not be loaded (error %lu); running without DLSS\n", (unsigned long)GetLastError()); return g_dlss_state = 3; }
    g_dlss_nr = d->neural && g_dlss_nr_avail == 1 ? 1 : 0;
    fprintf(stderr, "[dlss] T99z49: ReShade loaded (DLSS 5 on, neural rendering %s, style %d, work resolution %d%%); the renderer uses Direct3D 11\n",
            g_dlss_nr ? "on" : g_dlss_nr_avail == 1 ? "off" : "not available", d->style, d->work_res);
    return g_dlss_state = 1;
}
extern "C" int gc2pc_dlss_state(void) { return g_dlss_state; }
extern "C" int gc2pc_dlss_nr_avail(void) { return g_dlss_state == 1 ? g_dlss_nr_avail : 0; }

/* T99z57: NVIDIA Smooth Motion (T99z51-T99z55, driver profile through NvAPI) is removed: frame generation is gc2pc's own now
 * (runtime/patches/framegen.inc, in the renderer). */
extern "C" void gc2pc_dlss_poll(void) {
    if (g_dlss_state != 1) return;
    /* T99z56 gc2pc_feedwatch: the Feeder stops itself for good when its D3D12 device is removed (a GPU hang in the neural
     * rendering pass: Pokemon Colosseum entering a match, 0x887A0006).  The game then renders without DLSS and F1 changes do
     * nothing, so F1 says so.  dlss5-feed.log is read every ~2 s while it grows. */
    {
        static unsigned n = 0; static long long seen = 0;
        if ((n++ % 120) == 0) {
            WIN32_FILE_ATTRIBUTE_DATA fa;
            if (GetFileAttributesExA("dlss5-feed.log", GetFileExInfoStandard, &fa)) {
                const long long size = ((long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
                if (size != seen) {
                    seen = size; const std::string t = dlss_read("dlss5-feed.log");
                    if (t.find("stopped: the D3D12 device was removed") != std::string::npos || t.find("] stopped:") != std::string::npos) {
                        g_dlss_state = 5;
                        fprintf(stderr, "[dlss] T99z56: the DLSS5-Feeder stopped after a GPU error (its D3D12 device was removed, see dlss5-feed.log); DLSS and neural rendering are off until the game restarts\n");
                        return;
                    }
                }
            }
        }
    }
    if (!g_dlss_hooked && (g_dlss_poll_n++ % 30) == 0) {
        HMODULE r = GetModuleHandleW(L"renodx-dlss5.addon64");
        if (r) {
            if (!getenv("GC2PC_NO_DLSSLIVE") && dlss_reno_check((BYTE*)r)) {
                g_reno = (BYTE*)r; g_dlss_hooked = 2;
                fprintf(stderr, "[dlss] T99z50: RenoDX DLSS5 v4.7 found (fingerprint matches): every DLSS setting in F1 applies while playing\n");
            } else {
                g_dlss_hooked = dlss_hook_iat(r) ? 1 : -1;
                fprintf(stderr, g_dlss_hooked > 0 ? "[dlss] T99z50: RenoDX DLSS5 found, not the v4.7 build gc2pc knows: neural rendering on/off applies while playing, its other settings after a restart\n"
                                                  : "[dlss] T99z49: RenoDX DLSS5 found, but its key reads could not be hooked; neural rendering on/off applies after a restart\n");
            }
        } else if (g_dlss_poll_n == 30 * 40 && g_dlss_nr_avail == 1) fprintf(stderr, "[dlss] T99z49: RenoDX DLSS5 is not loaded after 40 s (see ReShade.log)\n");
    }
    if (g_dlss_hooked == 1 && g_dlss_vk_logged < 4 && g_dlss_vk_seen[g_dlss_vk_logged]) {   /* which keys RenoDX polls (diagnostics) */
        fprintf(stderr, "[dlss] T99z49: RenoDX reads key 0x%lx%s\n", (unsigned long)g_dlss_vk_seen[g_dlss_vk_logged], g_dlss_vk_seen[g_dlss_vk_logged] == k_dlss_toggle_vk ? " (its neural rendering toggle)" : "");
        g_dlss_vk_logged++;
    }
}
extern "C" int gc2pc_dlss_live_level(void) { return g_dlss_state != 1 ? 0 : g_dlss_hooked == 2 ? 2 : g_dlss_hooked == 1 ? 1 : 0; }
extern "C" int gc2pc_dlss_nr_live(void) { return gc2pc_dlss_live_level() > 0; }
extern "C" int gc2pc_dlss_nr_on(void) { return g_reno ? (int)g_reno_now.neural : (int)g_dlss_nr; }
/* T99z50 gc2pc_dlsslive: hand RenoDX the F1 values that differ from what it has, in the order its overlay would */
extern "C" void gc2pc_dlss_apply(const Gc2pcDlss* d) {
    if (!g_reno) { gc2pc_dlss_nr_set(d->neural); return; }
    Gc2pcDlss& n = g_reno_now; bool dirty = false, rearm = false;
    if (d->preset != n.preset) { reno_i(RS_PRESET, d->preset < 0 || d->preset > 3 ? 0 : d->preset); n.preset = d->preset; rearm = true; }
    if (d->style != n.style) { reno_i(RS_STYLE, d->style < 0 || d->style > 2 ? 0 : d->style); n.style = d->style; dirty = true; }
    if (d->intensity != n.intensity) { reno_f(RS_INT, d->intensity); n.intensity = d->intensity; dirty = true; }
    if (d->global_tone != n.global_tone) { reno_f(RS_GTONE, d->global_tone); n.global_tone = d->global_tone; dirty = true; }
    if (d->local_tone != n.local_tone) { reno_f(RS_LTONE, d->local_tone); n.local_tone = d->local_tone; dirty = true; }
    if (d->structure != n.structure) { reno_f(RS_STRUCT, d->structure); n.structure = d->structure; dirty = true; }
    if (d->skin != n.skin) { reno_f(RS_SKIN, d->skin); n.skin = d->skin; dirty = true; }
    if (!d->auto_mask != !n.auto_mask) { reno_b(RS_MASK, d->auto_mask); n.auto_mask = d->auto_mask; dirty = true; }
    if (!d->ui_correction != !n.ui_correction) { reno_b(RS_UIC, d->ui_correction); n.ui_correction = d->ui_correction; dirty = true; }
    if (!d->neural != !n.neural) {
        reno_b(RS_NR, d->neural); n.neural = d->neural; if (d->neural) rearm = true;
        fprintf(stderr, "[dlss] T99z50: F1: neural rendering %s\n", d->neural ? "on" : "off");
    }
    if (dirty) reno_b(RS_DIRTY, 1);
    if (rearm) reno_rearm();
    if (dirty || rearm) {   /* T99z54: what RenoDX holds now, read back from its memory (shows the write landed) */
        float fi, fg, fl, fs, fk; memcpy(&fi, g_reno + k_reno[RS_INT].target, 4); memcpy(&fg, g_reno + k_reno[RS_GTONE].target, 4);
        memcpy(&fl, g_reno + k_reno[RS_LTONE].target, 4); memcpy(&fs, g_reno + k_reno[RS_STRUCT].target, 4); memcpy(&fk, g_reno + k_reno[RS_SKIN].target, 4);
        static const char* sn[] = {"default", "natural", "cinematic"}; int sv; memcpy(&sv, g_reno + k_reno[RS_STYLE].target, 4); int pv; memcpy(&pv, g_reno + k_reno[RS_PRESET].target, 4);
        fprintf(stderr, "[dlss] T99z54: F1: RenoDX now style %d (%s), preset %d, intensity %.2f, global tone %.2f, local tone %.2f, structure %.2f, skin %.2f, mask %d, UI correction %d, neural %d\n",
                sv, sv >= 0 && sv <= 2 ? sn[sv] : "?", pv, fi, fg, fl, fs, fk, (int)g_reno[k_reno[RS_MASK].target], (int)g_reno[k_reno[RS_UIC].target], (int)g_reno[k_reno[RS_NR].target]);
    }
}
extern "C" void gc2pc_dlss_nr_set(int on) {
    if (g_reno) { Gc2pcDlss d = g_reno_now; d.neural = on; gc2pc_dlss_apply(&d); return; }
    if (g_dlss_hooked != 1) return;
    for (;;) {   /* where RenoDX will be once a pending press is taken; a second change before that cancels the press */
        const LONG pend = g_dlss_force;
        if ((on != 0) == ((g_dlss_nr != 0) != (pend != 0))) return;
        if (InterlockedCompareExchange(&g_dlss_force, pend ? 0 : 1, pend) == pend) break;
    }
    fprintf(stderr, "[dlss] T99z49: F1: neural rendering %s\n", on ? "on" : "off");
}

/* ------------------------------------------------------------------------------------------------------------------------
 * T99z58 gc2pc_smoothoff: NVIDIA Smooth Motion is turned OFF for this exe in the NVIDIA driver profile.
 * Builds T99z51-T99z55 switched Smooth Motion on in the driver profile of each exe that had frame generation on (or it was
 * switched on in the NVIDIA app).  T99z57 removed that code, but a driver profile keeps its settings: the driver still made
 * its own in-between frames for those exes, with frame generation off in F1 (Paper Mario, Soulcalibur II: the "AI" look and a
 * fuzzy FPS counter).  gc2pc's own frame generation replaces Smooth Motion, so at start-up (before the renderer exists):
 *   - every Smooth Motion "enable" setting in this exe's profile that is on is set to 0;
 *   - when the exe has no profile and Smooth Motion is on in the global profile, a profile "gc2pc <exe>" is made with it 0
 *     (the global setting itself, used by other programs, is not changed).
 * Saving can need administrator rights: one elevated helper run (--gc2pc-smooth-off, one Windows prompt).  The driver reads the
 * profile when a program starts, so after a change the exe starts itself again once.  Structures as in NVIDIA's MIT nvapi.h.
 * GC2PC_NO_SMOOTHOFF=1: the driver profile is not touched. */
namespace nvdrs {
typedef unsigned int u32; typedef unsigned short u16;
enum { UNI = 2048, BIN = 4096 };
#pragma pack(push, 4)
struct Setting { u32 version; u16 settingName[UNI]; u32 settingId; u32 settingType; u32 settingLocation; u32 isCurrentPredefined; u32 isPredefinedValid;
                 union { u32 u32Pre; struct { u32 len; unsigned char data[BIN]; } binPre; u16 wszPre[UNI]; unsigned long long u64Pre; };
                 union { u32 u32Cur; struct { u32 len; unsigned char data[BIN]; } binCur; u16 wszCur[UNI]; unsigned long long u64Cur; }; };
#pragma pack(pop)
#pragma pack(push, 8)
struct App4 { u32 version; u32 isPredefined; u16 appName[UNI]; u16 userFriendlyName[UNI]; u16 launcher[UNI]; u16 fileInFolder[UNI];
              u32 isMetro : 1; u32 isCommandLine : 1; u32 reserved : 30; u16 commandLine[UNI]; };
struct Profile1 { u32 version; u16 profileName[UNI]; u32 gpuSupport; u32 isPredefined; u32 numOfApps; u32 numOfSettings; };
#pragma pack(pop)
static inline u32 ver(size_t size, u32 v) { return (u32)size | (v << 16); }
enum : int { OK = 0, PRIVILEGE = -137, SETTING_NOT_FOUND = -160, PROFILE_NOT_FOUND = -163, EXE_NOT_FOUND = -166 };
const u32 SM_ENABLE = 0xB0D384C0u;   /* "Smooth Motion - Enable" as NVIDIA Profile Inspector lists it; the driver's own names decide */
typedef void* (__cdecl* QI)(u32);
typedef int (__cdecl* F0)(void);
typedef int (__cdecl* FH)(void*);
typedef int (__cdecl* FHp)(void**);
typedef int (__cdecl* FHh)(void*, void**);
typedef int (__cdecl* FFind)(void*, u16*, void**, App4*);
typedef int (__cdecl* FCreateProf)(void*, Profile1*, void**);
typedef int (__cdecl* FCreateApp)(void*, void*, App4*);
typedef int (__cdecl* FGet)(void*, void*, u32, Setting*);
typedef int (__cdecl* FSet)(void*, void*, Setting*);
typedef int (__cdecl* FEnumIds)(u32*, u32*);
typedef int (__cdecl* FNameFromId)(u32, u16 (*)[UNI]);
typedef int (__cdecl* FEnumSet)(void*, void*, u32, u32*, Setting*);
}
static std::string sm_name(const nvdrs::u16* w) { std::string s; for (int i = 0; i < nvdrs::UNI && w[i]; i++) s += (char)(w[i] < 128 ? w[i] : '?'); return s; }
static void sm_wcopy(nvdrs::u16* dst, const wchar_t* src) { size_t i = 0; for (; src[i] && i < nvdrs::UNI - 1; i++) dst[i] = (nvdrs::u16)src[i]; dst[i] = 0; }
/* a Smooth Motion on/off setting (not its API list, debug or flip options), by the driver's own name */
static bool sm_is_enable(const std::string& name) {
    const std::string l = dlss_lower(name);
    return l.find("smooth motion") != std::string::npos && l.find("api") == std::string::npos && l.find("debug") == std::string::npos &&
           l.find("flip") == std::string::npos && l.find("indicator") == std::string::npos && l.find("overlay") == std::string::npos;
}
/* returns NvAPI status; *changed = something was set to 0 (and saved when save) */
static int sm_off(bool save, bool* changed, const char** step) {
    using namespace nvdrs; *changed = false; *step = "nvapi64.dll";
    HMODULE nv = LoadLibraryW(L"nvapi64.dll"); if (!nv) return -1000;
    QI qi = (QI)(void*)GetProcAddress(nv, "nvapi_QueryInterface"); if (!qi) return -1001;
    F0 init = (F0)qi(0x0150e828); FHp create = (FHp)qi(0x0694d52e); FH load = (FH)qi(0x375dbd6b), saveS = (FH)qi(0xfcbc7e14), destroy = (FH)qi(0xdad9cff8);
    FFind find = (FFind)qi(0xeee566b2); FCreateProf cprof = (FCreateProf)qi(0xcc176068); FCreateApp capp = (FCreateApp)qi(0x4347a9de);
    FGet get = (FGet)qi(0x73bf8338); FSet set = (FSet)qi(0x577dd202); FHh global = (FHh)qi(0x617bff9f);   /* NvAPI_DRS_GetCurrentGlobalProfile */
    FEnumIds enids = (FEnumIds)qi(0xf020614a); FNameFromId nm = (FNameFromId)qi(0xd61cbe6e); FEnumSet es = (FEnumSet)qi(0xae3039da);
    if (!init || !create || !load || !saveS || !destroy || !find || !cprof || !capp || !get || !set) return -1002;
    *step = "Initialize"; int r = init(); if (r != OK) return r;
    void* sess = nullptr; *step = "CreateSession"; if ((r = create(&sess)) != OK) return r;
    wchar_t path[MAX_PATH * 2]; DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH * 2); const wchar_t* exe = path;
    if (n) { const wchar_t* sl = wcsrchr(path, L'\\'); if (sl) exe = sl + 1; }
    static App4 app; static Profile1 prof; static Setting st; static u16 name[UNI];
    std::vector<u32> ids;   /* the driver's Smooth Motion on/off settings */
    void* hprof = nullptr;
    *step = "LoadSettings"; if ((r = load(sess)) != OK) goto out;
    if (enids && nm) {
        u32 cnt = 32768; u32* all = (u32*)malloc(cnt * sizeof(u32));
        if (all && (enids(all, &cnt) == OK || cnt)) {
            if (cnt > 32768) cnt = 32768;
            for (u32 i = 0; i < cnt; i++) { memset(name, 0, sizeof name); if (nm(all[i], &name) == OK && sm_is_enable(sm_name(name))) ids.push_back(all[i]); }
        }
        free(all);
    }
    if (ids.empty()) ids.push_back(SM_ENABLE);
    memset(&app, 0, sizeof app); app.version = ver(sizeof app, 4);
    { u16 en[UNI]; sm_wcopy(en, exe); *step = "FindApplicationByName"; r = find(sess, en, &hprof, &app); }
    if (r == OK) {
        /* the exe's own profile: every Smooth Motion on/off setting that is on -> 0 */
        std::vector<u32> on;
        for (u32 id : ids) { memset(&st, 0, sizeof st); st.version = ver(sizeof st, 1); if (get(sess, hprof, id, &st) == OK && st.settingType == 0 && st.u32Cur) on.push_back(id); }
        if (es) {   /* settings the profile holds that the driver's list did not name (older/newer drivers) */
            u32 cnt = 64; Setting* sv = (Setting*)calloc(cnt, sizeof(Setting));
            if (sv) { for (u32 i = 0; i < cnt; i++) sv[i].version = ver(sizeof(Setting), 1);
                if (es(sess, hprof, 0, &cnt, sv) == OK || cnt) for (u32 i = 0; i < cnt && i < 64; i++) {
                    std::string sn = sm_name(sv[i].settingName); if (sn.empty() && nm) { memset(name, 0, sizeof name); if (nm(sv[i].settingId, &name) == OK) sn = sm_name(name); }
                    if (sv[i].settingType == 0 && sv[i].u32Cur && sm_is_enable(sn) && std::find(on.begin(), on.end(), sv[i].settingId) == on.end()) on.push_back(sv[i].settingId); }
                free(sv); }
        }
        for (u32 id : on) {
            memset(&st, 0, sizeof st); st.version = ver(sizeof st, 1); st.settingId = id; st.settingType = 0; st.u32Cur = 0;
            *step = "SetSetting(Smooth Motion = 0)"; if ((r = set(sess, hprof, &st)) != OK) goto out;
            fprintf(stderr, "[framegen] T99z58: NVIDIA Smooth Motion setting 0x%08X was on in this exe's driver profile: set to off\n", id);
            *changed = true;
        }
    } else if (r == EXE_NOT_FOUND || r == PROFILE_NOT_FOUND) {
        /* no profile of its own: is Smooth Motion on for every program? then this exe gets a profile with it off */
        void* g = nullptr; bool gon = false;
        if (global && global(sess, &g) == OK && g) for (u32 id : ids) { memset(&st, 0, sizeof st); st.version = ver(sizeof st, 1); if (get(sess, g, id, &st) == OK && st.settingType == 0 && st.u32Cur) gon = true; }
        r = OK;
        if (gon) {
            memset(&prof, 0, sizeof prof); prof.version = ver(sizeof prof, 1); prof.gpuSupport = 0x3;
            std::wstring pn = std::wstring(L"gc2pc ") + exe; sm_wcopy(prof.profileName, pn.c_str());
            *step = "CreateProfile"; if ((r = cprof(sess, &prof, &hprof)) != OK) goto out;
            memset(&app, 0, sizeof app); app.version = ver(sizeof app, 4); sm_wcopy(app.appName, exe);
            *step = "CreateApplication"; if ((r = capp(sess, hprof, &app)) != OK) goto out;
            for (u32 id : ids) { memset(&st, 0, sizeof st); st.version = ver(sizeof st, 1); st.settingId = id; st.settingType = 0; st.u32Cur = 0; set(sess, hprof, &st); }
            fprintf(stderr, "[framegen] T99z58: NVIDIA Smooth Motion is on for all programs (global profile): this exe got its own profile with it off\n");
            *changed = true;
        }
    } else goto out;
    r = OK;
    if (*changed && save) { *step = "SaveSettings"; r = saveS(sess); }
out:
    destroy(sess);
    return r;
}
/* main(): "--gc2pc-smooth-off" = the elevated helper run (before the log is opened); returns its exit code, or -1 */
extern "C" int gc2pc_smoothoff_helper(int argc, char** argv) {
    for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "--gc2pc-smooth-off")) { bool ch; const char* step; return sm_off(true, &ch, &step) == nvdrs::OK ? (ch ? 10 : 11) : 2; }
    return -1;
}
/* main(), before the renderer: 1 = the profile was changed (the exe should start again so the driver reads it) */
extern "C" int gc2pc_smoothoff_start(void) {
    if (getenv("GC2PC_NO_SMOOTHOFF")) { fprintf(stderr, "[framegen] T99z58: GC2PC_NO_SMOOTHOFF=1: the NVIDIA driver profile is not checked\n"); return 0; }
    remove("framegen_by_gc2pc.txt");   /* T99z54's marker: no longer used */
    bool changed = false; const char* step = "";
    int r = sm_off(true, &changed, &step);
    if (r <= -1000) return 0;   /* no NVIDIA driver */
    if (r == nvdrs::PRIVILEGE) {
        wchar_t path[MAX_PATH * 2]; GetModuleFileNameW(nullptr, path, MAX_PATH * 2);
        SHELLEXECUTEINFOW sei; memset(&sei, 0, sizeof sei); sei.cbSize = sizeof sei; sei.fMask = SEE_MASK_NOCLOSEPROCESS;
        sei.lpVerb = L"runas"; sei.lpFile = path; sei.lpParameters = L"--gc2pc-smooth-off"; sei.nShow = SW_HIDE;
        fprintf(stderr, "[framegen] T99z58: NVIDIA Smooth Motion is on for this exe; turning it off needs administrator rights: asking Windows once\n");
        DWORD code = 2;
        if (ShellExecuteExW(&sei) && sei.hProcess) { WaitForSingleObject(sei.hProcess, 60000); GetExitCodeProcess(sei.hProcess, &code); CloseHandle(sei.hProcess); }
        if (code == 10 || code == 11) { r = nvdrs::OK; changed = code == 10; }
    }
    if (r != nvdrs::OK) {
        fprintf(stderr, "[framegen] T99z58: could not check NVIDIA Smooth Motion in the driver profile: %s returned NvAPI %d. If the picture looks "
                        "interpolated, turn it off by hand: NVIDIA app > Graphics > Program settings > this exe > Smooth Motion: Off\n", step, r);
        return 0;
    }
    if (!changed) { fprintf(stderr, "[framegen] T99z58: NVIDIA Smooth Motion is off for this exe\n"); return 0; }
    if (getenv("GC2PC_SMOOTHOFF_RESTARTED")) { fprintf(stderr, "[framegen] T99z58: NVIDIA Smooth Motion turned off (takes effect at the next start)\n"); return 0; }
    fprintf(stderr, "[framegen] T99z58: NVIDIA Smooth Motion turned off; starting again so the driver reads the profile\n");
    return 1;
}
#else
extern "C" int gc2pc_dlss_start(const Gc2pcDlss* d) { (void)d; return 0; }
extern "C" int gc2pc_dlss_state(void) { return 0; }
extern "C" int gc2pc_dlss_nr_avail(void) { return 0; }
extern "C" void gc2pc_dlss_poll(void) {}
extern "C" int gc2pc_dlss_live_level(void) { return 0; }
extern "C" int gc2pc_dlss_nr_live(void) { return 0; }
extern "C" int gc2pc_dlss_nr_on(void) { return 0; }
extern "C" void gc2pc_dlss_apply(const Gc2pcDlss* d) { (void)d; }
extern "C" void gc2pc_dlss_nr_set(int on) { (void)on; }
extern "C" void gc2pc_dlss_feed_write(const Gc2pcDlss* d) { (void)d; }
extern "C" int gc2pc_smoothoff_helper(int argc, char** argv) { (void)argc; (void)argv; return -1; }
extern "C" int gc2pc_smoothoff_start(void) { return 0; }
#endif

/* ------------------------------------------------------------------------------------------------------------------------
 * T99z62 gc2pc_handoff: the GameCube Menu hands the screen to the game it starts without the window closing and another
 * opening.  The menu (launcher.cpp) puts its window above all others, starts the game with GC2PC_HANDOFF="<menu pid>,x,y,
 * w,h,fullscreen" and waits (window messages still handled) for the event Local\gc2pc_handoff_<menu pid>.  The game opens
 * its window at the menu's place and size (platform_aurora.cpp platform_init), signals the event after its first frames,
 * and when the menu has gone it comes to the front.  The menu's black screen stays on top until then.  After 20 s without
 * the signal the menu closes anyway.  GC2PC_NO_HANDOFF=1 (menu side): the old way (the menu closes at once). */
extern "C" { extern const char gc2pc_handoff_marker[]; const char gc2pc_handoff_marker[] = "gc2pc-handoff-v1"; }   /* the menu looks for this in a game's exe */
#ifdef _WIN32
static HANDLE g_handoff_event = nullptr;
extern "C" void platform_pump_os(void);
extern "C" int gc2pc_handoff_prepare(void* hwnd) {
    char name[64]; snprintf(name, sizeof name, "Local\\gc2pc_handoff_%lu", (unsigned long)GetCurrentProcessId());
    if (!g_handoff_event) g_handoff_event = CreateEventA(nullptr, TRUE, FALSE, name);
    if (!g_handoff_event) return 0;
    ResetEvent(g_handoff_event);
    if (hwnd) SetWindowPos((HWND)hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    return (int)GetCurrentProcessId();   /* the menu's process id (0 = no handoff) */
}
extern "C" int gc2pc_handoff_wait(unsigned ms, unsigned pid) {
    if (!g_handoff_event) return 0;
    if (pid) AllowSetForegroundWindow((DWORD)pid);
    const ULONGLONG end = GetTickCount64() + ms;
    while (GetTickCount64() < end) {
        if (WaitForSingleObject(g_handoff_event, 15) == WAIT_OBJECT_0) return 1;
        platform_pump_os();
    }
    return 0;
}
static HANDLE g_handoff_parent = nullptr; static unsigned long g_handoff_ppid = 0; static int g_handoff_frames = -1;
extern "C" int gc2pc_handoff_child_init(int* x, int* y, int* w, int* h, int* fs) {
    char b[128]; DWORD n = GetEnvironmentVariableA("GC2PC_HANDOFF", b, (DWORD)sizeof b);
    if (!n || n >= sizeof b) return 0;
    SetEnvironmentVariableA("GC2PC_HANDOFF", nullptr); _putenv("GC2PC_HANDOFF=");
    unsigned long pid = 0; if (sscanf(b, "%lu,%d,%d,%d,%d,%d", &pid, x, y, w, h, fs) != 6 || !pid) return 0;
    g_handoff_ppid = pid; g_handoff_parent = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid); g_handoff_frames = 0;
    fprintf(stderr, "[handoff] T99z62 (%s): started by the GameCube Menu (pid %lu): window at %d,%d %dx%d%s\n", gc2pc_handoff_marker, pid, *x, *y, *w, *h, *fs ? " fullscreen" : "");
    return 1;
}
extern "C" int gc2pc_handoff_child_frame(void) {   /* each presented frame; 1 = the menu has gone: come to the front */
    if (g_handoff_frames < 0) return 0;
    if (++g_handoff_frames == 6) {
        char name[64]; snprintf(name, sizeof name, "Local\\gc2pc_handoff_%lu", g_handoff_ppid);
        HANDLE e = OpenEventA(EVENT_MODIFY_STATE, FALSE, name); if (e) { SetEvent(e); CloseHandle(e); }
    }
    if (g_handoff_frames >= 6 && (!g_handoff_parent || WaitForSingleObject(g_handoff_parent, 0) == WAIT_OBJECT_0)) {
        if (g_handoff_parent) CloseHandle(g_handoff_parent);
        g_handoff_parent = nullptr; g_handoff_frames = -1; return 1;
    }
    if (g_handoff_frames > 60 * 30) { g_handoff_frames = -1; return 1; }
    return 0;
}
#else
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
extern "C" int gc2pc_handoff_prepare(void* hwnd) { (void)hwnd; return (int)getpid(); }
extern "C" int gc2pc_handoff_wait(unsigned ms, unsigned pid) { (void)ms; (void)pid; return 0; }
extern "C" int gc2pc_handoff_child_init(int* x, int* y, int* w, int* h, int* fs) {
    const char* v = getenv("GC2PC_HANDOFF"); if (!v || !*v) return 0;
    unsigned long pid = 0; const int ok = sscanf(v, "%lu,%d,%d,%d,%d,%d", &pid, x, y, w, h, fs) == 6; unsetenv("GC2PC_HANDOFF");
    if (ok) fprintf(stderr, "[handoff] T99z62 (%s): started by the GameCube Menu (pid %lu): window at %d,%d %dx%d%s\n", gc2pc_handoff_marker, pid, *x, *y, *w, *h, *fs ? " fullscreen" : "");
    return ok;
}
extern "C" int gc2pc_handoff_child_frame(void) { return 0; }
#endif

/* ------------------------------------------------------------------------------------------------------------------------
 * T99z82 gc2pc_resetsys: F1 > Reset System goes back to the GameCube BIOS, as the console's Reset button would with no disc
 * loader in the way: the GameCube Menu (GameCubeMenu.exe, made from the user's own BIOS; it sits in the gc2pc folder, two folders
 * above Ports\<game>) is started in its own folder, then the game closes (platform_aurora.cpp).  The folders above the game's
 * own are searched, nearest first; the GameCube Menu itself finds its own exe and starts again.  The new copy waits for this one
 * to finish exiting (TTYD_RESTART_WAIT_PID, as Restart game does).  Returns 0 when no GameCube Menu was found or it did not start. */
/* T99z85 gc2pc_gbpakmenu: the same, with GC2PC_MENU_OPEN for the new menu (gbalist: open on the Game Boy list) */
extern "C" int gc2pc_spawn_menu(void);
extern "C" int gc2pc_spawn_menu_open(const char* open) {
#ifdef _WIN32
    SetEnvironmentVariableA("GC2PC_MENU_OPEN", open);
    const int r = gc2pc_spawn_menu();
    SetEnvironmentVariableA("GC2PC_MENU_OPEN", nullptr);
#else
    setenv("GC2PC_MENU_OPEN", open, 1);
    const int r = gc2pc_spawn_menu();
    unsetenv("GC2PC_MENU_OPEN");
#endif
    return r;
}
#ifdef _WIN32
#include <string>
extern "C" int gc2pc_spawn_menu(void) {
    wchar_t self[4096]; const DWORD n = GetModuleFileNameW(nullptr, self, 4096);
    if (!n || n >= 4096) return 0;
    std::wstring dir(self);
    for (int up = 0; up < 4; up++) {
        const size_t s = dir.find_last_of(L"\\/"); if (s == std::wstring::npos) break;
        dir.resize(s);
        std::wstring menu = dir + L"\\GameCubeMenu.exe";
        if (GetFileAttributesW(menu.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        char pid[32]; snprintf(pid, sizeof pid, "%lu", (unsigned long)GetCurrentProcessId());
        SetEnvironmentVariableA("TTYD_RESTART_WAIT_PID", pid);
        SetEnvironmentVariableA("GC2PC_HANDOFF", nullptr);   /* (a game started by the menu has this: the new menu is not a handed-off game) */
        std::wstring cmd = L"\"" + menu + L"\"";
        STARTUPINFOW si = {}; si.cb = sizeof si; PROCESS_INFORMATION pi = {};
        const BOOL ok = CreateProcessW(menu.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi);
        SetEnvironmentVariableA("TTYD_RESTART_WAIT_PID", nullptr);
        fprintf(stderr, "[reset] T99z82: Reset System: %s the GameCube Menu (%ls)\n", ok ? "starting" : "could not start", menu.c_str());
        if (!ok) return 0;
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        return 1;
    }
    fprintf(stderr, "[reset] T99z82: Reset System: no GameCubeMenu.exe in the folders above this game\n");
    return 0;
}
#else
#include <string>
#include <unistd.h>
#include <limits.h>
#include <stdlib.h>
extern "C" int gc2pc_spawn_menu(void) {   /* (the Linux test rig: an executable named GameCubeMenu) */
    char self[PATH_MAX]; const ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    if (n <= 0) return 0;
    self[n] = 0; std::string dir(self);
    for (int up = 0; up < 4; up++) {
        const size_t s = dir.find_last_of('/'); if (s == std::string::npos || s == 0) break;
        dir.resize(s);
        const std::string menu = dir + "/GameCubeMenu";
        if (access(menu.c_str(), X_OK) != 0) continue;
        char pid[32]; snprintf(pid, sizeof pid, "%lu", (unsigned long)getpid());
        const pid_t c = fork();
        if (c == 0) { setenv("TTYD_RESTART_WAIT_PID", pid, 1); unsetenv("GC2PC_HANDOFF"); if (chdir(dir.c_str()) == 0) execl(menu.c_str(), menu.c_str(), (char*)nullptr); _exit(127); }
        fprintf(stderr, "[reset] T99z82: Reset System: %s the GameCube Menu (%s)\n", c > 0 ? "starting" : "could not start", menu.c_str());
        return c > 0;
    }
    fprintf(stderr, "[reset] T99z82: Reset System: no GameCubeMenu in the folders above this game\n");
    return 0;
}
#endif
