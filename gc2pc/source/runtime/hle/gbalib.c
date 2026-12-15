/* T99z72 gc2pc_gbaconv: the Game Boy inside the virtual Game Boy Player (gbplayer.c) is a converted Game Boy Advance game.
 *
 * The GameCube Menu puts a cartridge in the Player: GC2PC_GBA_CART = its folder in gc2pc\GBA (gba.json names the cartridge
 * image and its save; gba.dll is the game converted ahead of time, see runtime/gba/gba_api.h), GC2PC_GBA_BIOS = the player's
 * own GBA BIOS file.  When the Game Boy comes out of reset the library is loaded and the game started; each sound block the
 * disc reads runs the game for that block's time (4096 of its cycles = 8 samples), each picture strip is 4 lines of its last
 * finished picture, the buttons come from the disc's key register.  The battery save goes to save.sav in the cartridge's
 * folder 2 s after the game last wrote it, and when the Game Boy stops or the program ends (the first start reads the save
 * named in gba.json).  No cartridge, or one not converted yet: gbplayer.c keeps its test picture and tone.
 * This file is kept apart from the runtime headers because it needs <windows.h> for loading the library.
 * GC2PC_NO_GBACONV=1: never load a game (test picture and tone). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#include <stdint.h>

void gbalib_stop(void);
static int gbp_conv_on(void) { static int t = -1; if (t < 0) t = getenv("GC2PC_NO_GBACONV") == NULL; return t; }
static struct {
    void* mod; void* g; int tried, stopped;
    int (*version)(void); const char* (*title)(void); const char* (*error)(void);
    void* (*open)(const uint8_t*, uint32_t, const uint8_t*, uint32_t, const uint8_t*, uint32_t);
    void (*keys)(void*, uint32_t); int (*run)(void*, int32_t); const uint16_t* (*picture)(void*, uint32_t*);
    int (*sound)(void*, int16_t*, int); const uint8_t* (*save)(void*, uint32_t*, int*); void (*close)(void*);
    char dir[1024]; unsigned long long save_at, now; int save_due;
    int16_t last[2];
} g_gba;

#ifdef _WIN32
static wchar_t* gbp_wide(const char* s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t* w = (wchar_t*)malloc((size_t)(n > 0 ? n : 1) * sizeof *w); if (!w) return NULL;
    if (n <= 0 || !MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n)) w[0] = 0;
    return w;
}
#endif
static FILE* gbp_fopen(const char* utf8, const char* mode) {
#ifdef _WIN32
    wchar_t* p = gbp_wide(utf8); wchar_t m[8]; int i = 0; for (; mode[i] && i < 7; i++) m[i] = (wchar_t)mode[i]; m[i] = 0;
    FILE* f = p ? _wfopen(p, m) : NULL; free(p); return f;
#else
    return fopen(utf8, mode);
#endif
}
static void gbp_env(const char* name, char* out, size_t cap) {   /* an environment value as UTF-8 */
    out[0] = 0;
#ifdef _WIN32
    wchar_t wn[64]; int i = 0; for (; name[i] && i < 63; i++) wn[i] = (wchar_t)name[i]; wn[i] = 0;
    const wchar_t* v = _wgetenv(wn);
    if (v) WideCharToMultiByte(CP_UTF8, 0, v, -1, out, (int)cap, NULL, NULL);
#else
    const char* v = getenv(name); if (v) snprintf(out, cap, "%s", v);
#endif
}
static uint8_t* gbp_load(const char* path, uint32_t* n) {
    *n = 0; FILE* f = gbp_fopen(path, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); const long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t* b = sz > 0 ? (uint8_t*)malloc((size_t)sz) : NULL;
    if (!b || fread(b, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(b); return NULL; }
    fclose(f); *n = (uint32_t)sz; return b;
}
/* a string value from gba.json (written by GameCube_Menu_tools.ps1: only \\ and \" are escaped) */
static int gbp_json_str(const char* js, const char* key, char* out, size_t cap) {
    char k[64]; snprintf(k, sizeof k, "\"%s\"", key);
    const char* p = strstr(js, k); if (!p) return 0;
    p += strlen(k); while (*p == ' ' || *p == ':' || *p == '\t') p++;
    if (*p != '"') return 0;
    size_t n = 0; for (p++; *p && *p != '"' && n + 1 < cap; p++) { if (*p == '\\' && p[1]) p++; out[n++] = *p; }
    out[n] = 0; return n > 0;
}
static void* gbp_sym(const char* name) {
#ifdef _WIN32
    return (void*)GetProcAddress((HMODULE)g_gba.mod, name);
#else
    return dlsym(g_gba.mod, name);
#endif
}
static void gbp_save_write(void) {
    if (!g_gba.g || !g_gba.save_due) return;
    uint32_t n = 0; int ch = 0; const uint8_t* d = g_gba.save(g_gba.g, &n, &ch);
    if (!n) return;
    char p[1100], t[1100]; snprintf(p, sizeof p, "%s/save.sav", g_gba.dir); snprintf(t, sizeof t, "%s/save.sav.tmp", g_gba.dir);
    FILE* f = gbp_fopen(t, "wb"); if (!f) { fprintf(stderr, "[gbp] T99z72: cannot write the Game Boy save (%s)\n", t); return; }
    const int ok = fwrite(d, 1, n, f) == n; fclose(f);
#ifdef _WIN32
    { wchar_t* wt = gbp_wide(t); wchar_t* wp = gbp_wide(p); if (ok && wt && wp) MoveFileExW(wt, wp, MOVEFILE_REPLACE_EXISTING); free(wt); free(wp); }
#else
    if (ok) rename(t, p);
#endif
    g_gba.save_due = 0;
    fprintf(stderr, "[gbp] T99z72: Game Boy save written (%u bytes): %s\n", n, p);
}
void gbalib_stop(void) {
    if (!g_gba.g) return;
    { uint32_t n; int ch = 0; g_gba.save(g_gba.g, &n, &ch); if (ch) g_gba.save_due = 1; }
    gbp_save_write();
    g_gba.close(g_gba.g); g_gba.g = NULL;
}
static void gbp_gba_exit(void) { gbalib_stop(); }
/* the Game Boy comes out of reset: open the cartridge's converted game (once per start) */
void gbalib_start(void) {
    gbalib_stop();
    g_gba.stopped = 0; g_gba.last[0] = g_gba.last[1] = 0;
    if (!gbp_conv_on()) return;
    char cart[1024], bios[1024]; gbp_env("GC2PC_GBA_CART", cart, sizeof cart); gbp_env("GC2PC_GBA_BIOS", bios, sizeof bios);
    if (!cart[0]) { if (!g_gba.tried) fprintf(stderr, "[gbp] T99z72: no cartridge in the Game Boy Player (choose one with Y on the Games page): test picture\n"); g_gba.tried = 1; return; }
    snprintf(g_gba.dir, sizeof g_gba.dir, "%s", cart);
    if (!g_gba.mod) {
        if (g_gba.tried) return;   /* the library failed once: not again */
        g_gba.tried = 1;
        char lp[1100]; snprintf(lp, sizeof lp, "%s/gba.dll", cart);
#ifdef _WIN32
        { wchar_t* w = gbp_wide(lp); g_gba.mod = w ? (void*)LoadLibraryW(w) : NULL; free(w); }
#else
        snprintf(lp, sizeof lp, "%s/gba.so", cart); g_gba.mod = dlopen(lp, RTLD_NOW | RTLD_LOCAL);
#endif
        if (!g_gba.mod) { fprintf(stderr, "[gbp] T99z72: this Game Boy game is not converted yet (%s): test picture.  Convert it with Launcher Settings > Game Boy games > Convert.\n", lp); return; }
        *(void**)&g_gba.version = gbp_sym("gc2pc_gba_version"); *(void**)&g_gba.title = gbp_sym("gc2pc_gba_title");
        *(void**)&g_gba.error = gbp_sym("gc2pc_gba_error"); *(void**)&g_gba.open = gbp_sym("gc2pc_gba_open");
        *(void**)&g_gba.keys = gbp_sym("gc2pc_gba_keys"); *(void**)&g_gba.run = gbp_sym("gc2pc_gba_run");
        *(void**)&g_gba.picture = gbp_sym("gc2pc_gba_picture"); *(void**)&g_gba.sound = gbp_sym("gc2pc_gba_sound");
        *(void**)&g_gba.save = gbp_sym("gc2pc_gba_save"); *(void**)&g_gba.close = gbp_sym("gc2pc_gba_close");
        if (!g_gba.version || g_gba.version() != 1 || !g_gba.open || !g_gba.run || !g_gba.picture || !g_gba.sound || !g_gba.save || !g_gba.close || !g_gba.keys) {
            fprintf(stderr, "[gbp] T99z72: %s is from another gc2pc version: convert the game again\n", lp); g_gba.mod = NULL; return; }
        atexit(gbp_gba_exit);
    }
    char jp[1100]; snprintf(jp, sizeof jp, "%s/gba.json", cart);
    uint32_t jn; uint8_t* jb = gbp_load(jp, &jn);
    char rom[1024] = "", sav[1024] = "";
    if (jb) { char* js = (char*)realloc(jb, jn + 1); if (js) { js[jn] = 0; gbp_json_str(js, "rom", rom, sizeof rom); gbp_json_str(js, "save", sav, sizeof sav); free(js); } else free(jb); }
    uint32_t bn = 0, rn = 0, sn = 0;
    uint8_t* b = bios[0] ? gbp_load(bios, &bn) : NULL;
    uint8_t* r = rom[0] ? gbp_load(rom, &rn) : NULL;
    char own[1100]; snprintf(own, sizeof own, "%s/save.sav", cart);   /* the Player's own save, once it has written one */
    uint8_t* sv = gbp_load(own, &sn);
    if (!sv && sav[0]) sv = gbp_load(sav, &sn);
    if (!b) fprintf(stderr, "[gbp] T99z72: no Game Boy Advance BIOS file (Launcher Settings > Game Boy games > Game Boy BIOS file)\n");
    if (!r) fprintf(stderr, "[gbp] T99z72: cannot read the cartridge image named in %s\n", jp);
    if (b && r) {
        g_gba.g = g_gba.open(b, bn, r, rn, sv, sn);
        if (!g_gba.g) fprintf(stderr, "[gbp] T99z72: the Game Boy game did not start: %s\n", g_gba.error ? g_gba.error() : "?");
        else fprintf(stderr, "[gbp] T99z72: Game Boy game %s started%s\n", g_gba.title ? g_gba.title() : "", sv ? " (with its save)" : "");
    }
    free(b); free(r); free(sv);
}
/* one 4-line strip of the Game Boy's last finished picture, in the disc's colour order (red in bits 10-14).
 * T99z85 gc2pc_gbalatch: the picture is taken once, at the frame's first strip, and every strip of that frame comes from it.
 * The 40 strips are sent over a whole frame while the Game Boy keeps running, so a new picture could finish half way: the top
 * of the screen came from one frame and the rest from the next (a wave at the top while the view scrolled: Pokemon Emerald).
 * GC2PC_NO_GBALATCH=1: each strip from the newest picture, as before. */
static uint16_t g_latch[240 * 160];
int gbalib_strip(unsigned y0, unsigned short out[960]) {
    if (!g_gba.g) return 0;
    static int latch_on = -1; if (latch_on < 0) latch_on = getenv("GC2PC_NO_GBALATCH") == NULL;
    uint32_t fr; const uint16_t* pic = g_gba.picture(g_gba.g, &fr);
    if (latch_on) { if (y0 == 0) memcpy(g_latch, pic, sizeof g_latch); pic = g_latch; }
    for (unsigned i = 0; i < 960; i++) {
        const uint16_t v = pic[(y0 + i / 240u) * 240u + i % 240u];
        out[i] = (unsigned short)(((v & 31u) << 10) | (v & 0x3e0u) | ((v >> 10) & 31u));
    }
    return 1;
}
/* the Game Boy runs one sound block's time (8 samples = 4096 of its cycles) and gives those samples, as levels 0..512 */
int gbalib_sound(unsigned keys, unsigned long long now_us, unsigned lv[8][2]) {
    if (!g_gba.g) return 0;
    g_gba.now = now_us;
    if (!g_gba.stopped) {
        g_gba.keys(g_gba.g, keys & 0x3ffu);
        if (g_gba.run(g_gba.g, 4096) < 0) { g_gba.stopped = 1; fprintf(stderr, "[gbp] T99z72: the Game Boy game reached code the conversion did not find: it stops here (please report the game)\n"); }
    }
    int16_t s[16]; const int n = g_gba.sound(g_gba.g, s, 8);
    for (int k = 0; k < 8; k++) {
        if (k < n) { g_gba.last[0] = s[2 * k]; g_gba.last[1] = s[2 * k + 1]; }
        for (int ch = 0; ch < 2; ch++) lv[k][ch] = (unsigned)(256 + g_gba.last[ch] / 128);   /* the hardware's 10-bit level / 2 */
    }
    { uint32_t sz; int ch = 0; g_gba.save(g_gba.g, &sz, &ch); if (ch) { if (!g_gba.save_due) g_gba.save_at = now_us; g_gba.save_due = 1; } }
    if (g_gba.save_due && now_us - g_gba.save_at > 2000000ull) gbp_save_write();   /* 2 s after the game last wrote */
    return 1;
}



