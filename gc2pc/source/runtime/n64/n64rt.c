/* gc2pc N64 support (T99z75): runs an N64 game's translated code (tools/n64/) on Nintendo's N64 emulator for GameCube.
 *
 * The emulator's cpuExecute normally translates N64 code to PowerPC while the game runs and jumps into it; gc2pc can't run
 * code made at run time.  Here cpuExecute instead runs the N64 code the converter translated to C.  Everything else is the
 * emulator's own code, translated like any GameCube code and called from here:
 *  - memory other than RDRAM goes through its device table (cpu->apDevice / aiDevice);
 *  - its cpuExecuteUpdate (timer, interrupts, video retrace, RSP) runs at safe points (function starts, loop heads);
 *  - its library replacements (it patches some N64 library functions with an opcode of its own) are called where it put them;
 *  - its exception entry (cpuException, its __osException) and thread dispatch (__osDispatchThread, ERET) decide what runs next.
 * N64 threads: each runs on a fiber of its own, found again by the pc and stack it stopped at.
 * GC2PC_NO_N64=1 at conversion turns the whole path off. */
#include "rt.h"
#include "n64/n64.h"
#include <stdio.h>
#include <stdlib.h>
#include <setjmp.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <ucontext.h>
#endif

void rt_call(Ctx* c, u32 addr);
u32 rt_mftb_lo(void);
void rt_backedge_poll(Ctx* c);

static inline n32 B32(const void* p) { n32 v; memcpy(&v, p, 4); return NB32(v); }
static inline n32 gld32(n32 a) { return LD32(a); }
static inline void gst32(n32 a, n32 v) { ST32(a, v); }

unsigned n64_gen;
static int g_tr = -1;
static struct {
    Ctx* ppc; const N64Desc* desc; N64 n; n32 cpu_ga, lib_ga, sys_ga;
    int quit; n32 scratch; jmp_buf quit_jb; void (*leave)(void);
} g;

/* ---------------------------------------------------------------- calling the emulator (translated GameCube code) */
static n32 gcall(n32 fn, n32 a0, n32 a1, n32 a2, n32 a3) {
    Ctx* c = g.ppc; u32 r1 = c->r[1], lr = c->lr;
    c->r[1] = r1 - 0x80; ST32(c->r[1], r1);   /* a frame of our own: 0x10..0x7f of it is scratch (g.scratch) */
    g.scratch = r1 - 0x80 + 0x20;
    c->r[3] = a0; c->r[4] = a1; c->r[5] = a2; c->r[6] = a3;
    rt_call(c, fn);
    n32 r = c->r[3]; c->r[1] = r1; c->lr = lr; return r;
}
/* the scratch words are only valid between setting g.scratch (gcall's frame) and the next call: compute it the same way */
static n32 scr(void) { return g.ppc->r[1] - 0x80 + 0x20; }

static inline n32 mode(N64* c) { return B32(c->cpu + NC_MODE); }
static inline void setmode(N64* c, n32 m) { m = NB32(m); memcpy(c->cpu + NC_MODE, &m, 4); }
static inline void put32(N64* c, int off, n32 v) { v = NB32(v); memcpy(c->cpu + off, &v, 4); }
static inline n32 get32(N64* c, int off) { return B32(c->cpu + off); }

static void report(const char* what, n32 pc) {
    fprintf(stderr, "[n64] %s at %08x (ra %08x sp %08x)\n", what, pc, RL(&g.n, 31), RL(&g.n, 29));
}

/* ---------------------------------------------------------------- memory through the device table */
static n32 device(N64* c, n32 a) { n8 i = c->cpu[NC_AIDEV + (a >> 16)]; return B32(c->cpu + NC_APDEV + i * 4); }
n32 n64_slow_r(N64* c, n32 a, int size, n32 pc) {
    n32 dev = device(c, a); if (!dev) { report("read from an unmapped address", pc); return 0; }
    n32 obj = gld32(dev + 4), off = gld32(dev + 8);
    n32 fn = gld32(dev + (size == 1 ? 0x0C : size == 2 ? 0x10 : 0x14));
    n32 s = scr(); gst32(s, 0);
    put32(c, NC_PC, pc);
    gcall(fn, obj, a + off, s, 0);
    if (size == 1) return LD8(s);
    if (size == 2) return LD16(s);
    return LD32(s);
}
n64u n64_slow_r64(N64* c, n32 a, n32 pc) {
    n32 dev = device(c, a); if (!dev) { report("read from an unmapped address", pc); return 0; }
    n32 obj = gld32(dev + 4), off = gld32(dev + 8), fn = gld32(dev + 0x18);
    n32 s = scr(); gst32(s, 0); gst32(s + 4, 0);
    put32(c, NC_PC, pc);
    gcall(fn, obj, a + off, s, 0);
    return ((n64u)LD32(s) << 32) | LD32(s + 4);
}
static void exc_check(N64* c, n32 resume);
void n64_slow_w(N64* c, n32 a, int size, n32 v, n32 pc) {
    if (size == 1 && (a & 0xFFFF0000u) == 0x81000000u && g.desc->g_savedisp) {
        /* the GameCube release of the N64 game signals the emulator with a byte stored to 0x81000000 (its interpreter acts on it):
         * 0 starts the streamed music, 1 reloads part of the ROM, 0x10-0x1a the memory card messages */
        static unsigned nl; if (nl++ < 16) fprintf(stderr, "[n64] signal %02x to the emulator at %08x\n", v & 0xFF, pc);
        v &= 0xFF;
        if (v == 0 && g.desc->g_playmovie) gcall(g.desc->g_playmovie, 0, 0, 0, 0);
        else if (v == 1 && g.desc->g_romreload) gcall(g.desc->g_romreload, g.cpu_ga, 0, 0, 0);
        else if (v >= 0x10 && v <= 0x1A) ST32(g.desc->g_savedisp, v);
        return;
    }
    n32 dev = device(c, a); if (!dev) { report("write to an unmapped address", pc); return; }
    n32 obj = gld32(dev + 4), off = gld32(dev + 8);
    n32 fn = gld32(dev + (size == 1 ? 0x1C : size == 2 ? 0x20 : 0x24));
    n32 s = scr();
    if (size == 1) ST8(s, (u8)v); else if (size == 2) ST16(s, (u16)v); else ST32(s, v);
    put32(c, NC_PC, pc + 4); put32(c, NC_WAITPC, 0xFFFFFFFFu);
    gcall(fn, obj, a + off, s, 0);
    exc_check(c, pc + 4);
}
void n64_slow_w64(N64* c, n32 a, n64u v, n32 pc) {
    n32 dev = device(c, a); if (!dev) { report("write to an unmapped address", pc); return; }
    n32 obj = gld32(dev + 4), off = gld32(dev + 8), fn = gld32(dev + 0x28);
    n32 s = scr(); ST32(s, (n32)(v >> 32)); ST32(s + 4, (n32)v);
    put32(c, NC_PC, pc + 4); put32(c, NC_WAITPC, 0xFFFFFFFFu);
    gcall(fn, obj, a + off, s, 0);
    exc_check(c, pc + 4);
}

/* ---------------------------------------------------------------- fibers: one per N64 thread */
typedef struct Fib {
#if defined(_WIN32)
    void* h;
#else
    ucontext_t uc; void* stack;
#endif
    n32 kpc, ksp; int susp, dead; n32 start;
} Fib;
#define MAXFIB 64
static Fib g_fib[MAXFIB]; static int g_nfib; static Fib* g_cur; static unsigned g_nswitch, g_nlib;
static void run_thread(n32 pc);
#if defined(_WIN32)
static void WINAPI fib_main(void* p) { Fib* f = (Fib*)p; run_thread(f->start); f->dead = 1; for (;;) SwitchToFiber(g_fib[0].h); }
#else
static void fib_main(int lo, int hi) { Fib* f = (Fib*)(((uintptr_t)(unsigned)hi << 32) | (unsigned)lo); run_thread(f->start); f->dead = 1; setcontext(&g_fib[0].uc); }
#endif
static void fib_switch(Fib* to) {
    Fib* from = g_cur; if (to == from) return;
    g_cur = to;
#if defined(_WIN32)
    SwitchToFiber(to->h);
#else
    swapcontext(&from->uc, &to->uc);
#endif
}
static Fib* fib_new(n32 start) {
    Fib* f = 0;
    for (int i = 1; i < g_nfib; i++) if (g_fib[i].dead) { f = &g_fib[i]; break; }   /* a finished thread's slot (its stack is reused) */
    if (!f) { if (g_nfib >= MAXFIB) { fprintf(stderr, "[n64] too many N64 threads\n"); abort(); } f = &g_fib[g_nfib++]; memset(f, 0, sizeof *f); }
    f->start = start; f->susp = 0; f->dead = 0;
#if defined(_WIN32)
    if (f->h) DeleteFiber(f->h);
    f->h = CreateFiberEx(256 * 1024, 16 * 1024 * 1024, 0, fib_main, f);
    if (!f->h) { fprintf(stderr, "[n64] CreateFiber failed\n"); abort(); }
#else
    if (!f->stack) f->stack = malloc(16 * 1024 * 1024);
    getcontext(&f->uc); f->uc.uc_stack.ss_sp = f->stack; f->uc.uc_stack.ss_size = 16 * 1024 * 1024; f->uc.uc_link = 0;
    uintptr_t p = (uintptr_t)f;
    makecontext(&f->uc, (void (*)(void))fib_main, 2, (int)(unsigned)(p & 0xffffffffu), (int)(unsigned)(p >> 32));
#endif
    return f;
}
/* the emulator's dispatch picked the thread that resumes at (pc, sp): continue it, or start it */
static void switch_thread(N64* c, n32 my_pc, n32 my_sp) {
    n32 npc = get32(c, NC_PC), nsp = RL(c, 29);
    if (npc == my_pc && nsp == my_sp) return;
    Fib* me = g_cur; me->kpc = my_pc; me->ksp = my_sp; me->susp = 1; g_nswitch++;
    { static int tr = -1; static unsigned nt; if (tr < 0) tr = getenv("GC2PC_N64TRACE") != 0; if (tr && nt++ < 400) fprintf(stderr, "[n64] switch: fiber %d stops at %08x/%08x, next %08x/%08x\n", (int)(me - g_fib), my_pc, my_sp, npc, nsp); }
    Fib* to = 0;
    for (int i = 0; i < g_nfib; i++) if (g_fib[i].susp && !g_fib[i].dead && g_fib[i].kpc == npc && g_fib[i].ksp == nsp && &g_fib[i] != me) { to = &g_fib[i]; break; }
    if (!to) {
        static unsigned nl; if (nl++ < 24) fprintf(stderr, "[n64] N64 thread starts at %08x (stack %08x)\n", npc, nsp);
        to = fib_new(npc);
    }
    to->susp = 0;
    fib_switch(to);
    /* back here: the emulator dispatched this thread again (registers already loaded) */
    me->susp = 0;
    if (g.leave && g_cur == &g_fib[0]) { void (*f)(void) = g.leave; g.leave = 0; for (int i = 1; i < g_nfib; i++) g_fib[i].dead = 1; f(); }
    if (g.quit && g_cur == &g_fib[0]) longjmp(g.quit_jb, 1);
}
/* the GameCube side leaves the emulator for good (a program switch, rt.c psw_go): it must go on on the thread's own stack, so an
 * N64 thread's fiber hands over to the first one (cpuExecute's stack), which then runs `then` */
void n64_leave_fibers(void (*then)(void)) {
    if (!g_cur || g_cur == &g_fib[0] || g_fib[0].dead) return;
    g.leave = then; g_fib[0].susp = 0; fib_switch(&g_fib[0]);
}

/* ---------------------------------------------------------------- exceptions and the emulator's update */
static void run_at(N64* c, n32 pc);
static void take_exception(N64* c, n32 resume, n32 sp) {
    n32 npc = get32(c, NC_PC);
    jmp_buf jb; void* ojb = c->exc_jb; int oin = c->in_exc;
    c->exc_jb = &jb; c->in_exc = 1;
    if (!setjmp(jb)) {
        run_at(c, npc);
        report("the N64 exception handler returned without ERET", npc);
    }
    c->exc_jb = ojb; c->in_exc = oin;
    switch_thread(c, resume, sp);
}
/* after an emulator call that may have taken an exception.  The emulator's own __osException (its library) handles the
 * exception completely and ends with its thread dispatch: the pc is then where the chosen thread goes on.  Only when it has
 * not found the N64 OS yet does the pc stay at an exception vector, and the game's own handler runs. */
static void after_exc(N64* c, n32 resume, n32 sp) {
    n32 npc = get32(c, NC_PC);
    if (npc == resume || c->in_exc) return;
    setmode(c, mode(c) & ~4u);
    if ((npc & 0xDFFFFFFFu) == 0x80000180u || (npc & 0xDFFFFFFFu) == 0x80000000u || (npc & 0xDFFFFFFFu) == 0x80000080u) take_exception(c, resume, sp);
    else switch_thread(c, resume, sp);
}
static void exc_check(N64* c, n32 resume) { after_exc(c, resume, RL(c, 29)); }
static inline n32 ram32(N64* c, n32 a);
static n32 g_last_update;
static void update(N64* c, n32 pc) {
    put32(c, NC_PC, pc); put32(c, NC_WAITPC, 0xFFFFFFFFu);
    setmode(c, mode(c) | 8);
    n32 t = rt_mftb_lo();
    n32 s = scr();
    gcall(g.desc->g_update, g.cpu_ga, s, t + 1, 0);
    put32(c, NC_TICKLAST, rt_mftb_lo());
    put32(c, NC_WAITPC, 0xFFFFFFFFu);
}
void n64_safepoint(N64* c, n32 pc) {
    c->budget = 2000;
    if (g.quit) return;
    rt_backedge_poll(g.ppc);
    if (g_tr) {   /* GC2PC_N64TRACE: a status line every 2 s */
        static n32 last; static unsigned nsp; nsp++;
        n32 now = rt_mftb_lo();
        if (now - last > 81000000u) { last = now;
            fprintf(stderr, "[n64] status: pc %08x safepoints %u retrace %u/%u mode %08x status %08x cause %08x count %08x compare %08x fiber %d\n", pc, nsp,
                    get32(c, NC_RETRACE), get32(c, NC_RETRACEUSED), mode(c), get32(c, NC_CP0 + 12 * 8 + 4), get32(c, NC_CP0 + 13 * 8 + 4),
                    get32(c, NC_CP0 + 9 * 8 + 4), get32(c, NC_CP0 + 11 * 8 + 4), (int)(g_cur - g_fib));
            fprintf(stderr, "[n64]   bException %u pending", gld32(g.sys_ga + 8));
            for (int i = 0; i < 16; i++) fprintf(stderr, " %u", LD8(g.sys_ga + 0x74 + i));
            fprintf(stderr, " MI intr %08x mask %08x SP status %08x DP status %08x\n", n64_slow_r(c, 0xA4300008u, 4, pc), n64_slow_r(c, 0xA430000Cu, 4, pc), n64_slow_r(c, 0xA4040010u, 4, pc), n64_slow_r(c, 0xA410000Cu, 4, pc));
            fprintf(stderr, "[n64]   switches %u library calls %u; threads:", g_nswitch, g_nlib);
            for (int i = 0; i < g_nfib; i++) fprintf(stderr, " %d:%s%08x/%08x[q %08x from %08x]", i, g_fib[i].dead ? "dead " : g_fib[i].susp ? "" : "run ", g_fib[i].kpc, g_fib[i].ksp,
                                                     ram32(c, g_fib[i].ksp + 0x28), ram32(c, g_fib[i].ksp + 0x1c));
            fprintf(stderr, "\n"); }
    }
    n32 sp = RL(c, 29);
    update(c, pc);
    after_exc(c, pc, sp);
}
void n64_idle(N64* c, n32 pc) {
    if (!gcall(g.desc->g_testreset, 0, 0, 0, 1)) {   /* the emulator asks to stop (reset): back to cpuExecute's caller */
        g.quit = 1;
        if (g_cur == &g_fib[0]) longjmp(g.quit_jb, 1);
        g_fib[0].susp = 0; fib_switch(&g_fib[0]); return;
    }
    setmode(c, mode(c) | 0x80);
    c->budget = 0; n64_safepoint(c, pc);
}

/* ---------------------------------------------------------------- the emulator's per-function work and library calls */
void n64_first(N64* c, n32 pc) {
    n32 s = scr(); gst32(s, 0);
    gcall(g.desc->g_findfunc, g.cpu_ga, pc, s, 0);
    n32 f = LD32(scr());
    if (f && !LD32(f + 4)) {   /* not translated by the emulator: let it check for library functions it replaces */
        gcall(g.desc->g_libtest, g.lib_ga, f, 0, 0);
        ST32(f + 0x28, 0);     /* timeToLive 0: its tree never frees it */
    }
}
int n64_libcall(N64* c, n32 pc, n32 w) {
    n32 ra = RL(c, 31), sp = RL(c, 29);
    put32(c, NC_RETLAST, ra); g_nlib++;
    setmode(c, mode(c) & ~4u);
    put32(c, NC_PC, pc + 4); put32(c, NC_WAITPC, 0xFFFFFFFFu);
    if (g_tr > 0) { static unsigned n; if (n++ < 300) fprintf(stderr, "[n64] library call %d at %08x (ra %08x, in exception %d)\n", (int)(int16_t)(w & 0xFFFF), pc, ra, c->in_exc); }
    gcall(g.desc->g_libcall, g.lib_ga, g.cpu_ga, (n32)(int32_t)(int16_t)(w & 0xFFFF), 0);
    if (mode(c) & 4) {   /* it switched threads (its __osDispatchThread ends with ERET) */
        setmode(c, mode(c) & ~4u);
        if (c->in_exc) longjmp(*(jmp_buf*)c->exc_jb, 1);
        switch_thread(c, ra, sp);
        return 1;
    }
    n32 nw; memcpy(&nw, c->ram + N64_RAMOFF(c, pc + 4), 4); nw = NB32(nw);
    return nw == 0x03E00008u ? 1 : 2;
}
void n64_eret(N64* c, n32 pc) {
    gcall(g.desc->g_eret, g.cpu_ga, 0, 0, 0);
    setmode(c, mode(c) & ~4u);
    if (c->in_exc) longjmp(*(jmp_buf*)c->exc_jb, 1);
    report("ERET outside the exception handler", pc);
    switch_thread(c, 0, 0);
}

/* ---------------------------------------------------------------- CP0 */
n64u n64_dmfc0(N64* c, int r) {
    n32 s = scr(); gst32(s, 0); gst32(s + 4, 0);
    gcall(g.desc->g_getcp0, g.cpu_ga, (n32)r, s, 0);
    return ((n64u)LD32(scr()) << 32) | LD32(scr() + 4);
}
n32 n64_mfc0(N64* c, int r) { return (n32)n64_dmfc0(c, r); }
void n64_mtc0(N64* c, int r, n64u v, n32 pc) {
    put32(c, NC_PC, pc + 4); put32(c, NC_WAITPC, 0xFFFFFFFFu);
    gcall(g.desc->g_setcp0, g.cpu_ga, (n32)r, (n32)(v >> 32), (n32)v);
    exc_check(c, pc + 4);
}
void n64_cop0op(N64* c, n32 op, n32 pc) {
    if ((op & 63) == 2 && g.desc->g_settlb) {   /* tlbwi: the emulator maps the entry (its cpuSetTLB) */
        gcall(g.desc->g_settlb, g.cpu_ga, get32(c, NC_CP0 + 4) & 0x3F, 0, 0);
        return;
    }
    if ((op & 63) == 8) {   /* tlbp: as the emulator's own interpreter does it */
        n32 hi = get32(c, NC_CP0 + 10 * 8 + 4), idx = get32(c, NC_CP0 + 4) | 0x80000000u;
        for (int i = 0; i < 48; i++) {
            n8* e = c->cpu + 0x240 + i * 40;
            if ((B32(e + 4) & 2) && B32(e + 16) == get32(c, NC_CP0 + 10 * 8) && B32(e + 20) == hi) { idx = (n32)i; break; }
        }
        put32(c, NC_CP0 + 4, idx); put32(c, NC_CP0, 0);
        return;
    }
    if ((op & 63) == 1) return;   /* tlbr: the emulator ignores it too */
    static unsigned n; if (n++ < 8) fprintf(stderr, "[n64] CP0 operation %08x at %08x ignored\n", op, pc);
}
void n64_trap(N64* c, n32 op, n32 pc) {
    static unsigned n; if (n++ < 16) fprintf(stderr, "[n64] instruction %08x at %08x not translated (ra %08x)\n", op, pc, RL(c, 31));
}
void n64_cache(N64* c, n32 op, n32 a) { (void)c; (void)op; (void)a; }

/* ---------------------------------------------------------------- finding the code for an address */
typedef struct { n32 base, end, d; const N64Ovl* o; } Inst;
static Inst g_inst[96]; static int g_ninst;
static N64Fn find_fun(const N64Fun* t, n32 n, n32 a) {
    n32 lo = 0, hi = n;
    while (lo < hi) { n32 m = (lo + hi) >> 1; if (t[m].a < a) lo = m + 1; else hi = m; }
    return (lo < n && t[lo].a == a) ? t[lo].f : 0;
}
static inline n32 ram32(N64* c, n32 a) { n32 o = N64_RAMOFF(c, a); if (o + 4 > c->ramsize) return 0xFFFFFFFFu; n32 v; memcpy(&v, c->ram + o, 4); return NB32(v); }
static int ovl_matches(N64* c, const N64Ovl* o, n32 base, n32 from, n32 n) {
    for (n32 i = from; i < from + n && i < o->text_size / 4; i++) {
        n32 m = o->rmask[i];
        if (m == 0xFFFFFFFFu) continue;
        if ((ram32(c, base + i * 4) & ~m) != (o->text[i] & ~m)) return 0;
    }
    return 1;
}
static N64Fn find_code(N64* c, n32 a, n32* d) {
    *d = 0;
    N64Fn f = find_fun(g.desc->fun, g.desc->nfun, a);
    if (f) return f;
    for (int i = 0; i < g_ninst; i++) {
        Inst* in = &g_inst[i];
        if (a < in->base || a >= in->end) continue;
        n32 off = a - in->base;
        if (ovl_matches(c, in->o, in->base, off / 4, 4) && ovl_matches(c, in->o, in->base, 0, 2)) {
            f = find_fun(in->o->fun, in->o->nfun, off);
            if (f) { *d = in->d; return f; }
            return 0;
        }
        *in = g_inst[--g_ninst]; i--;   /* something else is loaded there now */
    }
    /* which overlay is loaded here: try each function of each overlay as the one at `a`, then compare the whole code */
    for (n32 k = 0; k < g.desc->novl; k++) {
        const N64Ovl* o = g.desc->ovl[k];
        for (n32 j = 0; j < o->nfun; j++) {
            n32 base = a - o->fun[j].a;
            if (N64_RAMOFF(c, base) + o->text_size > c->ramsize) continue;
            if (!ovl_matches(c, o, base, o->fun[j].a / 4, 4)) continue;
            if (!ovl_matches(c, o, base, 0, o->text_size / 4)) continue;
            if (g_ninst == (int)(sizeof g_inst / sizeof g_inst[0])) g_ninst--;
            Inst* in = &g_inst[g_ninst++];
            in->base = base; in->end = base + o->text_size; in->o = o; in->d = base - o->vram;
            static unsigned nl; if (nl++ < 64) fprintf(stderr, "[n64] overlay %u (linked at %08x, %x bytes of code) is loaded at %08x\n", k, o->vram, o->text_size, base);
            *d = in->d; return o->fun[j].f;
        }
    }
    return 0;
}
/* a branch-only stub (the exception vectors the N64 OS copies to low memory): where it goes */
static n32 thunk(N64* c, n32 a) {
    n32 w0 = ram32(c, a), w1 = ram32(c, a + 4), w2 = ram32(c, a + 8);
    if ((w0 >> 26) == 2) return (a & 0xF0000000u) | ((w0 & 0x3FFFFFFu) << 2);
    if ((w0 >> 26) == 0x0F && (w1 >> 26) == 9 && ((w1 >> 21) & 31) == ((w0 >> 16) & 31) && (w2 & 0xFC1FFFFFu) == 0x00000008u) {
        int r = (w0 >> 16) & 31; if (((w2 >> 21) & 31) != (n32)((w1 >> 16) & 31) || ((w1 >> 16) & 31) != (n32)r) return 0;
        return ((w0 & 0xFFFF) << 16) + (n32)(int32_t)(int16_t)(w1 & 0xFFFF);
    }
    return 0;
}
static N64Fn resolve(N64* c, n32 a, n32* d) {
    for (int hop = 0; hop < 4; hop++) {
        N64Fn f = find_code(c, a, d);
        if (f) return f;
        n32 t = thunk(c, a);
        if (!t) break;
        a = t;
    }
    return 0;
}
static void no_code(N64* c, n32 a) {
    fprintf(stderr, "[n64] no translated N64 code at %08x (called from around %08x, fiber %d, in exception %d); words there: %08x %08x %08x %08x\n", a, RL(c, 31), (int)(g_cur - g_fib), c->in_exc,
            ram32(c, a), ram32(c, a + 4), ram32(c, a + 8), ram32(c, a + 12));
    fflush(stderr); abort();
}
static void movie_jump(N64* c) {   /* the GameCube release jumps to 0x81000000 to have the emulator play its movie (OoT: the credits) */
    fprintf(stderr, "[n64] the game jumps to 81000000: the emulator plays its movie\n");
    if (g.desc->g_playmovie) gcall(g.desc->g_playmovie, 0, 0, 0, 0);
    for (;;) n64_idle(c, 0x81000000u);
}
void n64_call(N64* c, n32 a) {
    if (N_UNLIKELY(a == 0x81000000u)) movie_jump(c);
    if (g_tr < 0) g_tr = getenv("GC2PC_N64TRACE") != 0;
    if (g_tr && c->in_exc) { static unsigned n; if (n++ < 200) fprintf(stderr, "[n64] (exception) call %08x ra %08x\n", a, RL(c, 31)); }
    n32 d; N64Fn f = resolve(c, a, &d); if (!f) no_code(c, a); f(c, d); }
void n64_jump(N64* c, n32 a) { n64_call(c, a); }
static void run_at(N64* c, n32 pc) { n64_call(c, pc); }
static void run_thread(n32 pc) {
    N64* c = &g.n;
    for (int n = 0; !g.quit; n++) {
        n64_call(c, pc);
        if (g.quit) break;
        { static int tr = -1; if (tr < 0) tr = getenv("GC2PC_N64TRACE") != 0; if (tr) fprintf(stderr, "[n64] fiber %d: the function at %08x returned to %08x\n", (int)(g_cur - g_fib), pc, RL(c, 31)); }
        pc = RL(c, 31);   /* the function returned (jr ra): go on where ra points (a thread's entry returns to the OS) */
        if (!pc) { report("an N64 thread returned to address 0", pc); break; }
    }
}

/* ---------------------------------------------------------------- cpuExecute */
void n64_cpu_execute(Ctx* pc, const N64Desc* const* descs, int nd, GuestFn orig) {
    (void)orig; g_tr = getenv("GC2PC_N64TRACE") != 0;
    g.ppc = pc; g.cpu_ga = pc->r[3]; g.quit = 0; g_ninst = 0; n64_gen++;
    for (int i = 1; i < g_nfib; i++) g_fib[i].dead = 1;   /* threads of an earlier start of the game */
    N64* c = &g.n; memset(c, 0, sizeof *c);
    c->cpu = MP(g.cpu_ga);
    /* RDRAM: the object behind the device of 0x80000000 */
    n32 dev = device(c, 0x80000000u), ram = dev ? gld32(dev + 4) : 0;
    c->ram = MP(gld32(ram + 4)); c->ramsize = gld32(ram + 8);
    g.sys_ga = get32(c, NC_PHOST); g.lib_ga = gld32(g.sys_ga + 0x24 + 13 * 4);
    n32 entry = get32(c, NC_PC);
    g.desc = 0;
    for (int i = 0; i < nd; i++) if (find_fun(descs[i]->fun, descs[i]->nfun, entry)) {
        /* the code at the entry in RDRAM must be the ROM's */
        g.desc = descs[i]; break;
    }
    fprintf(stderr, "[n64] T99z75: N64 code runs translated: %s, entry %08x, RDRAM %x bytes at %08x (Cpu object %08x)\n",
            g.desc ? g.desc->name : "(no translated ROM matches)", entry, c->ramsize, gld32(ram + 4), g.cpu_ga);
    if (!g.desc) { fflush(stderr); abort(); }
    c->budget = 2000;
    /* as cpuExecute does before it starts: retrace counters, its retrace callback */
    put32(c, NC_RETRACE, 0); put32(c, NC_RETRACEUSED, 0);
    gcall(g.desc->g_viwait, 0, 0, 0, 0);
    gcall(g.desc->g_visetpost, g.desc->g_retracecb, 0, 0, 0);
    /* the first N64 thread runs on this host stack */
    g_nfib = 1; memset(&g_fib[0], 0, sizeof g_fib[0]); g_cur = &g_fib[0];
#if defined(_WIN32)
    g_fib[0].h = IsThreadAFiber() ? GetCurrentFiber() : ConvertThreadToFiber(0);
#endif
    if (!setjmp(g.quit_jb)) run_thread(entry);
    fprintf(stderr, "[n64] the N64 game stopped (reset)\n");
    pc->r[3] = 1;
}
