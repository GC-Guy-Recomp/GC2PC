/* gc2pc N64 support (T99z75): code of an N64 game recompiled to C at conversion (tools/n64/), run on Nintendo's own N64
 * emulator program for GameCube (its CPU state, memory devices, graphics, sound and save code stay the emulator's, translated
 * like any GameCube code).  The emulator's run-time translator (its cpuExecute) is replaced by runtime/n64/n64rt.c.
 *
 * The emulated CPU's registers live where the emulator keeps them (its Cpu object in guest memory, big-endian), so the
 * emulator's own code (interrupts, its replacements of N64 library functions, thread switches) always sees them. */
#ifndef GC2PC_N64_H
#define GC2PC_N64_H
#include <stdint.h>
#include <string.h>
#include <math.h>
typedef uint8_t n8; typedef uint16_t n16; typedef uint32_t n32; typedef uint64_t n64u; typedef int32_t s32n; typedef int64_t s64n;

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define NB16(x) _byteswap_ushort(x)
#define NB32(x) _byteswap_ulong(x)
#define NB64(x) _byteswap_uint64(x)
#define N_UNLIKELY(x) (x)
#define N_NOINLINE __declspec(noinline)
#else
#define NB16(x) __builtin_bswap16(x)
#define NB32(x) __builtin_bswap32(x)
#define NB64(x) __builtin_bswap64(x)
#define N_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define N_NOINLINE __attribute__((noinline))
#endif

/* offsets in the emulator's Cpu object (all big-endian) */
#define NC_MODE   0x0000
#define NC_PHOST  0x0008
#define NC_LO     0x0010
#define NC_HI     0x0018
#define NC_PC     0x0028
#define NC_WAITPC 0x002C
#define NC_RETLAST 0x0038
#define NC_GPR    0x0040
#define NC_FPR    0x0140
#define NC_FCR    0x09C0
#define NC_CP0    0x0A40
#define NC_TICKLAST 0x0B58
#define NC_RETRACE 0x0B5C
#define NC_RETRACEUSED 0x0B60
#define NC_APDEV  0x0B64
#define NC_AIDEV  0x0F64

typedef struct N64 N64;
typedef void (*N64Fn)(N64* c, n32 d);
typedef struct N64Ovl N64Ovl;
struct N64 {
    n8* cpu;          /* host address of the emulator's Cpu object */
    n8* ram;          /* host address of N64 RDRAM (the emulator's buffer) */
    n32 ramsize;
    int budget;       /* calls / loop turns left until the next safe point */
    int in_exc;       /* running the N64 exception handler */
    void* exc_jb;     /* where its return (eret) goes */
    n32 cur_pc;       /* for messages */
};

/* ---- registers ---- */
#define GPR(c, n) ((c)->cpu + NC_GPR + (n) * 8)
static inline n64u RD(N64* c, int n) { n64u v; memcpy(&v, GPR(c, n), 8); return NB64(v); }
static inline n32 RL(N64* c, int n) { n32 v; memcpy(&v, GPR(c, n) + 4, 4); return NB32(v); }
static inline void WD(N64* c, int n, n64u x) { x = NB64(x); memcpy(GPR(c, n), &x, 8); }
static inline void WL(N64* c, int n, n32 x) { WD(c, n, (n64u)(s64n)(s32n)x); }
static inline n64u HI(N64* c) { n64u v; memcpy(&v, c->cpu + NC_HI, 8); return NB64(v); }
static inline n64u LO(N64* c) { n64u v; memcpy(&v, c->cpu + NC_LO, 8); return NB64(v); }
static inline void SHI(N64* c, n64u x) { x = NB64(x); memcpy(c->cpu + NC_HI, &x, 8); }
static inline void SLO(N64* c, n64u x) { x = NB64(x); memcpy(c->cpu + NC_LO, &x, 8); }
/* FPU, Status.FR = 0: 32 single registers; a double is an even/odd pair.  Even n = low word of the emulator's 8-byte slot n,
 * odd n = high word of slot n-1. */
static inline n8* FW(N64* c, int n) { return c->cpu + NC_FPR + (n & ~1) * 8 + ((n & 1) ? 0 : 4); }
static inline n32 FGW(N64* c, int n) { n32 v; memcpy(&v, FW(c, n), 4); return NB32(v); }
static inline void FSW(N64* c, int n, n32 x) { x = NB32(x); memcpy(FW(c, n), &x, 4); }
static inline n64u FGD(N64* c, int n) { n64u v; memcpy(&v, c->cpu + NC_FPR + (n & ~1) * 8, 8); return NB64(v); }
static inline void FSD(N64* c, int n, n64u x) { x = NB64(x); memcpy(c->cpu + NC_FPR + (n & ~1) * 8, &x, 8); }
static inline float FS(N64* c, int n) { n32 w = FGW(c, n); float f; memcpy(&f, &w, 4); return f; }
static inline void FSS(N64* c, int n, float f) { n32 w; memcpy(&w, &f, 4); FSW(c, n, w); }
static inline double FD(N64* c, int n) { n64u w = FGD(c, n); double f; memcpy(&f, &w, 8); return f; }
static inline void FSDD(N64* c, int n, double f) { n64u w; memcpy(&w, &f, 8); FSD(c, n, w); }
static inline n32 FCR31(N64* c) { n32 v; memcpy(&v, c->cpu + NC_FCR + 31 * 4, 4); return NB32(v); }
static inline void SFCR31(N64* c, n32 x) { x = NB32(x); memcpy(c->cpu + NC_FCR + 31 * 4, &x, 4); }
static inline void FCOND(N64* c, int t) { n32 f = FCR31(c); SFCR31(c, t ? (f | 0x800000u) : (f & ~0x800000u)); }
static inline int FCC(N64* c) { return (FCR31(c) >> 23) & 1; }

/* ---- memory: RDRAM directly, everything else through the emulator's device table ---- */
n32 n64_slow_r(N64* c, n32 a, int size, n32 pc);
n64u n64_slow_r64(N64* c, n32 a, n32 pc);
void n64_slow_w(N64* c, n32 a, int size, n32 v, n32 pc);
void n64_slow_w64(N64* c, n32 a, n64u v, n32 pc);
#define N64_RAMOFF(c, a) (((a) & 0xDFFFFFFFu) - 0x80000000u)
static inline n32 LW(N64* c, n32 a, n32 pc) { n32 o = N64_RAMOFF(c, a); if (o < c->ramsize) { n32 v; memcpy(&v, c->ram + o, 4); return NB32(v); } return n64_slow_r(c, a, 4, pc); }
static inline n32 LH(N64* c, n32 a, n32 pc) { n32 o = N64_RAMOFF(c, a); if (o < c->ramsize) { n16 v; memcpy(&v, c->ram + o, 2); return NB16(v); } return n64_slow_r(c, a, 2, pc); }
static inline n32 LB(N64* c, n32 a, n32 pc) { n32 o = N64_RAMOFF(c, a); if (o < c->ramsize) return c->ram[o]; return n64_slow_r(c, a, 1, pc); }
static inline n64u LDW(N64* c, n32 a, n32 pc) { n32 o = N64_RAMOFF(c, a); if (o + 4 < c->ramsize) { n64u v; memcpy(&v, c->ram + o, 8); return NB64(v); } return n64_slow_r64(c, a, pc); }
static inline void SW(N64* c, n32 a, n32 x, n32 pc) { n32 o = N64_RAMOFF(c, a); if (o < c->ramsize) { x = NB32(x); memcpy(c->ram + o, &x, 4); return; } n64_slow_w(c, a, 4, x, pc); }
static inline void SH(N64* c, n32 a, n32 x, n32 pc) { n32 o = N64_RAMOFF(c, a); if (o < c->ramsize) { n16 y = NB16((n16)x); memcpy(c->ram + o, &y, 2); return; } n64_slow_w(c, a, 2, x, pc); }
static inline void SB(N64* c, n32 a, n32 x, n32 pc) { n32 o = N64_RAMOFF(c, a); if (o < c->ramsize) { c->ram[o] = (n8)x; return; } n64_slow_w(c, a, 1, x, pc); }
static inline void SDW(N64* c, n32 a, n64u x, n32 pc) { n32 o = N64_RAMOFF(c, a); if (o + 4 < c->ramsize) { x = NB64(x); memcpy(c->ram + o, &x, 8); return; } n64_slow_w64(c, a, x, pc); }
/* unaligned word / doubleword parts (big-endian, byte by byte) */
static inline n32 LWL(N64* c, n32 a, n32 old, n32 pc) { int k = a & 3; n32 v = old; for (int i = 0; i < 4 - k; i++) { int sh = 24 - 8 * i; v = (v & ~(0xFFu << sh)) | (LB(c, a + i, pc) << sh); } return v; }
static inline n32 LWR(N64* c, n32 a, n32 old, n32 pc) { int k = a & 3; n32 v = old; for (int i = 0; i <= k; i++) { int sh = 8 * i; v = (v & ~(0xFFu << sh)) | (LB(c, a - i, pc) << sh); } return v; }
static inline void SWL(N64* c, n32 a, n32 v, n32 pc) { int k = a & 3; for (int i = 0; i < 4 - k; i++) SB(c, a + i, v >> (24 - 8 * i), pc); }
static inline void SWR(N64* c, n32 a, n32 v, n32 pc) { int k = a & 3; for (int i = 0; i <= k; i++) SB(c, a - i, v >> (8 * i), pc); }
static inline n64u LDL(N64* c, n32 a, n64u old, n32 pc) { int k = a & 7; n64u v = old; for (int i = 0; i < 8 - k; i++) { int sh = 56 - 8 * i; v = (v & ~(0xFFull << sh)) | ((n64u)LB(c, a + i, pc) << sh); } return v; }
static inline n64u LDR(N64* c, n32 a, n64u old, n32 pc) { int k = a & 7; n64u v = old; for (int i = 0; i <= k; i++) { int sh = 8 * i; v = (v & ~(0xFFull << sh)) | ((n64u)LB(c, a - i, pc) << sh); } return v; }
static inline void SDL(N64* c, n32 a, n64u v, n32 pc) { int k = a & 7; for (int i = 0; i < 8 - k; i++) SB(c, a + i, (n32)(v >> (56 - 8 * i)), pc); }
static inline void SDR(N64* c, n32 a, n64u v, n32 pc) { int k = a & 7; for (int i = 0; i <= k; i++) SB(c, a - i, (n32)(v >> (8 * i)), pc); }

/* ---- arithmetic helpers ---- */
static inline void N_MULT(N64* c, n32 a, n32 b) { s64n p = (s64n)(s32n)a * (s32n)b; SLO(c, (n64u)(s64n)(s32n)p); SHI(c, (n64u)(s64n)(s32n)(p >> 32)); }
static inline void N_MULTU(N64* c, n32 a, n32 b) { n64u p = (n64u)a * b; SLO(c, (n64u)(s64n)(s32n)(n32)p); SHI(c, (n64u)(s64n)(s32n)(n32)(p >> 32)); }
static inline void N_DIV(N64* c, n32 a, n32 b) {
    s32n x = (s32n)a, y = (s32n)b;
    if (y == 0) { SLO(c, (n64u)(x < 0 ? 1 : -1)); SHI(c, (n64u)(s64n)x); }
    else if (x == INT32_MIN && y == -1) { SLO(c, (n64u)(s64n)x); SHI(c, 0); }
    else { SLO(c, (n64u)(s64n)(x / y)); SHI(c, (n64u)(s64n)(x % y)); } }
static inline void N_DIVU(N64* c, n32 a, n32 b) {
    if (b == 0) { SLO(c, ~0ull); SHI(c, (n64u)(s64n)(s32n)a); }
    else { SLO(c, (n64u)(s64n)(s32n)(a / b)); SHI(c, (n64u)(s64n)(s32n)(a % b)); } }
static inline void N_DMULT(N64* c, n64u a, n64u b) {
#if defined(__SIZEOF_INT128__)
    __int128 p = (__int128)(s64n)a * (s64n)b; SLO(c, (n64u)p); SHI(c, (n64u)(p >> 64));
#else
    SLO(c, a * b); SHI(c, (n64u)__mulh((s64n)a, (s64n)b));
#endif
}
static inline void N_DMULTU(N64* c, n64u a, n64u b) {
#if defined(__SIZEOF_INT128__)
    unsigned __int128 p = (unsigned __int128)a * b; SLO(c, (n64u)p); SHI(c, (n64u)(p >> 64));
#else
    SLO(c, a * b); SHI(c, __umulh(a, b));
#endif
}
static inline void N_DDIV(N64* c, n64u a, n64u b) {
    s64n x = (s64n)a, y = (s64n)b;
    if (y == 0) { SLO(c, (n64u)(x < 0 ? 1 : -1)); SHI(c, (n64u)x); }
    else if (x == INT64_MIN && y == -1) { SLO(c, (n64u)x); SHI(c, 0); }
    else { SLO(c, (n64u)(x / y)); SHI(c, (n64u)(x % y)); } }
static inline void N_DDIVU(N64* c, n64u a, n64u b) { if (b == 0) { SLO(c, ~0ull); SHI(c, a); } else { SLO(c, a / b); SHI(c, a % b); } }

/* float -> integer conversions as the FPU does them (out of range: the "invalid" result) */
static inline n32 N_CVTW(double v) { if (!(v >= -2147483648.0 && v < 2147483648.0)) return 0x7FFFFFFFu; return (n32)(s32n)v; }
static inline n64u N_CVTL(double v) { if (!(v >= -9223372036854775808.0 && v < 9223372036854775808.0)) return 0x7FFFFFFFFFFFFFFFull; return (n64u)(s64n)v; }
static inline double N_RND(N64* c, double v) { switch (FCR31(c) & 3) { case 1: return trunc(v); case 2: return ceil(v); case 3: return floor(v); default: return nearbyint(v); } }

/* ---- control ---- */
void n64_safepoint(N64* c, n32 pc);
void n64_idle(N64* c, n32 pc);
int n64_libcall(N64* c, n32 pc, n32 w);   /* the emulator put one of its library calls at a function start: 1 = done (return), 2 = go on after it */
void n64_first(N64* c, n32 pc);           /* the first run of a function: the emulator's per-function checks (its library replacements) */
void n64_call(N64* c, n32 target);        /* jalr / unknown jal */
void n64_jump(N64* c, n32 target);        /* jr to another function (tail call) */
void n64_eret(N64* c, n32 pc);
n32 n64_mfc0(N64* c, int r);
n64u n64_dmfc0(N64* c, int r);
void n64_mtc0(N64* c, int r, n64u v, n32 pc);
void n64_cop0op(N64* c, n32 op, n32 pc);  /* tlb*, unknown */
void n64_trap(N64* c, n32 op, n32 pc);    /* syscall, break, invalid */
void n64_cache(N64* c, n32 op, n32 a);

#define N64_ENTRY(pcv, L4, w0) do { \
    if (N_UNLIKELY(--c->budget < 0)) n64_safepoint(c, (pcv)); \
    { n32 w_; memcpy(&w_, c->ram + N64_RAMOFF(c, (pcv)), 4); w_ = NB32(w_); \
      if (N_UNLIKELY((w_ >> 26) == 0x1F)) { int r_ = n64_libcall(c, (pcv), w_); if (r_ == 1) return; if (r_ == 2) goto L4; } } } while (0)
/* the emulator rewrites some `li v0,-1` in N64 code when it checks a function (its flash-ID check passes): read it from RDRAM */
static inline n32 N64_LIV0(N64* c, n32 pc) { n32 w; memcpy(&w, c->ram + N64_RAMOFF(c, pc), 4); w = NB32(w); return (n32)(s32n)(int16_t)(w & 0xFFFF); }
#define N64_LOOP(pcv) do { if (N_UNLIKELY(--c->budget < 0)) n64_safepoint(c, (pcv)); } while (0)
extern unsigned n64_gen;   /* one per start of the emulator: its per-function checks are redone */
#define N64_FIRST(pcv) do { static unsigned s_; if (N_UNLIKELY(s_ != n64_gen)) { s_ = n64_gen; n64_first(c, (pcv)); } } while (0)

typedef struct { n32 a; N64Fn f; } N64Fun;
/* one Zelda-engine overlay compiled at its link address: its functions run at any load address (delta d) */
struct N64Ovl {
    n32 vram, text_size, data_end, nfun;
    const N64Fun* fun;            /* by offset from vram, sorted */
    const n32* text;              /* the overlay's code as stored in the ROM (for recognising it in RDRAM) */
    const n32* rmask;             /* per code word: bits the relocation rewrites (0 = word must match exactly) */
    n32 shape;                    /* hash of the first words' fixed bits */
};
typedef struct {
    const char* name; n32 entry;
    const N64Fun* fun; n32 nfun;   /* static code, sorted by address */
    const N64Ovl* const* ovl; n32 novl;
    /* emulator functions (guest addresses in the translated GameCube program) */
    n32 g_update, g_libcall, g_findfunc, g_libtest, g_getcp0, g_setcp0, g_eret, g_exception, g_testreset, g_retracecb, g_viwait, g_visetpost, g_settlb;
    n32 g_playmovie, g_romreload, g_savedisp;   /* the emulator's signals from the N64 game (0: this emulator has none) */
} N64Desc;
#endif
