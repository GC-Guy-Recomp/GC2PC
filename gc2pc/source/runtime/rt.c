/* Core runtime: guest memory, image loading, indirect calls, FP helpers.
 * FP approximation tables and quantization rules follow Dolphin's interpreter (GPL-2.0-or-later). */
#include "rt.h"
#ifndef _WIN32
#include <sys/stat.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

u8* g_mem;
static u8* g_pristine;  /* copy of the linked REL region as loaded */
/* T99z17 gc2pc_programs: every per-program table and value is read through the current program (recomp/progsw.h, progsw_rt.h);
 * program 0, the disc's own, until a program switch. */
#include "progsw_rt.h"
extern const GcProgram g_program;
const GcProgram* g_cur_prog = &g_program;
u32 g_rt_rel_hi = 0x81800000u;   /* rt.h GUEST_RAM_END: set from the current program in rt_mem_init and at a switch */
typedef struct { u32 a; GuestFn f; } FT;
#define g_func_table PROGSW_TABLE(FT, func_table)
/* T99j: the guest address of a host function that stands in for a game function (0 if none): lets a host replacement read
 * the game's own original code at that address (hle/audio.c sdk_own_init_flag). */
u32 rt_guest_addr_of(GuestFn f) { for (u32 i = 0; i < g_func_table_n; i++) if (g_func_table[i].f == f) return g_func_table[i].a; return 0; }

int g_ws_patch = 0;
int g_fprf = 1;   /* T99z46 gc2pc_fprf (rt.h); rt_fp_init reads GC2PC_NO_FPRF */
void rt_fp_init(void) { const char* e = getenv("GC2PC_NO_FPRF"); if (e && *e == '1') g_fprf = 0; }
/* Initialised image segments, to find data constants (the aspect scan below). */
static struct { u32 a, n; } g_dseg[64]; static int g_ndseg;
typedef struct { u32 addr, orig; } ConstPatch;
static ConstPatch g_cp[512]; static int g_ncp;
static int seg_has_code(u32 a, u32 n) {   /* any translated function entry inside the segment */
    u32 lo = 0, hi = g_func_table_n;
    while (lo < hi) { u32 m = (lo + hi) >> 1; if (g_func_table[m].a < a) lo = m + 1; else hi = m; }
    return lo < g_func_table_n && g_func_table[lo].a < a + n;
}
/* Collect every aligned word in the data segments whose bits lie in [lo,hi] (the game's float constant for its camera aspect). */
int rt_const_scan(u32 lo, u32 hi) {
    int added = 0;
    for (int i = 0; i < g_ndseg; i++) {
        if (seg_has_code(g_dseg[i].a, g_dseg[i].n)) continue;
        for (u32 o = 0; o + 4 <= g_dseg[i].n; o += 4) {
            u32 w = LD32(g_dseg[i].a + o);
            if (w >= lo && w <= hi && g_ncp < 512) { g_cp[g_ncp].addr = g_dseg[i].a + o; g_cp[g_ncp].orig = w; g_ncp++; added++; }
        }
    }
    return added;
}
/* Write every collected constant as original * mul (1 puts the original bits back). */
void rt_const_scale(float mul) {
    for (int i = 0; i < g_ncp; i++) {
        if (mul == 1.0f) { ST32(g_cp[i].addr, g_cp[i].orig); continue; }
        float f; u32 b; memcpy(&f, &g_cp[i].orig, 4); f *= mul; memcpy(&b, &f, 4); ST32(g_cp[i].addr, b);
    }
}
void ttyd_poke_f32(u32 addr, float v) { u32 b; memcpy(&b, &v, 4); ST32(addr, b); }
u32 ttyd_peek_u32(u32 addr) { return LD32(addr); }
/* ------------------------------------------------------------------ image */
static char g_psw_img0[1024];   /* T99z17: the image the exe started with; the other programs' images sit next to it */
int rt_load_image(const char* path, u32* entry) {
    if (!g_psw_img0[0]) snprintf(g_psw_img0, sizeof g_psw_img0, "%s", path);
    FILE* f = fopen(path, "rb"); if (!f) { fprintf(stderr, "cannot open %s\n", path); return 0; }
    char magic[8]; u32 hdr[2];
    if (fread(magic, 1, 8, f) != 8 || memcmp(magic, "TTYDIMG1", 8) || fread(hdr, 4, 2, f) != 2) { fclose(f); return 0; }
    u32 n = BSWAP32(hdr[0]); *entry = BSWAP32(hdr[1]);
    u32* meta = (u32*)malloc(n * 12); if (fread(meta, 12, n, f) != n) { fclose(f); free(meta); return 0; }
    /* zero-fill (bss) segments first: the DOL bss range may overlap initialized sections */
    for (u32 i = 0; i < n; i++) if (!BSWAP32(meta[i * 3 + 2])) memset(MP(BSWAP32(meta[i * 3])), 0, BSWAP32(meta[i * 3 + 1]));
    for (u32 i = 0; i < n; i++) {
        u32 addr = BSWAP32(meta[i * 3]), size = BSWAP32(meta[i * 3 + 1]), has = BSWAP32(meta[i * 3 + 2]);
        if (has && fread(MP(addr), 1, size, f) != size) { fclose(f); free(meta); return 0; }
        if (has && g_ndseg < 64) { g_dseg[g_ndseg].a = addr; g_dseg[g_ndseg].n = size; g_ndseg++; }
    }
    free(meta); fclose(f);
    g_pristine = (u8*)malloc(g_rel_hi - g_rel_lo); memcpy(g_pristine, MP(g_rel_lo), g_rel_hi - g_rel_lo);
    return 1;
}

/* T64: does this CPU (and the OS) support the FMA instructions?  rt.h uses them for fma() when it does. */
int rt_has_fma = 0;
static void rt_detect_fma(void) {
#if (defined(__clang__) || defined(__GNUC__)) && (defined(__x86_64__) || defined(_M_X64))
    unsigned a, b, cx, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(cx), "=d"(d) : "a"(1), "c"(0));
    if ((cx & (1u << 12)) && (cx & (1u << 27)) && (cx & (1u << 28))) {   /* FMA, OSXSAVE, AVX */
        unsigned lo, hi; __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        rt_has_fma = (lo & 6) == 6;   /* the OS saves the SSE and AVX registers */
    }
    { const char* e = getenv("GC2PC_NO_FMA"); if (e && *e == '1') rt_has_fma = 0; }
#endif
}

void rt_pristine_restore(u32 addr, u32 size) { if (g_pristine && addr >= g_rel_lo && addr + size <= g_rel_hi) memcpy(MP(addr), g_pristine + (addr - g_rel_lo), size); }
void rt_zero(u32 addr, u32 size) { memset(MP(addr), 0, size); }
int rt_mem_init(void) {
    /* + 8 MB of slack: host readers that take a size along with a guest pointer (texture uploads and hashes of a texture
     * that starts near the end of RAM, DMA lengths) must not run off the allocation (Mario Superstar Baseball crashed so) */
    rt_detect_fma();
    g_rt_rel_hi = g_rel_hi;   /* T99z17: the current program's */
    g_mem = (u8*)calloc(1, GUEST_MASK + 1 + (8u << 20));
    return g_mem != NULL;
}

/* ------------------------------------------------------------- dispatch */
typedef struct { u32 a; const char* n; } FN;
#define g_fname_table PROGSW_TABLE(FN, fname_table)
/* "Name+0xoff" (identified function) or "f_xxxxxxxx+0xoff" (nearest translated entry) for a guest code address */
const char* rt_describe(u32 a, char* buf, size_t n) {
    u32 lo = 0, hi = g_fname_table_n, best = 0; const char* bn = 0;
    while (lo < hi) { u32 m = (lo + hi) >> 1; if (g_fname_table[m].a <= a) lo = m + 1; else hi = m; }
    if (lo) { best = g_fname_table[lo - 1].a; bn = g_fname_table[lo - 1].n; }
    u32 flo = 0, fhi = g_func_table_n, fbest = 0;
    while (flo < fhi) { u32 m = (flo + fhi) >> 1; if (g_func_table[m].a <= a) flo = m + 1; else fhi = m; }
    if (flo) fbest = g_func_table[flo - 1].a;
    if (bn && best >= fbest && a - best < 0x4000) snprintf(buf, n, "%08x %s+0x%x", a, bn, a - best);
    else if (fbest && a - fbest < 0x4000) snprintf(buf, n, "%08x f_%08x+0x%x", a, fbest, a - fbest);
    else snprintf(buf, n, "%08x", a);
    return buf;
}
/* guest call stack from the PowerPC back chain: [r1] = caller's frame, [frame+4] = return address saved there */
void rt_guest_backtrace(FILE* f, const Ctx* c, const char* indent) {
    char b[128];
    fprintf(f, "%slr  %s\n", indent, rt_describe(c->lr, b, sizeof b));
    fprintf(f, "%sctr %08x  r1 %08x  r3 %08x  r4 %08x  r5 %08x  r29 %08x r30 %08x r31 %08x\n", indent, c->ctr, c->r[1], c->r[3], c->r[4], c->r[5], c->r[29], c->r[30], c->r[31]);
    u32 sp = c->r[1];
    for (int i = 0; i < 20; i++) {
        if (sp < 0x80000000u || sp >= GUEST_RAM_END || (sp & 3)) break;
        u32 next = LD32(sp); if (next < 0x80000000u || next >= GUEST_RAM_END || next <= sp) break;
        u32 ra = LD32(next + 4);
        if (ra >= 0x80000000u && ra < GUEST_RAM_END) fprintf(f, "%s  #%d %s\n", indent, i, rt_describe(ra, b, sizeof b));
        sp = next;
    }
}

/* ---- T63: write watch.  Several games crash calling through an object whose memory something else overwrote (Tak and
 * Rampage: filled with 04040404, Burnout 2: texture-like data, Spyro: zeros).  When such a crash happens the object's
 * address is noted in gc2pc_watch.txt next to the .exe; on the next run that memory is watched (its 4 KB page is made
 * read-only, and every write to the watched bytes is recorded: which function wrote, the guest caller, the new contents).
 * When the game crashes again, the last writes are printed ("[watch]" lines), which shows what corrupted the object.
 * Disc reads into a watched page are let through and recorded too.  GC2PC_NO_WATCH=1: off; GC2PC_WATCH=<hex addr>
 * watches an address by hand.  Windows only. */
#ifdef _WIN32
#include <dbghelp.h>
#include "hle/hle.h"
Ctx* hle_cur_ctx(void);
typedef struct { DWORD64 rip; u32 lr, addr, v[4]; DWORD tid; const char* what; } WatchHit;
static struct { u32 a, n; } g_watch[4]; static int g_nwatch;
static uintptr_t g_wpage[8]; static int g_nwpage;
static WatchHit g_wring[64]; static volatile LONG g_wn;
static THREAD_LOCAL uintptr_t t_wpage; static THREAD_LOCAL u32 t_whit;
static volatile LONG g_wfaults; static int g_woff;
static int watch_on_page(uintptr_t pg) { for (int i = 0; i < g_nwpage; i++) if (g_wpage[i] == pg) return 1; return 0; }
static u32 watch_hit(u32 ga, u32 n) { for (int i = 0; i < g_nwatch; i++) if (ga < g_watch[i].a + g_watch[i].n && ga + n > g_watch[i].a) return g_watch[i].a; return 0; }
static void watch_record(u32 wa, DWORD64 rip, const char* what) {
    LONG k = InterlockedIncrement(&g_wn) - 1; WatchHit* h = &g_wring[k & 63];
    Ctx* c = hle_cur_ctx(); h->rip = rip; h->lr = c ? c->lr : 0; h->addr = wa; h->tid = GetCurrentThreadId(); h->what = what;
    for (int i = 0; i < 4; i++) h->v[i] = LD32(wa + 4 * i);
}
static void watch_protect(int ro) { for (int i = 0; i < g_nwpage; i++) { DWORD old; VirtualProtect((void*)g_wpage[i], 4096, ro ? PAGE_READONLY : PAGE_READWRITE, &old); } }
static LONG WINAPI watch_veh(EXCEPTION_POINTERS* ep) {
    EXCEPTION_RECORD* er = ep->ExceptionRecord;
    if (g_woff) return EXCEPTION_CONTINUE_SEARCH;
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2 && er->ExceptionInformation[0] == 1) {
        uintptr_t a = (uintptr_t)er->ExceptionInformation[1], pg = a & ~(uintptr_t)0xfff;
        if (!watch_on_page(pg)) return EXCEPTION_CONTINUE_SEARCH;
        DWORD old; VirtualProtect((void*)pg, 4096, PAGE_READWRITE, &old);
        u32 ga = 0x80000000u + (u32)(a - (uintptr_t)g_mem);
        t_wpage = pg; t_whit = watch_hit(ga, 8);
        if (InterlockedIncrement(&g_wfaults) > 2000000) { g_woff = 1; watch_protect(0); fprintf(stderr, "[watch] too many writes to the watched pages: watching stopped\n"); return EXCEPTION_CONTINUE_EXECUTION; }
        ep->ContextRecord->EFlags |= 0x100;   /* step over the write, then protect the page again */
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (er->ExceptionCode == EXCEPTION_SINGLE_STEP && t_wpage) {
        if (t_whit) watch_record(t_whit, (DWORD64)ep->ContextRecord->Rip, NULL);
        DWORD old; VirtualProtect((void*)t_wpage, 4096, PAGE_READONLY, &old); t_wpage = 0; t_whit = 0;
        ep->ContextRecord->EFlags &= ~0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
/* a host bulk write into guest memory (disc read): the pages are opened for it and the write recorded */
void rt_watch_bulk(void* dst, u32 len, int before) {
    if (!g_nwpage || g_woff || !len) return;
    uintptr_t lo = (uintptr_t)dst & ~(uintptr_t)0xfff, hi = ((uintptr_t)dst + len + 0xfff) & ~(uintptr_t)0xfff;
    int any = 0; for (int i = 0; i < g_nwpage; i++) if (g_wpage[i] >= lo && g_wpage[i] < hi) any = 1;
    if (!any) return;
    if (before) { watch_protect(0); return; }
    u32 ga = 0x80000000u + (u32)((uintptr_t)dst - (uintptr_t)g_mem), wa = watch_hit(ga, len);
    if (wa) watch_record(wa, 0, "disc read");
    watch_protect(1);
}
void rt_watch_note(u32 a, u32 n) {   /* a crash through the object at a: watch it next run */
    FILE* f = fopen("gc2pc_watch.txt", "r"); char line[64]; u32 x;
    if (f) { while (fgets(line, sizeof line, f)) if (sscanf(line, "%x", &x) == 1 && x == a) { fclose(f); return; } fclose(f); }
    if ((f = fopen("gc2pc_watch.txt", "a"))) { fprintf(f, "%08x %u\n", a, n); fclose(f); fprintf(stderr, "[watch] %08x noted: the next run records what writes there (gc2pc_watch.txt)\n", a); }
}
void rt_watch_init(void) {
    { void rt_fp_init(void); rt_fp_init(); }
    const char* e = getenv("GC2PC_NO_WATCH"); if (e && *e == '1') return;
    u32 a, n; char line[64];
    if ((e = getenv("GC2PC_WATCH")) && sscanf(e, "%x", &a) == 1 && g_nwatch < 4) { g_watch[g_nwatch].a = a; g_watch[g_nwatch].n = 16; g_nwatch++; }
    FILE* f = fopen("gc2pc_watch.txt", "r");
    if (f) { while (g_nwatch < 4 && fgets(line, sizeof line, f)) { n = 16; if (sscanf(line, "%x %u", &a, &n) >= 1 && a >= 0x80003000u && a < GUEST_RAM_END - 16) { g_watch[g_nwatch].a = a; g_watch[g_nwatch].n = n ? n : 16; g_nwatch++; } } fclose(f); }
    for (int i = 0; i < g_nwatch; i++) {
        uintptr_t pg = (uintptr_t)MP(g_watch[i].a) & ~(uintptr_t)0xfff;
        if (!watch_on_page(pg) && g_nwpage < 8) g_wpage[g_nwpage++] = pg;
        fprintf(stderr, "[watch] watching %08x..%08x (noted after an earlier crash; gc2pc_watch.txt)\n", g_watch[i].a, g_watch[i].a + g_watch[i].n);
    }
    if (!g_nwpage) return;
    AddVectoredExceptionHandler(1, watch_veh);
    watch_protect(1);
}
void rt_watch_dump(FILE* out) {
    LONG n = g_wn; if (!g_nwatch || !n) { if (g_nwatch) fprintf(out, "[watch] no writes to the watched memory were seen\n"); return; }
    HANDLE proc = GetCurrentProcess(); static int sym; if (!sym) { sym = 1; SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS); SymInitialize(proc, NULL, TRUE); }
    fprintf(out, "[watch] the last %ld write(s) to the watched memory, oldest first:\n", n < 64 ? n : 64L);
    for (LONG k = n > 64 ? n - 64 : 0; k < n; k++) {
        WatchHit* h = &g_wring[k & 63]; char nm[300] = "?";
        if (h->what) snprintf(nm, sizeof nm, "%s", h->what);
        else { char buf[sizeof(SYMBOL_INFO) + 256]; SYMBOL_INFO* si = (SYMBOL_INFO*)buf; memset(buf, 0, sizeof buf); si->SizeOfStruct = sizeof(SYMBOL_INFO); si->MaxNameLen = 255; DWORD64 d = 0;
               if (SymFromAddr(proc, h->rip, &d, si)) snprintf(nm, sizeof nm, "%s+0x%llx", si->Name, (unsigned long long)d); else snprintf(nm, sizeof nm, "host %llx", (unsigned long long)h->rip); }
        fprintf(out, "[watch]   %08x <- %08x %08x %08x %08x  by %s  (guest lr %08x, thread %lu)\n", h->addr, h->v[0], h->v[1], h->v[2], h->v[3], nm, h->lr, (unsigned long)h->tid);
    }
    fflush(out);
}
#else
void rt_watch_bulk(void* dst, u32 len, int before) { (void)dst; (void)len; (void)before; }
void rt_watch_note(u32 a, u32 n) { (void)a; (void)n; }
void rt_watch_init(void) {}
void rt_watch_dump(FILE* out) { (void)out; }
#endif
static Ctx* g_die_ctx;
/* T99t: what the game was doing, for runs that end badly or stop drawing (a log for the next session to read): the last 64 host
 * calls with the guest code that made them (the ring is filled by the macros in each game's live_hle.h, gen.py) and every guest
 * thread's call stack.  Printed when the game is closed (F1 / window), when it crashes, and when it draws next to nothing for a
 * while (platform_aurora.cpp).  GC2PC_NO_REPORT=1: not printed. */
unsigned long long g_live_ring[256]; unsigned g_live_ri;
void hle_dump_guest_threads(FILE* f);
void rt_report(FILE* f, const char* why) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_REPORT") != NULL; if (off) return;
    char b[128];
    fprintf(f, "[report] T99t: %s\n[report] the last host calls the game made (oldest first; xN = the same call N times in a row):\n", why);
    unsigned ri = g_live_ri, n = ri < 256 ? ri : 256;
    static unsigned long long ev[256]; static unsigned rp[256]; unsigned m = 0;   /* runs of the same call */
    for (unsigned k = 0; k < n; k++) { unsigned long long e = g_live_ring[(ri - n + k) & 255u]; if (m && ev[m - 1] == e) rp[m - 1]++; else { ev[m] = e; rp[m] = 1; m++; } }
    for (unsigned k = 0; k < m; ) {
        unsigned per = 0, reps = 1;   /* T99u: a repeating group of 2-4 calls (lock/unlock pairs) is printed once with its count */
        for (unsigned p = 2; p <= 4 && !per; p++) {
            unsigned r = 1;
            while (k + (r + 1) * p <= m) { int same = 1; for (unsigned q = 0; q < p; q++) if (ev[k + q] != ev[k + r * p + q] || rp[k + q] != rp[k + r * p + q]) { same = 0; break; } if (!same) break; r++; }
            if (r >= 3) { per = p; reps = r; }
        }
        unsigned cnt = per ? per : 1;
        for (unsigned q = 0; q < cnt; q++) {
            unsigned long long e = ev[k + q]; unsigned id = (unsigned)(e & 0xffffffffu), lr = (unsigned)(e >> 32);
            fprintf(f, "[report]   %s%-28s from %s", per ? (q == 0 ? "( " : "  ") : "", id < g_live_n ? g_live_names[id] : "?", rt_describe(lr, b, sizeof b));
            if (rp[k + q] > 1) fprintf(f, "  x%u", rp[k + q]);
            if (per && q == cnt - 1) fprintf(f, " )  this group x%u", reps);
            fprintf(f, "\n");
        }
        k += per ? per * reps : 1;
    }
    fprintf(f, "[report] guest threads:\n"); hle_dump_guest_threads(f);
    fprintf(f, "[report] end\n"); fflush(f);
}
static void rt_die(const char* fmt, u32 a) {
    fprintf(stderr, fmt, a);
    rt_report(stderr, "the game stopped (see the line above)");
    rt_watch_dump(stderr);
    if (g_die_ctx) { fprintf(stderr, "  guest call stack:\n"); rt_guest_backtrace(stderr, g_die_ctx, "    "); }
    fflush(stderr); abort();
}

/* ---- run-time code capture ("record and translate"): a game that loads code from the disc at run time (compressed
 * overlays, plug-ins) has code no static translation saw. When the run calls into such code, save it beside the disc
 * (<game>/gc2pc_overlays/ovl_<addr>_<size>_<crc>.bin + entries.txt) so the next conversion translates it. */
int hle_dvd_recent_range(u32 a, u32* lo, u32* hi);
int hle_disc_game_dir(char* out, int n);
static unsigned rt_crc32(const u8* p, u32 n) {
    unsigned c = 0xffffffffu;
    for (u32 i = 0; i < n; i++) { c ^= p[i]; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1))); }
    return ~c;
}
static int rt_looks_like_code(u32 a) {
    int nz = 0, ok = 0;
    for (int i = 0; i < 8; i++) { u32 w = LD32(a + 4 * i); if (w) nz++; u32 op = w >> 26; if (op >= 4 && op != 5 && op != 6 && op != 1 && op != 2) ok++; }
    return nz >= 6 && ok >= 6 && !(a & 3);
}
static int strcasecmp_rt(const char* a, const char* b) { for (;; a++, b++) { int x = tolower((unsigned char)*a), y = tolower((unsigned char)*b); if (x != y || !x) return x - y; } }
/* save guest memory lo..hi as <game>/gc2pc_overlays/ovl_<lo>_<size>_<crc>.bin (and the call target in entries.txt when there is one).
 * 0 = not saved, 1 = the same bytes were saved before, 2 = a new file */
static int rt_save_code(u32 lo, u32 hi, u32 entry) {
    char dir[600], path[700], dd[640];
    if (hi <= lo || !hle_disc_game_dir(dir, sizeof dir)) return 0;
    snprintf(dd, sizeof dd, "%s/gc2pc_overlays", dir);
#ifdef _WIN32
    CreateDirectoryA(dd, NULL);
#else
    mkdir(dd, 0777);
#endif
    u32 n = hi - lo; int r = 1;
    u8* tmp = (u8*)malloc(n); if (!tmp) return 0;
    for (u32 i = 0; i < n; i += 4) { u32 w = LD32(lo + i); tmp[i] = w >> 24; tmp[i + 1] = w >> 16; tmp[i + 2] = w >> 8; tmp[i + 3] = w; }
    snprintf(path, sizeof path, "%s/ovl_%08x_%x_%08x.bin", dd, lo, n, rt_crc32(tmp, n));
    FILE* f = fopen(path, "rb");
    if (f) fclose(f);
    else if ((f = fopen(path, "wb"))) { fwrite(tmp, 1, n, f); fclose(f); r = 2; }
    free(tmp);
    if (entry) { snprintf(path, sizeof path, "%s/entries.txt", dd); if ((f = fopen(path, "ab"))) { fprintf(f, "%08x\n", entry); fclose(f); } }
    return r;
}
/* T99q: a code module (REL) the game links that the converter did not find on the disc (packed in an archive or a compression
 * format of the game's own: F-Zero GX, Yu-Gi-Oh! The Falsebound Kingdom) is saved as the game loaded it, before OSLink changes it:
 * <game>/gc2pc_overlays/rel_<id>_<crc>.rel.  The next conversion translates it like a .rel file on the disc (tools/translate.py).
 * The file runs from the header to the end of whichever is last: a section, the import table, or a relocation list (each ends with
 * R_DOLPHIN_END, type 203).  1 = saved before, 2 = new file, 0 = not saved. */
int rt_save_rel(u32 info) {
    if (info < 0x80000000u || info + 0x40 > GUEST_RAM_END) return 0;
    const u32 ver = LD32(info + 0x1c), n = LD32(info + 0x0c); u32 tbl = LD32(info + 0x10);
    if (ver < 1 || ver > 3 || n == 0 || n > 64) return 0;
    if (tbl >= 0x80000000u) tbl -= info;
    u32 end = ver >= 3 ? 0x4c : ver == 2 ? 0x48 : 0x40;
    const u32 lim = 0x01000000u;   /* no REL is bigger than 16 MB */
#define REL_OK(o, l) ((o) < lim && (l) < lim && info + (o) + (l) <= GUEST_RAM_END)
    if (!REL_OK(tbl, 8 * n)) return 0;
    if (tbl + 8 * n > end) end = tbl + 8 * n;
    for (u32 s = 0; s < n; s++) {
        u32 o = LD32(info + tbl + 8 * s) & ~1u, l = LD32(info + tbl + 8 * s + 4);
        if (o >= 0x80000000u) o -= info;
        if (o && l && REL_OK(o, l) && o + l > end) end = o + l;
    }
    u32 imp = LD32(info + 0x28), isz = LD32(info + 0x2c);
    if (imp >= 0x80000000u) imp -= info;
    if (isz && REL_OK(imp, isz)) {
        if (imp + isz > end) end = imp + isz;
        for (u32 k = 0; k + 8 <= isz; k += 8) {
            u32 o = LD32(info + imp + k + 4); if (o >= 0x80000000u) o -= info;
            for (u32 e = 0; REL_OK(o + e, 8) && e < 0x400000u; e += 8) {
                if (o + e + 8 > end) end = o + e + 8;
                if (((LD32(info + o + e) >> 8) & 0xffu) == 203) break;   /* entry {u16 offset, u8 type, u8 section, u32 addend}: type 203 = R_DOLPHIN_END */
            }
        }
    }
#undef REL_OK
    end = (end + 3) & ~3u;
    char dir[600], path[700], dd[640];
    if (!hle_disc_game_dir(dir, sizeof dir)) return 0;
    snprintf(dd, sizeof dd, "%s/gc2pc_overlays", dir);
#ifdef _WIN32
    CreateDirectoryA(dd, NULL);
#else
    mkdir(dd, 0777);
#endif
    u8* tmp = (u8*)malloc(end); if (!tmp) return 0;
    for (u32 i = 0; i < end; i += 4) { u32 w = LD32(info + i); tmp[i] = w >> 24; tmp[i + 1] = w >> 16; tmp[i + 2] = w >> 8; tmp[i + 3] = w; }
    snprintf(path, sizeof path, "%s/rel_%u_%08x.rel", dd, LD32(info), rt_crc32(tmp, end));
    int r = 1; FILE* f = fopen(path, "rb");
    if (f) fclose(f); else if ((f = fopen(path, "wb"))) { fwrite(tmp, 1, end, f); fclose(f); r = 2; }
    free(tmp);
    fprintf(stderr, "[overlay] T99q: code module id %u (%u bytes at %08x) is not in this build: %s to <game>/gc2pc_overlays. Convert the game again to translate it in.\n",
            LD32(info), end, info, r == 2 ? "saved" : "already saved");
    return r;
}
static void rt_capture_overlay(u32 addr) {
    static int done;
    if (done > 16 || !rt_looks_like_code(addr)) return;
    u32 lo, hi;
    if (!hle_dvd_recent_range(addr, &lo, &hi)) {   /* (T65c: the disc range now includes the reads right next to it, vi_dvd_pad.c) */
        /* decompressed in RAM: the extent around the target that is not a long run of zeros */
        const u32 gap = 0x1000, cap = 0x800000;
        lo = addr; hi = addr;
        u32 z = 0;
        for (u32 a = addr; a > 0x80003000u && addr - a < cap; a -= 4) { if (LD32(a)) { z = 0; lo = a; } else if ((z += 4) >= gap) break; }
        z = 0;
        for (u32 a = addr; a + 4 < GUEST_RAM_END && a - addr < cap; a += 4) { if (LD32(a)) { z = 0; hi = a + 4; } else if ((z += 4) >= gap) break; }
    }
    lo &= ~3u;
    if (hi <= lo || ((hi - lo) & 3)) { hi = lo + ((hi - lo) & ~3u); if (hi <= lo) return; }
    if (rt_save_code(lo, hi, addr)) done++;
    fprintf(stderr, "[overlay] code that is not part of the translated program was called at %08x; saved %u bytes (%08x..%08x) to <game>/gc2pc_overlays.\n"
            "[overlay] Run this game once more if the crash repeats, then convert the game again so the saved code is translated in.\n", addr, hi - lo, lo, hi);
}
/* T65c: code modules the game reads from disc are saved when they are read, not one crash (and one Convert) at a time.
 * Mario Golf: Toadstool Tour reads a 60 KB code module for each part of the game (806a00a0, 807d9e40, ...); each one stopped
 * the game once before it was translated.  A disc read whose bytes are dense with function prologues and returns is noted, and
 * about a second later (after the game has fixed it up), if it is still the same kind of bytes, it is saved like a crash
 * capture (link.py finds its functions by their prologues).  Module files the converter translates itself (.rel/.rso/.dol,
 * anything with a REL header) and reads inside the program are left out.  GC2PC_NO_CODEREAD=1 turns this off. */
static int rt_code_dense(u32 lo, u32 n) {
    if (n < 0x800 || lo < 0x80000000u || lo + n > GUEST_RAM_END) return 0;
    u32 mf = 0, bl = 0, fr = 0;
    for (u32 a = lo & ~3u; a + 4 <= lo + n; a += 4) {
        u32 w = LD32(a);
        if (w == 0x7c0802a6u) mf++; else if (w == 0x4e800020u) bl++; else if ((w >> 16) == 0x9421u && (w & 0x8000u)) fr++;
    }
    /* a real module has a function every few hundred bytes; data with these exact words that often does not exist */
    return mf >= 8 && bl >= 8 && fr >= 8 && (u64)mf * 4096u >= 3ull * n && (u64)bl * 4096u >= 3ull * n;
}
#define RT_CODEREAD_N 32
static struct { u32 a, n, n0, due; } g_coderead[RT_CODEREAD_N]; static int g_coderead_saved;
static int rt_coderead_on(void) { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_CODEREAD") == NULL; return on; }
void rt_code_read_note(u32 a, u32 n, const char* path, u32 now) {
    if (!rt_coderead_on() || g_coderead_saved >= 48 || n > 0x400000u || a < g_dol_bss_end) return;
    if (path) { const char* x = strrchr(path, '.');
        if (x && (!strcasecmp_rt(x, ".rel") || !strcasecmp_rt(x, ".rso") || !strcasecmp_rt(x, ".dol") || !strcasecmp_rt(x, ".elf"))) return; }
    for (int i = 0; i < RT_CODEREAD_N; i++)   /* a module read in pieces: the piece right after a noted one joins it */
        if (g_coderead[i].n && a >= g_coderead[i].a + g_coderead[i].n && a <= g_coderead[i].a + g_coderead[i].n + 32 && g_coderead[i].n + n <= 0x400000u
            && (n <= 0x40000u || rt_code_dense(a, n))) {
            g_coderead[i].n = a + n - g_coderead[i].a; g_coderead[i].due = now + 60; return; }
    if (n >= 0x50 && LD32(a + 4) == 0 && LD32(a + 8) == 0 && LD32(a + 12) - 1u < 64u && LD32(a + 16) - 0x40u <= 0xcu) return;   /* a REL module (OSLink, rel.py) */
    if (!rt_code_dense(a, n)) return;
    int k = -1;
    for (int i = 0; i < RT_CODEREAD_N; i++) if (!g_coderead[i].n) { k = i; break; }
    if (k < 0) return;
    g_coderead[k].a = a; g_coderead[k].n = n; g_coderead[k].n0 = n; g_coderead[k].due = now + 60;
}
/* ---- T99n: what prepares code the game loads itself.  Some games load a file that holds code into their heap and then fix
 * it up with their own routine (Ed, Edd n Eddy's A2M packages: names resolved, every address patched for where the file
 * landed).  To translate such code ahead of time without guessing, the converter runs the game's own routine on the disc file
 * itself (tools/ppcsandbox.py, tools/loaderreplay.py, convert time only), at two addresses, and compares.  What it needs from a
 * run is which of the game's functions were handed the loaded file and with which arguments.  So while a disc read that holds
 * code is in memory ("watched"), every translated function checks at entry whether one of its arguments points into it
 * (RT_LDP in recomp/rt.h; one compare when nothing is watched) and if so the call is recorded.  When the game has flushed the
 * caches over the buffer (it has finished patching code) and two seconds pass with no more calls, the record and the buffer
 * are saved as <game>/gc2pc_overlays/ld_<addr>_<size>_<crc>.txt/.bin; the next conversion uses them.
 * GC2PC_NO_LDTRACE=1 turns the recording off. */
int g_ldw_n; static u32 g_ld_now;
#define LDW_N 8
#define LD_CALLS_MAX 20000
#define LD_PIECES 8
typedef struct { u32 fa, r1, lr, a[8], ch[24]; } LdCall;   /* ch: 12 ancestor frames and the return address saved in each */
typedef struct { u32 a, n, born, last, flushed, ncall, cap, r2, r13; int npc; struct { u32 dst, n, off; char path[200]; } pc[LD_PIECES]; LdCall* calls; } LdWatch;
static LdWatch g_ldw[LDW_N];
static struct { u32 a, n, off, t; char path[200]; } g_ldr[8]; static int g_ldr_i;   /* the last disc reads, to join a header read to the body */
static int g_ld_saved;
static int rt_ldtrace_on(void) { static int on = -1; if (on < 0) on = getenv("GC2PC_NO_LDTRACE") == NULL; return on; }
static void rt_ld_count(void) { int n = 0; for (int i = 0; i < LDW_N; i++) if (g_ldw[i].n) n++; g_ldw_n = n; }
static int rt_ld_codey(u32 a, u32 n) {   /* holds compiled functions: at least 16 "mflr r0" each followed by a stack frame or a save */
    if (n < 0x400 || a < 0x80000000u || a + n > GUEST_RAM_END) return 0;
    u32 k = 0;
    for (u32 p = a & ~3u; p + 8 <= a + n; p += 4) if (LD32(p) == 0x7c0802a6u) { u32 x = LD32(p + 4) >> 16; u32 y = LD32(p - 4) >> 16; if (x == 0x9001u || x == 0x9421u || y == 0x9421u) if (++k >= 16) return 1; }
    return 0;
}
static void rt_ld_rel(const char* p, char* out, int n) {   /* the host path made relative to the extracted game folder */
    char dir[600]; out[0] = 0;
    if (hle_disc_game_dir(dir, sizeof dir)) {
        size_t L = strlen(dir), i;
        for (i = 0; i < L && p[i]; i++) { int x = tolower((unsigned char)p[i]), y = tolower((unsigned char)dir[i]); if (x == '\\') x = '/'; if (y == '\\') y = '/'; if (x != y) break; }
        if (i == L) { p += L; while (*p == '/' || *p == '\\') p++; }
    }
    int j = 0; for (; *p && j < n - 1; p++) out[j++] = *p == '\\' ? '/' : *p; out[j] = 0;
}
static void rt_ld_write(LdWatch* w) {
    char dir[600], dd[640], path[760];
    if (!w->flushed || !w->ncall || g_ld_saved >= 24 || !hle_disc_game_dir(dir, sizeof dir)) return;
    snprintf(dd, sizeof dd, "%s/gc2pc_overlays", dir);
#ifdef _WIN32
    CreateDirectoryA(dd, NULL);
#else
    mkdir(dd, 0777);
#endif
    u8* tmp = (u8*)malloc(w->n); if (!tmp) return;
    for (u32 i = 0; i < w->n; i += 4) { u32 v = LD32(w->a + i); tmp[i] = v >> 24; tmp[i + 1] = v >> 16; tmp[i + 2] = v >> 8; tmp[i + 3] = v; }
    unsigned crc = rt_crc32(tmp, w->n);
    snprintf(path, sizeof path, "%s/ld_%08x_%x_%08x.bin", dd, w->a, w->n, crc);
    FILE* f = fopen(path, "rb");
    if (f) { fclose(f); free(tmp); return; }   /* the same load was recorded on an earlier run */
    if ((f = fopen(path, "wb"))) { fwrite(tmp, 1, w->n, f); fclose(f); }
    free(tmp);
    snprintf(path, sizeof path, "%s/ld_%08x_%x_%08x.txt", dd, w->a, w->n, crc);
    if (!(f = fopen(path, "wb"))) return;
    fprintf(f, "gc2pc loader record 1\nbuffer %08x %x\nsda %08x %08x\n", w->a, w->n, w->r2, w->r13);
    for (int i = 0; i < w->npc; i++) fprintf(f, "source %08x %x %x %s\n", w->pc[i].dst, w->pc[i].n, w->pc[i].off, w->pc[i].path);
    for (u32 i = 0; i < w->ncall; i++) {
        LdCall* k = &w->calls[i];
        fprintf(f, "call %08x %08x %08x", k->fa, k->r1, k->lr);
        for (int j = 0; j < 8; j++) fprintf(f, " %08x", k->a[j]);
        fprintf(f, " |");
        for (int j = 0; j < 24; j++) fprintf(f, " %08x", k->ch[j]);
        fprintf(f, "\n");
    }
    fclose(f); g_ld_saved++;
    char b[128];
    fprintf(stderr, "[loader] T99n: %s read to %08x (%u bytes) was prepared by the game's own code (%u calls, first %s); saved for the converter: convert the game again.\n",
            w->npc ? w->pc[0].path : "?", w->a, w->n, w->ncall, rt_describe(w->calls[0].fa, b, sizeof b));
}
static void rt_ld_drop(LdWatch* w, int write) { if (write) rt_ld_write(w); free(w->calls); memset(w, 0, sizeof *w); rt_ld_count(); }
/* a disc read is about to overwrite dst..dst+n: a watched buffer there is finished (or was dropped by the game) */
void rt_ld_before_read(u32 dst, u32 n) {
    if (!g_ldw_n) return;
    for (int i = 0; i < LDW_N; i++) if (g_ldw[i].n && dst < g_ldw[i].a + g_ldw[i].n && g_ldw[i].a < dst + n) rt_ld_drop(&g_ldw[i], 1);
}
void rt_ld_read_note(u32 a, u32 n, const char* hostpath, u32 off, u32 now) {
    if (!rt_ldtrace_on() || a < g_dol_bss_end || n > 0x1000000u || !hostpath) return;
    const char* x = strrchr(hostpath, '.');
    if (x && (!strcasecmp_rt(x, ".rel") || !strcasecmp_rt(x, ".rso") || !strcasecmp_rt(x, ".dol") || !strcasecmp_rt(x, ".elf"))) return;   /* translated from their format */
    int r = g_ldr_i++ & 7; g_ldr[r].a = a; g_ldr[r].n = n; g_ldr[r].off = off; g_ldr[r].t = now; rt_ld_rel(hostpath, g_ldr[r].path, sizeof g_ldr[r].path);
    for (int i = 0; i < LDW_N; i++)   /* the rest of a watched file, read right after it */
        if (g_ldw[i].n && a == g_ldw[i].a + g_ldw[i].n && g_ldw[i].npc < LD_PIECES && g_ldw[i].n + n <= 0x1000000u && !g_ldw[i].ncall
            && off == g_ldw[i].pc[g_ldw[i].npc - 1].off + g_ldw[i].pc[g_ldw[i].npc - 1].n && !strcmp(g_ldw[i].pc[g_ldw[i].npc - 1].path, g_ldr[r].path)) {
            LdWatch* w = &g_ldw[i]; w->pc[w->npc].dst = a; w->pc[w->npc].n = n; w->pc[w->npc].off = off; strcpy(w->pc[w->npc].path, g_ldr[r].path); w->npc++;
            w->n += n; w->born = now; return; }
    if (!rt_ld_codey(a, n)) return;
    int k = -1; u32 oldest = 0;
    for (int i = 0; i < LDW_N; i++) { if (!g_ldw[i].n) { k = i; break; } if (k < 0 || now - g_ldw[i].born > oldest) { oldest = now - g_ldw[i].born; k = i; } }
    if (g_ldw[k].n) rt_ld_drop(&g_ldw[k], 1);
    LdWatch* w = &g_ldw[k]; w->a = a; w->n = n; w->born = w->last = now;
    for (int j = 1; j < 8; j++) {   /* a header read just before, ending where this one starts (same file, previous bytes) */
        int q = (g_ldr_i - 1 - j) & 7;
        if (g_ldr[q].n && g_ldr[q].a + g_ldr[q].n == a && g_ldr[q].off + g_ldr[q].n == off && !strcmp(g_ldr[q].path, g_ldr[r].path) && now - g_ldr[q].t < 600) {
            w->pc[w->npc].dst = g_ldr[q].a; w->pc[w->npc].n = g_ldr[q].n; w->pc[w->npc].off = g_ldr[q].off; strcpy(w->pc[w->npc].path, g_ldr[q].path); w->npc++;
            w->a = g_ldr[q].a; w->n += g_ldr[q].n; break; }
    }
    w->pc[w->npc].dst = a; w->pc[w->npc].n = n; w->pc[w->npc].off = off; strcpy(w->pc[w->npc].path, g_ldr[r].path); w->npc++;
    rt_ld_count();
}
void rt_ldp(Ctx* c, u32 fa) {
    for (int i = 0; i < LDW_N; i++) {
        LdWatch* w = &g_ldw[i]; if (!w->n) continue;
        int hit = 0; for (int j = 3; j <= 10; j++) if (c->r[j] - w->a < w->n) { hit = 1; break; }
        if (!hit) continue;
        if (w->ncall >= LD_CALLS_MAX) continue;
        if (w->ncall == w->cap) { u32 nc = w->cap ? w->cap * 2 : 256; LdCall* p = (LdCall*)realloc(w->calls, nc * sizeof(LdCall)); if (!p) continue; w->calls = p; w->cap = nc; }
        if (!w->ncall) { w->r2 = c->r[2]; w->r13 = c->r[13]; }
        LdCall* k = &w->calls[w->ncall++]; memset(k, 0, sizeof *k);
        k->fa = fa; k->r1 = c->r[1]; k->lr = c->lr; for (int j = 0; j < 8; j++) k->a[j] = c->r[3 + j];
        u32 sp = c->r[1];
        for (int j = 0; j < 12; j++) {
            if (sp < 0x80000000u || sp + 8 > GUEST_RAM_END || (sp & 3)) break;
            u32 nx = LD32(sp); if (nx < 0x80000000u || nx + 8 > GUEST_RAM_END || nx <= sp) break;
            k->ch[2 * j] = nx; k->ch[2 * j + 1] = LD32(nx + 4); sp = nx;
        }
        w->last = g_ld_now;
    }
}
/* the game flushed or invalidated the caches over a range: code in a watched buffer is being made ready to run */
void rt_ld_flush(u32 a, u32 n) {
    if (!g_ldw_n) return;
    for (int i = 0; i < LDW_N; i++) if (g_ldw[i].n && a < g_ldw[i].a + g_ldw[i].n && g_ldw[i].a < a + n && g_ldw[i].ncall) { g_ldw[i].flushed = 1; g_ldw[i].last = g_ld_now; }
}
static void rt_ld_tick(u32 now) {
    g_ld_now = now;
    if (!g_ldw_n) return;
    for (int i = 0; i < LDW_N; i++) {
        LdWatch* w = &g_ldw[i]; if (!w->n) continue;
        if (w->flushed && now - w->last >= 120) rt_ld_drop(w, 1);
        else if (!w->flushed && now - w->born >= 1800) rt_ld_drop(w, 0);   /* half a minute and nothing patched code in it: not a loaded module */
    }
}
void rt_code_read_tick(u32 now) {
    rt_ld_tick(now);   /* T99n */
    if (!rt_coderead_on()) return;
    for (int i = 0; i < RT_CODEREAD_N; i++) {
        if (!g_coderead[i].n || (int)(now - g_coderead[i].due) < 0) continue;
        u32 a = g_coderead[i].a & ~3u, n = (g_coderead[i].a + g_coderead[i].n - a) & ~3u, n0 = g_coderead[i].n0; g_coderead[i].n = 0;
        if (!rt_code_dense(a, n0) || g_coderead_saved >= 48) continue;   /* freed and reused meanwhile: the crash capture is still there */
        if (rt_save_code(a, a + n, 0) == 2) {
            g_coderead_saved++;
            fprintf(stderr, "[overlay] code module read from disc to %08x (%u bytes) saved to <game>/gc2pc_overlays: convert the game again to translate it in.\n", a, n);
        }
    }
}
/* ---- the same translated code image loaded at another base: a game that loads its code (Madden NFL 08's game.qkl) puts the
 * image wherever its heap has room, so the address differs between runs, while the converter translated one copy.  The code is
 * position independent (calls are relative; only data pointers inside the image carry the base), so a call into a copy runs
 * the translated function at the same offset in the translated one.  A copy is recognised by the CRC of the first words of the
 * image's functions (gen.py writes them: g_ovl_sig / g_ovl_desc). */
typedef struct { u32 off, crc, mask; } OVS;   /* T99z43: mask = words that move with the image (taken as 0) */
typedef struct { u32 base, size, first, n; } OVD;
#define g_ovl_sig PROGSW_TABLE(OVS, ovl_sig)   /* T99z17: through the current program */
#define g_ovl_desc PROGSW_TABLE(OVD, ovl_desc)
static struct { u32 base, size; int d; } g_ovl_win[8]; static int g_ovl_nwin;
/* T99z43 gc2pc_ovlreloc: where image k (g_ovl_desc order) runs now when that is not the address it was saved at (0 = there).
 * Translated code reads the 16-bit halves of addresses inside the image from this copy (gen.py ovl_reloc_sites, RT_OVLB). */
#define OVL_RT_MAX 256u
u32 g_ovl_rt[OVL_RT_MAX]; static int g_ovl_rt_any;
static void rt_ovl_set(u32 di, u32 base) {
    if (di >= OVL_RT_MAX) return;
    u32 v = base == g_ovl_desc[di].base ? 0 : base;
    if (g_ovl_rt[di] != v) { g_ovl_rt[di] = v; if (v) g_ovl_rt_any = 1;
        static int nl; if (v && nl++ < 8) fprintf(stderr, "[overlay] T99z43: image %08x runs at %08x: its addresses are read from there\n", g_ovl_desc[di].base, base); }
}
static void rt_ovl_native(u32 addr) {   /* a call ran the translated function at its own address: that image is at home again */
    if (!g_ovl_rt_any) return;
    for (u32 di = 0; di < g_ovl_n && di < OVL_RT_MAX; di++)
        if (g_ovl_rt[di] && addr >= g_ovl_desc[di].base && addr - g_ovl_desc[di].base < g_ovl_desc[di].size) g_ovl_rt[di] = 0;
}
static u32 rt_ovl_crc(u32 a, u32 mask) {   /* CRC-32 of the 48 bytes at a (table-driven since T65c: shared slots check it on every call); T99z43: masked words count as 0 */
    static u32 t[256]; static int init;
    if (!init) { for (u32 i = 0; i < 256; i++) { u32 c = i; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1))); t[i] = c; } init = 1; }
    unsigned c = 0xffffffffu;
    for (int i = 0; i < 12; i++) { u32 w = (mask >> i) & 1 ? 0 : LD32(a + 4 * i);
        c = (c >> 8) ^ t[(c ^ (w >> 24)) & 0xff]; c = (c >> 8) ^ t[(c ^ (w >> 16)) & 0xff]; c = (c >> 8) ^ t[(c ^ (w >> 8)) & 0xff]; c = (c >> 8) ^ t[(c ^ w) & 0xff]; }
    return ~c;
}
/* T99z48 gc2pc_ovlcache (Mario Golf: Toadstool Tour in a round at 14-20 fps, the game thread 80-94% inside the runtime's own
 * overlay code, not the game's).  Every call into a saved code image checks that image's 48-byte signature (a CRC) to see that
 * the same code is still in memory, and a call to code that is in no image (Camelot's tiny getter functions at the start of the
 * data files it loads, run directly since T65c) went through a search of every signature of every image (thousands) on each call.
 * The answer only changes when those 48 bytes change, so it is kept with a copy of them: the next call compares 48 bytes instead
 * of working out a CRC, and a search that found nothing is not repeated while the bytes are the same.  GC2PC_NO_OVLCACHE=1: off. */
static int ovlc_off(void) { static int o = -1; if (o < 0) o = getenv("GC2PC_NO_OVLCACHE") != NULL; return o; }
typedef struct { u32 a; int si, bad; const void* tab; u8 b[48]; } OVC;
static OVC g_ovc[2048];
#ifdef _MSC_VER
#define OVC_TLS __declspec(thread)
#else
#define OVC_TLS _Thread_local
#endif
static OVC_TLS int t_sbrec_on; static OVC_TLS u32 t_sbrec_n, t_sbrec[4];   /* rt_ovl_slot_bad: the signature spots one check read */
static int rt_ovl_sig_bad(u32 a, int si) {   /* 1: the 48 bytes at a are not signature si (the caller checked a + 48 < GUEST_RAM_END) */
    if (t_sbrec_on) { if (t_sbrec_n < 4) t_sbrec[t_sbrec_n] = a; t_sbrec_n++; }
    if (ovlc_off()) return rt_ovl_crc(a, g_ovl_sig[si].mask) != g_ovl_sig[si].crc;
    const void* tab = &g_ovl_sig[0]; const u8* m = MP(a);
    OVC* e = &g_ovc[((a >> 2) ^ ((u32)si * 0x9e3779b1u)) & 2047u];
    if (e->a == a && e->si == si && e->tab == tab && memcmp(m, e->b, 48) == 0) return e->bad;
    const int bad = rt_ovl_crc(a, g_ovl_sig[si].mask) != g_ovl_sig[si].crc;
    e->a = a; e->si = si; e->tab = tab; e->bad = bad; memcpy(e->b, m, 48);
    return bad;
}
typedef struct { u32 a; const void* tab; u8 b[48]; } OVM;   /* a search over all images that found nothing at a */
static OVM g_ovm[512], g_a2mm[512];
static int rt_ovl_miss_known(OVM* t, const void* tab, u32 a) {
    if (ovlc_off() || a + 48 >= GUEST_RAM_END) return 0;
    const OVM* e = &t[(a >> 2) & 511u];
    return e->a == a && e->tab == tab && memcmp(MP(a), e->b, 48) == 0;
}
static void rt_ovl_miss_note(OVM* t, const void* tab, u32 a) {
    if (ovlc_off() || a + 48 >= GUEST_RAM_END) return;
    OVM* e = &t[(a >> 2) & 511u]; e->a = a; e->tab = tab; memcpy(e->b, MP(a), 48);
    static int said; if (!said) { said = 1; fprintf(stderr, "[overlay] T99z48: calls to code that is in no saved image are remembered while that code stays the same (GC2PC_NO_OVLCACHE=1: off)\n"); }
}
static int rt_ovl_sig_at(const OVD* d, u32 off) {   /* index of the signature at this offset, or -1 */
    u32 lo = d->first, hi = d->first + d->n;
    while (lo < hi) { u32 m = (lo + hi) >> 1; if (g_ovl_sig[m].off < off) lo = m + 1; else hi = m; }
    return (lo < d->first + d->n && g_ovl_sig[lo].off == off) ? (int)lo : -1;
}
/* T65c: in a memory range several different code images share (link.py overlay_slot), the function translated at an
 * address is only the right one when its first words are what is in memory now; otherwise the call goes through rt_ovl_map
 * to the image that matches (translated at its own build address). */
/* T99z47 gc2pc_ovlnearsig (Mario Power Tennis: "no function at 80411e90" before the menu since the A/O/V module loads).  An entry
 * the converter added without a signature of its own (a pointer it found, a branch target into a shared slot, the rest of a split
 * function) counted as matching whatever was in memory.  Tennis swaps several modules through 80400000; with A/O/V there, a call to
 * 80411df0 ran the translation of the other module saved for that slot (f0e34), which went on to a spot that is the middle of a
 * function in A/O/V.  Such an entry is now judged by the nearest signed function start at or before it (as rt_ovl_map does since
 * T76); a mismatch sends the call to the image that is really there.  GC2PC_NO_OVLNEARSIG=1: as before. */
static int rt_ovl_sig_near(const OVD* d, u32 off, u32* sa_off) {   /* the signature at off, else the nearest one before it within 64 KB */
    int si = rt_ovl_sig_at(d, off); *sa_off = off;
    if (si >= 0) return si;
    static int nso = -1; if (nso < 0) nso = getenv("GC2PC_NO_OVLNEARSIG") != NULL;
    if (nso) return -1;
    u32 lo = d->first, hi = d->first + d->n;
    while (lo < hi) { u32 m = (lo + hi) >> 1; if (g_ovl_sig[m].off <= off) lo = m + 1; else hi = m; }
    if (lo <= d->first || off - g_ovl_sig[lo - 1].off > 0x10000u) return -1;
    *sa_off = g_ovl_sig[lo - 1].off; return (int)lo - 1;
}
static int rt_ovl_slot_bad_raw(u32 addr) {
    /* T99n: any code image saved from a run, not only shared slots: its translation runs only while those bytes are still there.
     * Ed, Edd n Eddy's heap holds a saved image at 80431268 and later loads a code package over it; the old translation ran
     * instead of the package's module.  GC2PC_NO_OVLCHECK=1: only shared slots are checked (as before). */
    static int all = -1; if (all < 0) all = getenv("GC2PC_NO_OVLCHECK") == NULL;
    if (all && g_ovl_n && addr >= 0x80000000u) {
        for (u32 di = 0; di < g_ovl_n; di++) {
            const OVD* d = &g_ovl_desc[di];
            if (addr < d->base || addr - d->base >= d->size) continue;
            u32 so; int si = rt_ovl_sig_near(d, addr - d->base, &so);   /* T99z47 */
            if (si >= 0 && d->base + so + 48 < GUEST_RAM_END && rt_ovl_sig_bad(d->base + so, si)) return 1;   /* T99z48 */
        }
    }
    if (!g_ovl_slot_n) return 0;
    for (u32 i = 0; i < g_ovl_slot_n; i++) {
        if (addr < g_ovl_slot[2 * i] || addr >= g_ovl_slot[2 * i + 1]) continue;
        for (u32 di = 0; di < g_ovl_n; di++) {
            const OVD* d = &g_ovl_desc[di];
            if (addr < d->base || addr - d->base >= d->size) continue;
            u32 so; int si = rt_ovl_sig_near(d, addr - d->base, &so);   /* T99z47 */
            { const int bad = si >= 0 && d->base + so + 48 < GUEST_RAM_END && rt_ovl_sig_bad(d->base + so, si);   /* T99z48 */
              if (bad && so != addr - d->base) { static unsigned nl; if (nl++ < 4) fprintf(stderr, "[overlay] T99z47: entry %08x has no signature; the function start before it (%08x) is not what is in memory: another image runs\n", addr, d->base + so); }
              return bad; }
        }
        return 0;
    }
    return 0;
}
/* T99z48 gc2pc_ovlcache: the whole check of a call target is kept too (which signature spots it read, a copy of their bytes and the
 * answer), so a call that comes again with that code unchanged compares those bytes and skips the signature searches. */
typedef struct { u32 addr, n, sa[3]; int bad; const void* tab; u8 b[3][48]; } SBC;
static SBC g_sbc[4096];
static int rt_ovl_slot_bad(u32 addr) {
    if (ovlc_off()) return rt_ovl_slot_bad_raw(addr);
    const void* tab = &g_ovl_sig[0]; SBC* e = &g_sbc[(addr >> 2) & 4095u];
    if (e->addr == addr && e->tab == tab) {
        u32 i = 0; while (i < e->n && memcmp(MP(e->sa[i]), e->b[i], 48) == 0) i++;
        if (i == e->n) return e->bad;
    }
    t_sbrec_on = 1; t_sbrec_n = 0; const int bad = rt_ovl_slot_bad_raw(addr); t_sbrec_on = 0;
    if (t_sbrec_n <= 3) { e->addr = addr; e->tab = tab; e->bad = bad; e->n = t_sbrec_n; for (u32 i = 0; i < t_sbrec_n; i++) { e->sa[i] = t_sbrec[i]; memcpy(e->b[i], MP(t_sbrec[i]), 48); } }
    else e->addr = 0;
    return bad;
}
static u32 rt_ovl_map(u32 addr) {
    if (!g_ovl_n || addr < 0x80000000u || addr + 48 >= GUEST_RAM_END) return 0;
    for (int i = 0; i < g_ovl_nwin; i++) {
        if (addr < g_ovl_win[i].base || addr - g_ovl_win[i].base >= g_ovl_win[i].size) continue;
        const OVD* d = &g_ovl_desc[g_ovl_win[i].d]; u32 off = addr - g_ovl_win[i].base;
        int si = rt_ovl_sig_at(d, off);
        u32 sa = addr;   /* where that signature's function starts in memory */
        if (si < 0) {   /* T76: not a function start of this image (a data word, or the middle of a function): judge the window by the nearest function start before it */
            u32 lo = d->first, hi = d->first + d->n;
            while (lo < hi) { u32 m = (lo + hi) >> 1; if (g_ovl_sig[m].off <= off) lo = m + 1; else hi = m; }
            if (lo > d->first) { si = (int)lo - 1; sa = g_ovl_win[i].base + g_ovl_sig[si].off; }
        }
        if (si >= 0 && sa + 48 < GUEST_RAM_END && rt_ovl_sig_bad(sa, si)) {   /* another image now sits there (T99z48: cached) */
            /* T76: Mario Golf: Toadstool Tour loads its title module (71e44) at 804041a0 and later a different module over the same
             * memory.  The old window stayed, so the new module's first constructor (a data word in the old image) was mapped to
             * the old image's data and trapped.  Drop the window and look for the image that is there now (below) instead of
             * giving up. */
            rt_ovl_set((u32)g_ovl_win[i].d, d->base);   /* T99z43 */
            g_ovl_win[i] = g_ovl_win[--g_ovl_nwin]; break; }
        rt_ovl_set((u32)g_ovl_win[i].d, g_ovl_win[i].base);   /* T99z43 */
        return d->base + off;
    }
    if (g_ovl_nwin >= 8) return 0;
    if (rt_ovl_miss_known(g_ovm, &g_ovl_sig[0], addr)) return 0;   /* T99z48: searched before, same code */
    u32 c = rt_ovl_crc(addr, 0), cm[4] = {0}, cmk[4] = {0}; int ncm = 0;   /* T99z43: the CRC per mask, worked out once each */
    for (u32 di = 0; di < g_ovl_n; di++) {
        const OVD* d = &g_ovl_desc[di];
        for (u32 k = d->first; k < d->first + d->n; k++) {
            u32 mk = g_ovl_sig[k].mask, ck = c;
            if (mk) { int q = 0; while (q < ncm && cmk[q] != mk) q++;
                if (q < ncm) ck = cm[q]; else { ck = rt_ovl_crc(addr, mk); if (ncm < 4) { cmk[ncm] = mk; cm[ncm++] = ck; } } }
            if (g_ovl_sig[k].crc != ck) continue;
            u32 off = g_ovl_sig[k].off; if (addr < off + 0x80000000u) continue;
            u32 base = addr - off;
            if (base + d->size + 48 >= GUEST_RAM_END || base == d->base) continue;
            u32 step = d->n > 48 ? d->n / 48 : 1, tried = 0, ok = 0;
            for (u32 j = d->first; j < d->first + d->n; j += step) {
                u32 a = base + g_ovl_sig[j].off; tried++;
                if (a + 48 < GUEST_RAM_END && rt_ovl_crc(a, g_ovl_sig[j].mask) == g_ovl_sig[j].crc) ok++;
            }
            if (tried && ok * 10 >= tried * 6) {
                g_ovl_win[g_ovl_nwin].base = base; g_ovl_win[g_ovl_nwin].size = d->size; g_ovl_win[g_ovl_nwin].d = (int)di; g_ovl_nwin++;
                fprintf(stderr, "[overlay] code image %08x..%08x is loaded at %08x: running the translated copy\n", d->base, d->base + d->size, base);
                rt_ovl_set(di, base);   /* T99z43 */
                return d->base + off;
            }
        }
    }
    rt_ovl_miss_note(g_ovm, &g_ovl_sig[0], addr);   /* T99z48 */
    return 0;
}
/* T65c: a call to a tiny function that was never translated, made only of constant loads and returns.  Camelot's games
 * (Mario Power Tennis, Mario Golf: Toadstool Tour) put three such functions at the start of data files they load (b / b / b,
 * then "lis r3,X; addi r3,r3,Y; blr" and "li r3,0; blr" twice): each new file stopped the game once until it was saved and
 * converted in.  Functions that only set registers from constants (addi/addis/ori/oris on r0..r31, li/lis) and return, with
 * at most a few plain branches on the way, are carried out directly; anything else still stops as before.
 * GC2PC_NO_TINYLEAF=1 turns this off. */
static int rt_tiny_leaf(Ctx* c, u32 addr) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_TINYLEAF") != NULL;
    if (off || addr < 0x80003000u || (addr & 3)) return 0;
    u32 r[32]; for (int i = 0; i < 32; i++) r[i] = c->r[i];
    u32 pc = addr;
    for (int n = 0; n < 24; n++) {
        if (pc < 0x80000000u || pc + 4 > GUEST_RAM_END) return 0;
        u32 w = LD32(pc), op = w >> 26, d = (w >> 21) & 31, a = (w >> 16) & 31; u32 si = (u32)(s32)(int16_t)(w & 0xffff), ui = w & 0xffff;
        if (w == 0x4e800020u) {   /* blr: done */
            for (int i = 0; i < 32; i++) c->r[i] = r[i];
            static int nl; if (nl++ < 16) fprintf(stderr, "[overlay] the untranslated tiny function at %08x (constants and a return) was carried out directly: r3=%08x\n", addr, c->r[3]);
            return 1;
        }
        if (op == 14) r[d] = (a ? r[a] : 0) + si;                       /* addi / li */
        else if (op == 15) r[d] = (a ? r[a] : 0) + (si << 16);          /* addis / lis */
        else if (op == 24) r[a] = r[d] | ui;                            /* ori */
        else if (op == 25) r[a] = r[d] | (ui << 16);                    /* oris */
        else if (op == 18 && !(w & 3)) { s32 t = (s32)(w & 0x3fffffcu); if (t & 0x2000000) t -= 0x4000000; pc += (u32)t; continue; }   /* b */
        else return 0;
        pc += 4;
    }
    return 0;
}
static GuestFn rt_lookup(u32 addr);
/* T99z58 gc2pc_hostcode: host functions placed at guest addresses that hold no translated code (the launcher's own disc loader,
 * launcher.cpp).  A call or jump to such an address runs the host function. */
static struct { u32 a; GuestFn f; } g_hostcode[16]; static int g_hostcode_n;
void rt_hostcode_set(u32 addr, GuestFn f) {
    for (int i = 0; i < g_hostcode_n; i++) if (g_hostcode[i].a == addr) { g_hostcode[i].f = f; return; }
    if (g_hostcode_n < 16) { g_hostcode[g_hostcode_n].a = addr; g_hostcode[g_hostcode_n].f = f; g_hostcode_n++; }
}
static GuestFn rt_hostcode(u32 addr) { for (int i = 0; i < g_hostcode_n; i++) if (g_hostcode[i].a == addr) return g_hostcode[i].f; return 0; }
void rt_call_raw(Ctx* c, u32 addr);
void rt_call(Ctx* c, u32 addr) {
    rt_call_raw(c, addr);
#ifdef RT_HAS_TAIL
    RT_DRAIN(c);   /* the tail branches it left (rt.h) */
#endif
}
/* the call alone (rt_drain runs the tail branches itself, in a loop) */
static u32 rt_a2m_map(u32 addr);
void rt_call_raw(Ctx* c, u32 addr) {
    /* same memory, different mirror: physical (0x00xxxxxx) and uncached (0xC0xxxxxx) code addresses run the cached
     * 0x80xxxxxx code - the SDK passes physical addresses for exception/interrupt handlers (as gcrecomp's dispatcher does) */
    if (addr < 0x01800000u) addr |= 0x80000000u;
    else if (addr >= 0xC0000000u && addr < 0xC1800000u) addr = (addr & 0x01ffffffu) | 0x80000000u;
    if ((addr >> 21) == (0x81200000u >> 21)) { extern void rt_prog_launch_check(u32 target); rt_prog_launch_check(addr); }   /* T99z17: 0x812xxxxx-0x813xxxxx */
    u32 lo = 0, hi = g_func_table_n;
    while (lo < hi) {
        u32 m = (lo + hi) >> 1;
        if (g_func_table[m].a < addr) lo = m + 1; else hi = m;
    }
    if (lo < g_func_table_n && g_func_table[lo].a == addr && !rt_ovl_slot_bad(addr)) { rt_ovl_native(addr); g_func_table[lo].f(c); return; }
    {   u32 m = rt_ovl_map(addr);
        if (!m) m = rt_a2m_map(addr);   /* T99n: a call through a pointer into a code module the game linked itself (T99m left this out) */
        if (m) {
            u32 l2 = 0, h2 = g_func_table_n;
            while (l2 < h2) { u32 mm = (l2 + h2) >> 1; if (g_func_table[mm].a < m) l2 = mm + 1; else h2 = mm; }
            if (l2 < g_func_table_n && g_func_table[l2].a == m) { g_func_table[l2].f(c); return; }
        } }
    if (g_hostcode_n) { GuestFn h = rt_hostcode(addr); if (h) { h(c); return; } }   /* T99z58 */
    if (rt_tiny_leaf(c, addr)) return;   /* T65c */
    /* T99z15 gc2pc_thunk: an untranslated spot that is only a branch on to translated code (a thunk: 'b X', the first word of a
     * function the converter never saw as an entry).  Mario Power Tennis calls 8099a728 = 'b 809a49c4' in the gameplay module it
     * loads into its heap; the function it branches to is translated.  The call goes on to X.  Up to 4 such hops.
     * GC2PC_NO_THUNK=1: stop as before. */
    {   static int off = -1; if (off < 0) off = getenv("GC2PC_NO_THUNK") != NULL;
        u32 t = addr;
        for (int hop = 0; !off && hop < 4 && t >= 0x80003000u && t + 4 <= GUEST_RAM_END && !(t & 3u); hop++) {
            u32 w = LD32(t);
            if (w >> 26 != 18 || (w & 3u)) break;   /* only a plain 'b' (no link, relative) */
            s32 d = (s32)(w & 0x3fffffcu); if (d & 0x2000000) d -= 0x4000000; t += (u32)d;
            GuestFn f = rt_lookup(t);
            if (f) { static int nl; if (nl++ < 8) fprintf(stderr, "[overlay] T99z15: untranslated %08x is a branch to translated %08x: going on there\n", addr, t); f(c); return; }
        } }
    /* T99s: a call through a NULL pointer from the game's own GX code (a function that writes the GPU's FIFO port 0xCC008000
     * itself: lis rX,0xCC01).  The host replaces GXInit, so callbacks GXInit stores in the SDK's GXData (the texture and TLUT
     * region callbacks) stay 0 there, and an SDK GXLoadTexObj / GXLoadTlut the converter could not name calls 0 (Resident Evil 4,
     * both discs, before the title).  Those callbacks only choose texture-memory (TMEM) areas, which the renderer does not use:
     * the call is answered with an empty region (64 zero bytes at 0x80002f00, unused exception-vector space).
     * GC2PC_NO_GXNULLCB=1: stop as before. */
    if (addr == 0x80000000u && !getenv("GC2PC_NO_GXNULLCB")) {
        u32 l = 0, h = g_func_table_n, lr = c->lr;
        while (l < h) { u32 m = (l + h) >> 1; if (g_func_table[m].a <= lr) l = m + 1; else h = m; }
        int gx = 0;
        if (l > 0 && lr >= 0x80003000u && lr < GUEST_RAM_END - 0x400u) {
            u32 st = g_func_table[l - 1].a, en = (l < g_func_table_n) ? g_func_table[l].a : lr + 0x200u;
            if (en > lr + 0x200u) en = lr + 0x200u;
            if (st + 0x1000u < lr) st = lr - 0x1000u;
            for (u32 a = st; a < en && !gx; a += 4) { u32 w = LD32(a); if ((w & 0xfc1fffffu) == 0x3c00cc01u) gx = 1; }
        }
        if (gx) {
            static unsigned n; if (n++ < 3) fprintf(stderr, "[gx] T99s: the game's own GX code (lr %08x) called a callback the host GXInit never set: answered with an empty texture-memory region\n", lr);
            memset(MP(0x80002f00u), 0, 64); c->r[3] = 0x80002f00u; return;
        }
    }
    /* (addresses below 0x01800000 were made 0x80xxxxxx above: "0x80000000" is a call through a NULL pointer)
     * the object in r3 and the table its first word points to: a C++ call through an unbuilt object shows here */
    {   u32 o = c->r[3];
        if (o >= 0x80000000u && o < GUEST_RAM_END - 16) {
            u32 v = LD32(o);
            fprintf(stderr, "[crash] object r3=%08x: %08x %08x %08x %08x", o, v, LD32(o + 4), LD32(o + 8), LD32(o + 12));
            if (v >= 0x80000000u && v < GUEST_RAM_END - 16) fprintf(stderr, "   [%08x]: %08x %08x %08x %08x", v, LD32(v), LD32(v + 4), LD32(v + 8), LD32(v + 12));
            fprintf(stderr, "\n");
            /* T91: not an object within 64 KB of the current stack pointer: watching a stack page traps on nearly every call (Ed, Edd n Eddy ran with two
             * of its main-stack addresses watched for two days of tests), and a stack slot is reused by every function anyway */
            if (!(o + 0x10000u > c->r[1] && o < c->r[1] + 0x10000u)) rt_watch_note(o, 16);   /* a call to no known function: watch this object on the next run (T63) */
        } }
    /* T99z67 gc2pc_fnptrsrc: where the bad function pointer was read from.  The call site is usually lwz rS,d(rA); mtctr rS;
     * bctrl (or mtlr; blrl): the words at rA, which heap block holds them, and rA is watched on the next run (gc2pc_watch.txt), so the
     * next crash shows what overwrote it (Super Smash Bros. Melee: a NULL proc after ~4 matches, its object all zeros). */
    if (c->lr >= 0x80003004u && c->lr < GUEST_RAM_END && (LD32(c->lr - 4) == 0x4e800421u || LD32(c->lr - 4) == 0x4e800021u)) {   /* bctrl / blrl */
        const u32 mt = LD32(c->lr - 4) == 0x4e800421u ? 0x7c0903a6u : 0x7c0803a6u;   /* mtctr / mtlr */
        int ms = -1;
        for (u32 a = c->lr - 8, k = 0; k < 16 && a >= 0x80003000u; k++, a -= 4) {
            const u32 w = LD32(a);
            if (ms < 0) { if ((w & 0xfc1fffffu) == mt) ms = (int)((w >> 21) & 31); continue; }
            if ((w >> 26) == 32 && (int)((w >> 21) & 31) == ms) {   /* lwz rS,d(rA) */
                const int ra = (int)((w >> 16) & 31); const s32 d = (s16)(w & 0xffffu);
                const u32 obj = ra ? c->r[ra] : 0, src = obj + (u32)d;
                fprintf(stderr, "[crash] T99z67: the function pointer was read at %08x (lwz r%d,%d(r%d) at %08x, r%d=%08x)", src, ms, d, ra, a, ra, obj);
                if (obj >= 0x80000000u && obj < GUEST_RAM_END - 64) {
                    fprintf(stderr, ":"); for (int q = 0; q < 16; q++) fprintf(stderr, " %08x", LD32(obj + 4u * (u32)q));
                    extern int hle_heap_where(u32 addr, u32* lo, u32* hi); u32 lo = 0, hi = 0; const int wh = hle_heap_where(obj, &lo, &hi);
                    fprintf(stderr, "\n[crash] T99z67: r%d is %s", ra, wh == 1 ? "in an allocated heap block" : wh == 2 ? "in a FREE heap block" : "outside the host heaps");
                    if (wh) fprintf(stderr, " (%08x-%08x)", lo, hi);
                    if (!(obj + 0x10000u > c->r[1] && obj < c->r[1] + 0x10000u)) rt_watch_note(obj, 32);
                }
                fprintf(stderr, "\n");
                break;
            }
        }
    }
    if (addr > 0x80000000u && addr < GUEST_RAM_END - 32)   /* code copied or loaded into RAM at run time shows here */
        fprintf(stderr, "[crash] words at the target: %08x %08x %08x %08x %08x %08x %08x %08x\n", LD32(addr), LD32(addr + 4),
                LD32(addr + 8), LD32(addr + 12), LD32(addr + 16), LD32(addr + 20), LD32(addr + 24), LD32(addr + 28));
    if (addr > 0x80000000u && addr < GUEST_RAM_END - 32) rt_capture_overlay(addr);
    g_die_ctx = c; rt_die(addr == 0x80000000u ? "rt_call: no function at guest address 0x%08x (a NULL function pointer)\n" : "rt_call: no function at guest address 0x%08x\n", addr);
}
/* ---- T99m: code modules the game links itself from its own resource packages (tools/a2m.py, link.py a2m_modules: Ed, Edd n
 * Eddy's eee/*.gc).  The converter translated each module ahead of time at a build address of its own (from the disc, no run-time
 * capture).  The game loads the package anywhere in its heap and patches the module for that address, so:
 *  - a call into the loaded copy runs the translated function at the same offset (found by the CRC of a function's first 12 words,
 *    leaving out the words the game's loader patches: g_a2m_sig.mask);
 *  - every place the loader patches is read from the copy in memory by the translated code (rt_a2m_base, rt_a2m_b24).
 * GC2PC_NO_A2M=1: no mapping (the old missing-code capture runs instead). */
typedef struct { u32 off, crc, mask; } A2MS;
typedef struct { u32 b, size, first, n; const char* name; } A2MD;
typedef struct { u32 k, off, val; } A2MX;   /* T99n: a word of module k's code that a look-alike module has different (gen.py) */
#define g_a2m_sig PROGSW_TABLE(A2MS, a2m_sig)   /* T99z17: through the current program */
#define g_a2m_desc PROGSW_TABLE(A2MD, a2m_desc)
#define g_a2m_disc PROGSW_TABLE(A2MX, a2m_disc)
#define A2M_MAX 512u
u32 g_a2m_rt[A2M_MAX];   /* (read directly by translated module code) where module k's image is in memory now (0 = not seen yet) */
u32 rt_a2m_base(u32 k) { return k < A2M_MAX ? g_a2m_rt[k] : 0; }
u32 rt_a2m_b24(u32 k, u32 off) {   /* the target of a branch the game's loader patched (a call to a function imported by name) */
    const u32 p = rt_a2m_base(k) + off, w = LD32(p);
    s32 li = (s32)(w & 0x03fffffcu); if (li & 0x02000000) li -= 0x04000000;
    return (w & 2) ? (u32)li : p + (u32)li;
}
static u32 rt_a2m_crc(u32 a, u32 mask) {   /* rt_ovl_crc with the masked words taken as 0 */
    static u32 t[256]; static int init;
    if (!init) { for (u32 i = 0; i < 256; i++) { u32 c = i; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1))); t[i] = c; } init = 1; }
    unsigned c = 0xffffffffu;
    for (int i = 0; i < 12; i++) { u32 w = (mask >> i) & 1 ? 0 : LD32(a + 4 * i);
        c = (c >> 8) ^ t[(c ^ (w >> 24)) & 0xff]; c = (c >> 8) ^ t[(c ^ (w >> 16)) & 0xff]; c = (c >> 8) ^ t[(c ^ (w >> 8)) & 0xff]; c = (c >> 8) ^ t[(c ^ w) & 0xff]; }
    return ~c;
}
static int rt_a2m_sig_at(const A2MD* d, u32 off) {
    u32 lo = d->first, hi = d->first + d->n;
    while (lo < hi) { u32 m = (lo + hi) >> 1; if (g_a2m_sig[m].off < off) lo = m + 1; else hi = m; }
    return (lo < d->first + d->n && g_a2m_sig[lo].off == off) ? (int)lo : -1;
}
/* T99z41 gc2pc_a2mstale (Ed, Edd n Eddy: crash entering level 1, "no function at 80dae180"): a call to an address with no
 * signature of its own in a module that was found earlier (not every function has one: gen.py signs only starts whose first 12
 * words are mostly non-zero).  The game may have loaded another package over that module since (level 1's code over the hub's), and
 * only a call that lands on a signed function noticed it.  Check the nearest signed function at or below the address instead: if
 * its words no longer match, the module is not there any more.  Before T99z39 the junk "functions" in the modules' data gave more
 * signatures, which hid this.  GC2PC_NO_A2MSTALE=1: off. */
static int rt_a2m_stale(const A2MD* d, u32 b, u32 addr) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_A2MSTALE") != NULL;
    if (off || !d->n) return 0;
    const u32 o = addr - b; u32 lo = d->first, hi = d->first + d->n;
    while (lo < hi) { u32 m = (lo + hi) >> 1; if (g_a2m_sig[m].off <= o) lo = m + 1; else hi = m; }
    if (lo == d->first) return 0;   /* no signed function below it */
    const A2MS* g = &g_a2m_sig[lo - 1]; const u32 a = b + g->off;
    if (a + 48 >= GUEST_RAM_END) return 1;
    return rt_a2m_crc(a, g->mask) != g->crc;
}
/* T99n: the package at base holds module k and not a look-alike of it (every word that tells them apart is k's) */
static int rt_a2m_is(u32 k, u32 base) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_A2MDISC") != NULL;
    if (off) return 1;
    for (u32 i = 0; i < g_a2m_disc_n; i++)
        if (g_a2m_disc[i].k == k && (base + g_a2m_disc[i].off + 4 > GUEST_RAM_END || LD32(base + g_a2m_disc[i].off) != g_a2m_disc[i].val)) return 0;
    return 1;
}
static u32 rt_a2m_map(u32 addr) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_A2M") != NULL;
    if (off || !g_a2m_n || addr < 0x80000000u || addr + 48 >= GUEST_RAM_END) return 0;
    const u32 n = g_a2m_n < A2M_MAX ? g_a2m_n : A2M_MAX;
    for (u32 k = 0; k < n; k++) {   /* a module already found there */
        const A2MD* d = &g_a2m_desc[k]; const u32 b = g_a2m_rt[k];
        if (!b || addr < b || addr >= b + d->size) continue;
        const int si = rt_a2m_sig_at(d, addr - b);
        if ((si >= 0 && rt_a2m_crc(addr, g_a2m_sig[si].mask) != g_a2m_sig[si].crc) || !rt_a2m_is(k, b)) { g_a2m_rt[k] = 0; continue; }   /* something else is there now */
        if (si < 0 && rt_a2m_stale(d, b, addr)) {   /* T99z41 */
            static unsigned ns; if (ns++ < 8) fprintf(stderr, "[a2m] T99z41 gc2pc_a2mstale: code module %s was at %08x, but the code around %08x is not its code any more (another package was loaded there): looking again\n", d->name ? d->name : "?", b, addr);
            g_a2m_rt[k] = 0; continue; }
        return d->b + (addr - b);
    }
    if (rt_ovl_miss_known(g_a2mm, &g_a2m_sig[0], addr)) return 0;   /* T99z48 gc2pc_ovlcache: searched before, same code */
    for (u32 k = 0; k < n; k++) {   /* the first call into a package the game has just loaded */
        const A2MD* d = &g_a2m_desc[k];
        for (u32 j = d->first; j < d->first + d->n; j++) {
            const u32 o = g_a2m_sig[j].off; if (addr < 0x80000000u + o) continue;
            const u32 base = addr - o; if (base + d->size >= GUEST_RAM_END) continue;
            if (rt_a2m_crc(addr, g_a2m_sig[j].mask) != g_a2m_sig[j].crc) continue;
            u32 step = d->n > 48 ? d->n / 48 : 1, tried = 0, ok = 0;
            for (u32 i = d->first; i < d->first + d->n; i += step) {
                const u32 a = base + g_a2m_sig[i].off; tried++;
                if (a + 48 < GUEST_RAM_END && rt_a2m_crc(a, g_a2m_sig[i].mask) == g_a2m_sig[i].crc) ok++;
            }
            if (tried && ok * 10 >= tried * 8 && rt_a2m_is(k, base)) {
                for (u32 q = 0; q < n; q++) if (q != k && g_a2m_rt[q] && g_a2m_rt[q] < base + d->size && base < g_a2m_rt[q] + g_a2m_desc[q].size) g_a2m_rt[q] = 0;   /* replaced */
                g_a2m_rt[k] = base;
                static unsigned nl; if (nl++ < 64) fprintf(stderr, "[a2m] T99m: code module %s (translated from the disc) is loaded at %08x: running the translated module\n", d->name ? d->name : "?", base);
                return d->b + o;
            }
        }
    }
    rt_ovl_miss_note(g_a2mm, &g_a2m_sig[0], addr);   /* T99z48 */
    return 0;
}
static GuestFn rt_lookup(u32 addr) {
    if (addr < 0x01800000u) addr |= 0x80000000u;
    else if (addr >= 0xC0000000u && addr < 0xC1800000u) addr = (addr & 0x01ffffffu) | 0x80000000u;
    if (g_hostcode_n) { GuestFn h = rt_hostcode(addr); if (h) return h; }
    u32 lo = 0, hi = g_func_table_n;
    while (lo < hi) { u32 m = (lo + hi) >> 1; if (g_func_table[m].a < addr) lo = m + 1; else hi = m; }
    if (lo < g_func_table_n && g_func_table[lo].a == addr && !rt_ovl_slot_bad(addr)) { rt_ovl_native(addr); return g_func_table[lo].f; }
    u32 m = rt_ovl_map(addr);
    if (!m) m = rt_a2m_map(addr);   /* T99m */
    if (m) { lo = 0; hi = g_func_table_n; while (lo < hi) { u32 mm = (lo + hi) >> 1; if (g_func_table[mm].a < m) lo = mm + 1; else hi = mm; }
        if (lo < g_func_table_n && g_func_table[lo].a == m) return g_func_table[lo].f; }
    return 0;
}
int rt_is_func(u32 addr) { return rt_lookup(addr) != 0; }   /* is there translated (or host) code at this guest address? */
/* T99z14 gc2pc_lrjump (RT_PUSH / RT_RET in rt.h, emitted by recomp/lift.py around calls): a call returned, but the callee's last blr went to
 * lr = x, not to this call's own return address ra.  On hardware the CPU continues at x.  Compiled code never does this; hand-
 * written code does (Nintendo's NES emulator in Zelda: Collector's Edition calls its 6502 opcode handlers with blrl; a handler
 * puts a memory-read routine in lr and "returns" into it, one handler is the loop head itself, and when the loop's time slice
 * ends its epilogue returns from the whole frame, two C levels up - before this, the loop went on with the caller's r30/r31 = 0
 * and called address 0).
 *   - x is translated code: it is a jump.  Run it here (at this host depth, so chains of such jumps don't grow the host stack),
 *     then look at lr again.
 *   - x is a return address (the word before it is a branch-and-link) of a call that is still waiting on this context (RT_PUSH
 *     keeps the return addresses of the calls in progress): that frame is further up.  This function returns 1 and the generated
 *     code returns too, until the call whose return address is x (it continues there).
 *   - anything else: continue at ra as before (logged).
 * GC2PC_NO_LRJUMP=1: off (continue at ra, as before T99z14). */
static int lr_is_ret(u32 x) {
    if ((x & 3u) || x < 0x80003004u || x >= GUEST_RAM_END) return 0;
    u32 w = LD32(x - 4u), op = w >> 26;
    if (!(w & 1u)) return 0;
    if (op == 18 || op == 16) return 1;                                  /* bl / bcl */
    if (op == 19) { u32 xo = (w >> 1) & 0x3ffu; return xo == 16 || xo == 528; }   /* blrl / bctrl */
    return 0;
}
int rt_lrjump(Ctx* c, u32 ra) {
    static int off = -1; static unsigned njump, nunwind, nkeep;
    if (off < 0) { off = getenv("GC2PC_NO_LRJUMP") != NULL; if (!off) fprintf(stderr, "[lrjump] T99z14: a call that returns somewhere other than its return address continues there (GC2PC_NO_LRJUMP=1: off)\n"); }
    if (off) return 0;
    for (unsigned k = 0; c->lr != ra; k++) {
        u32 x = c->lr;
        if (x >= 0x80000000u && x < GUEST_RAM_END && !(x & 3u)) {
            if ((x >> 21) == (0x81200000u >> 21)) { extern void rt_prog_launch_check(u32 target); rt_prog_launch_check(x); }   /* T99z17 */
            GuestFn f = rt_lookup(x);
            if (f) {
                if (njump < 6) { njump++; fprintf(stderr, "[lrjump] T99z14: the call returning to %08x returned to %08x (translated code): continuing there\n", ra, x); }
                { static u32 deep; if (c->rsn > deep && c->rsn >= 64u && (deep < 64u || c->rsn >= deep * 2u)) { deep = c->rsn; fprintf(stderr, "[lrjump] T99z14: %u calls in progress on this thread\n", c->rsn); } }
                f(c);
#ifdef RT_HAS_TAIL
                RT_DRAIN(c);
#endif
                if (!(k & 0xfffu) && k) rt_backedge_poll(c);
                continue;
            }
            if (lr_is_ret(x)) {   /* only to a call that is really waiting on this context (its return address is in c->rs) */
                const u32 n = c->rsn < 256u ? c->rsn : 256u; int found = 0;
                for (u32 k2 = n; k2-- > 0 && !found;) if (c->rs[k2] == x) found = 1;   /* newest first */
                if (found) {
                    if (nunwind < 6) { nunwind++; fprintf(stderr, "[lrjump] T99z14: the call returning to %08x returned to %08x, an earlier call's return address (stack %08x): returning to that call\n", ra, x, c->r[1]); }
                    return 1;
                }
            }
        }
        if (nkeep < 6) { nkeep++; fprintf(stderr, "[lrjump] T99z14: the call returning to %08x left lr %08x: continuing at %08x as before\n", ra, x, ra); }
        c->lr = ra;   /* as if it had returned there: the odd lr must not reach the next return check */
        return 0;
    }
    return 0;
}
/* The SDK uses rfi in two ways outside the exception vectors (which the host replaces): to enter a routine in real
 * mode (RealMode -> Config24MB/Config48MB) and to come back from it to the caller.  In the recompiled call model the
 * first is a call and the second is a return. */
void rt_rfi(Ctx* c) {
    u32 to = c->spr[26]; c->msr = c->spr[27];
    if ((to | 0x80000000u) == (c->lr | 0x80000000u)) return;
    GuestFn f = rt_lookup(to);
    if (f) {
        f(c);
#ifdef RT_HAS_TAIL
        RT_DRAIN(c);
#endif
        return;
    }
    fprintf(stderr, "rfi to 0x%08x (not a function entry): treated as return\n", to);
}
void rt_trap(Ctx* c, u32 pc, const char* what) {
    (void)c; fprintf(stderr, "trap at 0x%08x: %s\n", pc, what); fflush(stderr); abort();
}
void rt_unimpl_hle(Ctx* c, const char* name) {
    (void)c; fprintf(stderr, "unimplemented host function: %s (lr=0x%08x r3=0x%08x)\n", name, c->lr, c->r[3]); fflush(stderr); abort();
}

/* ----------------------------------------------------------- hw / sprs */
int  rt_is_hw(u32 a) { return (a & 0xf8000000u) == 0xc8000000u; }

u32 rt_mfspr(Ctx* c, u32 n) { return n < 1024 ? c->spr[n] : 0; }
void rt_mtspr(Ctx* c, u32 n, u32 v) { if (n < 1024) c->spr[n] = v; }

/* Optional "virtual" timebase: the game measures frame time with the timebase, so under speed-up, slow-motion or a hitching
 * frame real time would make it see huge/tiny frame deltas (sliding, clipping through walls).  With it on, time advances by
 * exactly one frame per retrace, with real time only interpolating inside the frame (so busy-wait loops still finish). */
static int g_tbv = 0; static u64 g_tbv_base, g_tbv_real0, g_tbv_per; static double g_tbv_k = 1.0;
static u64 g_tbv_last;   /* the last value the game read (tb_now) */
static u64 tb_real(void);
void rt_tb_virtual_frame(u64 ticks_per_frame, double speed) {
    u64 now = tb_real();
    if (!g_tbv) { g_tbv = 1; g_tbv_base = now; } else g_tbv_base += g_tbv_per;
    /* T87: when the clock ran on past the end of the last frame (the game sat in a clock wait for over 100 ms), the new frame starts
     * from the last value the game read, not one frame after the old start.  Otherwise every reading of the new frame was below that
     * value and the clock stood still (one tick per read) until real time had caught up - the game's next clock wait then took
     * that much longer again, and a game that paces itself on OSGetTime/OSGetTick stayed slow once it had been slow.
     * GC2PC_TB_NOCATCH=1: as before. */
    { static int off = -1; if (off == -1) off = getenv("GC2PC_TB_NOCATCH") != NULL;
      if (!off && g_tbv_last > g_tbv_base) g_tbv_base = g_tbv_last; }
    g_tbv_real0 = now; g_tbv_per = ticks_per_frame; g_tbv_k = speed;
}
static u64 tb_now(void) {
    u64 r = tb_real();
    { static int realtime = -1; if (realtime < 0) realtime = getenv("GC2PC_REALTIME") != NULL; if (realtime) return r; }   /* diagnostics: wall clock only */
    if (!g_tbv) return r;
    u64 e = r > g_tbv_real0 ? r - g_tbv_real0 : 0; e = (u64)((double)e * g_tbv_k);
    /* Within a frame time is pinned at the frame's end, so a hitch never shows up as a huge delta.  But a game that
     * busy-waits on the clock without reaching a retrace (long boot-time init, short OSGetTime delays) must still see
     * time pass: after 100 ms of real time past the frame the clock runs freely again.  Readings never go backwards. */
    if (e >= g_tbv_per) { u64 over = e - g_tbv_per; e = (g_tbv_per ? g_tbv_per - 1 : 0) + (over > 4050000u ? over - 4050000u : 0); }
    u64 v = g_tbv_base + e; if (v <= g_tbv_last) v = g_tbv_last + 1; g_tbv_last = v;
    return v;
}
static u64 tb_mono(void);
/* 40.5 MHz timebase.  The console sets it from its clock at boot: OSGetTime is the time since 1 January 2000.  Starting
 * at 0 made every save stamped "01/01/2000", and games that compare that stamp with the card's own file time (Dragon
 * Ball Z Budokai 2) called their save corrupt after a restart.  Local time, as the console's clock is set. */
static u64 tb_real(void) {
    static u64 off; static int init;
    if (!init) {   /* the console clock holds local wall-clock time (a GameCube is set to the time on the wall), not UTC */
        init = 1; time_t t = time(NULL); struct tm lt;
#ifdef _WIN32
        localtime_s(&lt, &t); time_t loc = _mkgmtime(&lt);
#else
        localtime_r(&t, &lt); time_t loc = timegm(&lt);
#endif
        if (loc == (time_t)-1) loc = t;
        u64 since2000 = loc > 946684800 ? (u64)(loc - 946684800) : 0;
        if (getenv("GC2PC_FIXEDCLOCK")) since2000 = 86400ull * 365;   /* diagnostics: same start date every run (repeatable tests) */
        off = since2000 * 40500000ull - tb_mono(); }
    return tb_mono() + off;
}
static u64 tb_mono(void) {
#ifdef _WIN32
    static double k;   /* T99z48 gc2pc_cheapclock: the counter's rate is fixed at boot, so it is read once (was on every reading) */
    if (k == 0.0) { LARGE_INTEGER f; QueryPerformanceFrequency(&f); k = 40500000.0 / (double)f.QuadPart; }
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    return (u64)((double)t.QuadPart * k);
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 40500000ull + (u64)ts.tv_nsec * 81ull / 2000ull;
#endif
}
u64 rt_tb_real_now(void) { return tb_real(); }   /* wall clock in timebase ticks (ignores the virtual timebase) */
u64 rt_host_us(void) { return tb_mono() * 2ull / 81ull; }   /* host monotonic clock in microseconds (40.5 ticks per us) */
u32 rt_mftb_lo(void) { return (u32)tb_now(); }
u32 rt_mftb_hi(void) { return (u32)(tb_now() >> 32); }

/* ------------------------------------------------------------------ FP */
u32 rt_fctiw(double d, int mode) {
    if (d != d) return 0x80000000u;
    double r = mode == 1 ? trunc(d) : mode == 2 ? ceil(d) : mode == 3 ? floor(d) : nearbyint(d);
    if (r >= 2147483648.0) return 0x7fffffffu;
    if (r < -2147483648.0) return 0x80000000u;
    return (u32)(s32)r;
}
/* T99z46 gc2pc_fctiwrn (Super Monkey Ball: the ball fell straight through the floor of every stage).  fctiw rounds the way
 * FPSCR[RN] says.  SMB's floor() (mathutil_floor) sets RN to "toward -infinity" with mtfsb1 30/31, converts with fctiw and puts
 * FPSCR back; its collision grid finds the stage triangles under the ball with it.  fctiw always rounded to nearest here, so for
 * half of every grid cell the ball looked up the neighbouring cell and met no floor.  The rounding mode now comes from the
 * game's FPSCR, as on the console (fctiwz, toward zero, is unchanged).  GC2PC_NO_FCTIWRN=1: always to nearest, as before. */
u32 rt_fctiw_rn(double d, u32 fpscr) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_FCTIWRN") != NULL;
    const int rn = off ? 0 : (int)(fpscr & 3);
    if (rn >= 2) { static unsigned nl; if (nl++ < 1) fprintf(stderr, "[fp] T99z46: fctiw in the rounding mode the game set (%s)\n", rn == 3 ? "toward -infinity" : "toward +infinity"); }
    return rt_fctiw(d, rn);
}
typedef struct { s32 base, dec; } BD;
static const BD fres_t[32] = {
 {0x7ff800,0x3e1},{0x783800,0x3a7},{0x70ea00,0x371},{0x6a0800,0x340},{0x638800,0x313},{0x5d6200,0x2ea},{0x579000,0x2c4},{0x520800,0x2a0},
 {0x4cc800,0x27f},{0x47ca00,0x261},{0x430800,0x245},{0x3e8000,0x22a},{0x3a2c00,0x212},{0x360800,0x1fb},{0x321400,0x1e5},{0x2e4a00,0x1d1},
 {0x2aa800,0x1be},{0x272c00,0x1ac},{0x23d600,0x19b},{0x209e00,0x18b},{0x1d8800,0x17c},{0x1a9000,0x16e},{0x17ae00,0x15b},{0x14f800,0x15b},
 {0x124400,0x143},{0x0fbe00,0x143},{0x0d3800,0x12d},{0x0ade00,0x12d},{0x088400,0x11a},{0x065000,0x11a},{0x041c00,0x108},{0x020c00,0x106}};
static const BD rsq_t[32] = {
 {0x1a7e800,-0x568},{0x17cb800,-0x4f3},{0x1552800,-0x48d},{0x130c000,-0x435},{0x10f2000,-0x3e7},{0x0eff000,-0x3a2},{0x0d2e000,-0x365},{0x0b7c000,-0x32e},
 {0x09e5000,-0x2fc},{0x0867000,-0x2d0},{0x06ff000,-0x2a8},{0x05ab800,-0x283},{0x046a000,-0x261},{0x0339800,-0x243},{0x0218800,-0x226},{0x0105800,-0x20b},
 {0x3ffa000,-0x7a4},{0x3c29000,-0x700},{0x38aa000,-0x670},{0x3572000,-0x5f2},{0x3279000,-0x584},{0x2fb7000,-0x524},{0x2d26000,-0x4cc},{0x2ac0000,-0x47e},
 {0x2881000,-0x43a},{0x2665000,-0x3fa},{0x2468000,-0x3c2},{0x2287000,-0x38e},{0x20c1000,-0x35e},{0x1f12000,-0x332},{0x1d79000,-0x30a},{0x1bf4000,-0x2e6}};
double rt_fres(double val) {
    s64 in = (s64)d2b(val); s64 man = in & ((1LL << 52) - 1); s64 sign = in & (s64)(1ULL << 63); s64 ex = in & (0x7ffLL << 52);
    if (man == 0 && ex == 0) return copysign(INFINITY, val);
    if (ex == (0x7ffLL << 52)) { if (man == 0) return copysign(0.0, val); return b2d(d2b(val) | (1ull << 51)); }
    if (ex < (895LL << 52)) return copysign((double)3.40282347e+38f, val);
    if (ex >= (1149LL << 52)) return copysign(0.0, val);
    ex = (0x7fdLL << 52) - ex;
    int i = (int)(man >> 37); const BD* e = &fres_t[i / 1024];
    in = sign | ex; in |= (s64)(e->base - (e->dec * (i % 1024) + 1) / 2) << 29;
    return b2d((u64)in);
}
double rt_frsqrte(double val) {
    s64 in = (s64)d2b(val); s64 man = in & ((1LL << 52) - 1); s64 sign = in & (s64)(1ULL << 63); s64 ex = in & (0x7ffLL << 52);
    if (man == 0 && ex == 0) return sign ? -INFINITY : INFINITY;
    if (ex == (0x7ffLL << 52)) { if (man == 0) return sign ? NAN : 0.0; return b2d(d2b(val) | (1ull << 51)); }
    if (sign) return NAN;
    if (!ex) { do { ex -= 1LL << 52; man <<= 1; } while (!(man & (1LL << 52))); man &= (1LL << 52) - 1; ex += 1LL << 52; }
    s64 lsb = ex & (1LL << 52);
    ex = ((0x3ffLL << 52) - ((ex - (0x3feLL << 52)) / 2)) & (0x7ffLL << 52);
    in = sign | ex;
    int i = (int)((lsb | man) >> 37); const BD* e = &rsq_t[i / 2048];
    in |= (s64)(e->base + e->dec * (i % 2048)) << 26;
    return b2d((u64)in);
}

/* ------------------------------------------------- paired-single memory */
static float dequant_scale(u32 s) { s &= 63; return s < 32 ? 1.0f / (float)(1ull << s) : (float)(1ull << (64 - s)); }
static float quant_scale(u32 s)   { s &= 63; return s < 32 ? (float)(1ull << s) : 1.0f / (float)(1ull << (64 - s)); }
void rt_psq_ld(Ctx* c, u32 ea, int w, int i, int rd) {
    u32 g = c->gqr[i]; u32 type = (g >> 16) & 7, sc = (g >> 24) & 63; float ds = dequant_scale(sc);
    double a, b = 1.0;
    switch (type) {
    case 0: a = ldf32(ea); if (!w) b = ldf32(ea + 4); break;
    case 4: a = (float)LD8(ea) * ds; if (!w) b = (float)LD8(ea + 1) * ds; break;
    case 6: a = (float)(s8)LD8(ea) * ds; if (!w) b = (float)(s8)LD8(ea + 1) * ds; break;
    case 5: a = (float)LD16(ea) * ds; if (!w) b = (float)LD16(ea + 2) * ds; break;
    case 7: a = (float)(s16)LD16(ea) * ds; if (!w) b = (float)(s16)LD16(ea + 2) * ds; break;
    default: a = 0; b = 1.0; break;
    }
    c->f[rd] = a; c->p1[rd] = b;
}
static float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
void rt_psq_st(Ctx* c, u32 ea, int w, int i, int rs) {
    u32 g = c->gqr[i]; u32 type = g & 7, sc = (g >> 8) & 63; float qs = quant_scale(sc);
    double a = c->f[rs], b = c->p1[rs];
    { static int dbg = -1, n; if (dbg < 0) dbg = getenv("GC2PC_PSQDBG") != NULL; if (dbg && n < 30 && type >= 4) { n++; fprintf(stderr, "[psq] st gqr%d=%08x type %u scale %u  %g %g w=%d -> %08x\n", i, g, type, sc, a, b, w, ea); } }
    switch (type) {
    case 0: stf32H(ea, a); if (!w) stf32H(ea + 4, b); break;
    case 4: ST8H(ea, (u8)clampf((float)a * qs, 0.f, 255.f)); if (!w) ST8H(ea + 1, (u8)clampf((float)b * qs, 0.f, 255.f)); break;
    case 6: ST8H(ea, (u8)(s8)clampf((float)a * qs, -128.f, 127.f)); if (!w) ST8H(ea + 1, (u8)(s8)clampf((float)b * qs, -128.f, 127.f)); break;
    case 5: ST16H(ea, (u16)clampf((float)a * qs, 0.f, 65535.f)); if (!w) ST16H(ea + 2, (u16)clampf((float)b * qs, 0.f, 65535.f)); break;
    case 7: ST16H(ea, (u16)(s16)clampf((float)a * qs, -32768.f, 32767.f)); if (!w) ST16H(ea + 2, (u16)(s16)clampf((float)b * qs, -32768.f, 32767.f)); break;
    default: break;
    }
}

/* GC2PC_FPTRAP builds: the first 40 distinct instructions that put a NaN into a floating-point register */
void rt_fptrap(u32 addr, double v0, double v1) {
    static u32 seen[40]; static int n;
    for (int i = 0; i < n; i++) if (seen[i] == addr) return;
    if (n >= 40) return;
    seen[n++] = addr; char b[96];
    fprintf(stderr, "[fptrap] NaN at %s (ps0 %g ps1 %g)\n", rt_describe(addr, b, sizeof b), v0, v1);
}

/* setjmp/longjmp for translated code (see RT_SETJMP_CALL in rt.h): one host jmp_buf per guest jmp_buf address */
#define RTJ_MAX 256
static RtJmp g_rtj[RTJ_MAX];
RtJmp* rt_jmp_slot(u32 buf) {
    int free_i = -1;
    for (int i = 0; i < RTJ_MAX; i++) { if (g_rtj[i].used && g_rtj[i].buf == buf) return &g_rtj[i]; if (!g_rtj[i].used && free_i < 0) free_i = i; }
    if (free_i < 0) { static int w; if (!w++) fprintf(stderr, "[setjmp] more than %d jump buffers in use; reusing\n", RTJ_MAX); free_i = (int)(buf >> 5) % RTJ_MAX; }
    g_rtj[free_i].used = 1; g_rtj[free_i].buf = buf; return &g_rtj[free_i];
}
/* T99z46 gc2pc_jmptask (Mario Party 5 crashed on its first game task: Windows "bad stack" in longjmp).  Hudson's process
 * system runs every game task on its own stack and switches between them with setjmp/longjmp, which the converter names
 * as the C library's by their shape.  The host longjmp then went back into a C frame that had already returned (or that
 * lives on another host thread); Windows refuses that.  Now a longjmp goes back with the host longjmp only into a setjmp
 * whose frame is still alive on this host thread with the same guest stack (ordinary C use); anything else is a task
 * switch: the task owning the target stack (each guest stack has its own host thread, runtime/hle/thread.c
 * rt_jmp_task) continues at its setjmp, or starts there if it is new.  GC2PC_NO_JMPTASK=1: always the host longjmp, as before. */
#ifdef _MSC_VER
static __declspec(thread) char g_jmp_th;   /* its address names the host thread */
#else
static _Thread_local char g_jmp_th;
#endif

RtJmp* rt_jmp_slot_c(Ctx* c, char* hsp) { RtJmp* s = rt_jmp_slot(c->r[3]); s->sp = c->r[1]; s->th = &g_jmp_th; s->hsp = hsp; return s; }
static RtJmp* jmp_live(Ctx* c, u32 buf, const char* here) {
    for (int i = 0; i < RTJ_MAX; i++) if (g_rtj[i].used && g_rtj[i].buf == buf)
        return (g_rtj[i].th == &g_jmp_th && here < g_rtj[i].hsp && g_rtj[i].sp == c->r[1]) ? &g_rtj[i] : NULL;
    return NULL;
}
int rt_jmp_resume(Ctx* c, u32 buf) { char here; RtJmp* s = jmp_live(c, buf, &here); if (s) longjmp(s->jb, 1); return 0; }
void rt_jmp_task(Ctx* c, u32 sp0, u32 buf);   /* runtime/hle/thread.c */
void rt_longjmp_sp(Ctx* c, u32 buf, u32 sp0) {
    static int off = -1; if (off < 0) off = getenv("GC2PC_NO_JMPTASK") != NULL;
    char here;
    if (off || jmp_live(c, buf, &here)) { rt_longjmp(c, buf); return; }
    { static unsigned n; if (n++ < 1) fprintf(stderr, "[setjmp] T99z46: a longjmp to another stack (%08x -> %08x) switches game tasks\n", sp0, c->r[1]); }
    rt_jmp_task(c, sp0, buf);
}
void rt_longjmp(Ctx* c, u32 buf) {
    (void)c;
    for (int i = 0; i < RTJ_MAX; i++) if (g_rtj[i].used && g_rtj[i].buf == buf) longjmp(g_rtj[i].jb, 1);
    static int w; if (w++ < 5) fprintf(stderr, "[setjmp] longjmp to a buffer (0x%08x) no setjmp call filled; returning instead\n", buf);
}

/* ------------------------------------------------------------- T99z17 gc2pc_programs: program switch
 * A disc that starts another program (The Legend of Zelda: Collector's Edition's games in .tgc files) does it the SDK way: the
 * running program reads a loader to 0x81300000, writes the new program's disc offset to 0x812ffff8 and jumps to the loader, which
 * loads that program over it and starts it.  The converter translated every such program into this exe (tools/programs.py).  When
 * control goes to 0x812xxxxx-0x813xxxxx while 0x812ffff8 holds the disc offset of one of them, the runtime switches in place: the
 * main guest thread unwinds to rt_run (longjmp), every guest thread, alarm, queued callback and HLE callback of the old program is
 * dropped as a console reset does, the new program's memory image is loaded (the rest of RAM keeps what the old program left, as
 * on the console), the disc is read from that program's folder, and its entry runs with its own translated code.  OSResetSystem in
 * an inner program comes back to the disc's own program the same way.  GC2PC_NO_PROGSW=1: off (the jump runs as before). */
#include <setjmp.h>
static jmp_buf g_psw_jb; static int g_psw_armed; static volatile int g_psw_to = -1; static char g_psw_root0[1024];
static int psw_off(void) { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_PROGSW") != NULL; return off; }
int hle_thread_index(void); void hle_thread_exit_to_main(void);
static void psw_jump(void) { longjmp(g_psw_jb, 1); }
static void psw_go(int k) {
    if (!g_psw_root0[0]) { extern const char* dvdfs_root(void); snprintf(g_psw_root0, sizeof g_psw_root0, "%s", dvdfs_root()); }
    g_psw_to = k;
    if (hle_thread_index() == 0) {
        /* T99z75: the N64 game of an N64 emulator program runs on fibers (runtime/n64/n64rt.c): the switch goes on on the thread's own stack */
        extern void n64_leave_fibers(void (*then)(void)); n64_leave_fibers(psw_jump);
        longjmp(g_psw_jb, 1);
    }
    fprintf(stderr, "[prog] T99z17: thread %d started the switch: the main thread carries it out\n", hle_thread_index());
    hle_thread_exit_to_main();   /* the main thread takes the CPU and sees g_psw_to (rt_prog_main_turn) */
}
void rt_prog_main_turn(void) { if (g_psw_to >= 0 && g_psw_armed) longjmp(g_psw_jb, 1); }
/* T99z19 gc2pc_dolprog: the last inner program whose DOL the running program opened or read (Call of Duty 2 opens prologue.dol, reads
 * it and jumps to its loader at 0x81300000 without leaving the DOL's disc offset below the loader).  -1: none. */
static int g_psw_last_open = -1;
void rt_prog_note_open(u32 disc_off) {
    if (g_programs_n < 2 || psw_off() || !disc_off) return;
    for (int k = 0; k < g_programs_n; k++) if (g_programs[k] != g_cur_prog && g_programs[k]->dol_off == disc_off && g_psw_last_open != k) {
        g_psw_last_open = k; fprintf(stderr, "[prog] T99z19: the program opened the DOL of program %d (%s, disc offset %08x)\n", k, g_programs[k]->name, disc_off); }
}
void rt_prog_launch_check(u32 target) {
    if (!g_psw_armed || g_programs_n < 2 || psw_off()) return;
    /* the launcher leaves the new program's disc offset just below its loader (Collector's Edition: 0x812fcff8 for the loader at
     * 0x81300000); the 64 KB below the target are searched for the disc offset of one of this exe's programs */
    const u32 lo = (target & ~3u) - 0x10000u;
    for (u32 a = (target & ~3u) - 4u; a >= lo; a -= 4u) {
        const u32 w = LD32(a); if (w < 0x8000u) continue;
        for (int k = 0; k < g_programs_n; k++) {
            if (g_programs[k] == g_cur_prog || !g_programs[k]->dol_off || g_programs[k]->dol_off != w) continue;
            fprintf(stderr, "[prog] T99z17: the program jumps to its loader (%08x) with disc offset %08x (at %08x) = program %d (%s): switching to it\n", target, w, a, k, g_programs[k]->name);
            psw_go(k);
        }
    }
    /* T99z19 gc2pc_dolprog: no disc offset below the loader, but the program has just opened or read an inner program's DOL: that one.
     * Only for the loader's own start (a 64 KB-aligned address in 0x81200000-0x813fffff, as the SDK's loaders are placed).
     * GC2PC_NO_DOLPROG=1: off. */
    { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_DOLPROG") != NULL;
      if (!off && g_psw_last_open >= 0 && g_psw_last_open < g_programs_n && g_programs[g_psw_last_open] != g_cur_prog && (target & 0xffffu) == 0) {
          const int k = g_psw_last_open; g_psw_last_open = -1;
          fprintf(stderr, "[prog] T99z19: the program jumps to its loader (%08x) right after opening the DOL of program %d (%s): switching to it\n", target, k, g_programs[k]->name);
          psw_go(k); } }
    { static unsigned nl; if (nl < 3 && (target & 0xfffffu) == 0) { nl++; fprintf(stderr, "[prog] T99z17: control at %08x with no inner program's disc offset below it: runs on as before\n", target); } }
}
int rt_prog_reset_to_first(Ctx* c) {   /* OSResetSystem: an inner program goes back to program 0 */
    (void)c;
    if (!g_psw_armed || g_cur_prog == g_programs[0] || psw_off()) return 0;
    fprintf(stderr, "[prog] T99z17: program %d (%s) reset the system: back to the disc's own program\n", g_cur_prog->k, g_cur_prog->name);
    psw_go(0); return 0;
}
void hle_thread_prog_reset(void); void hle_os_prog_reset(void); void hle_vi_dvd_prog_reset(const char* root); void hle_audio_prog_reset(void);
void hle_extra_prog_reset(void); void hle_gx_prog_reset(void); void hle_init_lowmem(Ctx* c);
static u32 psw_apply(Ctx* c, int k) {
    const GcProgram* np = g_programs[k];
    char root[1200];
    if (k == 0) snprintf(root, sizeof root, "%s", g_psw_root0);
    else {   /* <the disc's folder>/gc2pc_programs/<name>/files, next to the disc the exe reads; the converter's path otherwise */
        char gd[1024]; snprintf(gd, sizeof gd, "%s", g_psw_root0); size_t n = strlen(gd);
        while (n && (gd[n - 1] == '/' || gd[n - 1] == '\\')) gd[--n] = 0;
        if (n >= 6 && (!strcmp(gd + n - 6, "/files") || !strcmp(gd + n - 6, "\\files"))) gd[n - 6] = 0;
        snprintf(root, sizeof root, "%s/gc2pc_programs/%s/files", gd, np->name);
        { char probe[1300]; snprintf(probe, sizeof probe, "%s/../sys/fst.bin", root);   /* the unpacked disc is there (stat is POSIX-only here) */
          FILE* pf = fopen(probe, "rb"); if (pf) fclose(pf);
          else if (!np->game_dir || !np->game_dir[0]) snprintf(root, sizeof root, "%s", g_psw_root0);   /* T99z19: a plain DOL on this disc reads this disc */
          else snprintf(root, sizeof root, "%s/files", np->game_dir); }
    }
    hle_thread_prog_reset(); hle_os_prog_reset(); hle_audio_prog_reset(); hle_extra_prog_reset(); hle_gx_prog_reset();
    g_psw_last_open = -1;   /* T99z19 */
    g_cur_prog = np; g_rt_rel_hi = g_rel_hi;
    memset(g_a2m_rt, 0, sizeof g_a2m_rt); memset(g_ovl_rt, 0, sizeof g_ovl_rt); g_ovl_rt_any = 0; g_ovl_nwin = 0; g_ndseg = 0; g_ncp = 0; free(g_pristine); g_pristine = NULL;
    u32 entry = 0; char img[1200];
    if (k == 0) snprintf(img, sizeof img, "%s", g_psw_img0);
    else { snprintf(img, sizeof img, "%s", g_psw_img0); char* sl = strrchr(img, '/'); char* bs = strrchr(img, '\\'); if (bs > sl) sl = bs;
           if (sl) snprintf(sl + 1, sizeof img - (size_t)(sl + 1 - img), "%s", np->image); else snprintf(img, sizeof img, "%s", np->image); }
    if (!rt_load_image(img, &entry)) { fprintf(stderr, "[prog] T99z17: cannot load %s for program %d: stopping\n", img, k); exit(1); }
    hle_vi_dvd_prog_reset(root);
    memset(c, 0, sizeof *c); hle_init_lowmem(c);
    fprintf(stderr, "[prog] T99z17: now running program %d (%s, game %.6s): image %s, files %s, entry %08x\n", k, np->name, g_game_id, img, root, entry);
    return entry;
}
void rt_run(Ctx* c, u32 entry) {   /* main: the program's entry, and the next program's after a switch */
    static volatile u32 e; e = entry;
    if (setjmp(g_psw_jb)) { int k = g_psw_to; g_psw_to = -1; e = psw_apply(c, k); }
    g_psw_armed = 1;
    rt_call(c, e);
}
