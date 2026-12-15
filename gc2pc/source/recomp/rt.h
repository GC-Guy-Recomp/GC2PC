/* Gekko runtime support for statically recompiled code.
 * Included by every generated translation unit. No game data here. */
#ifndef TTYD_RT_H
#define TTYD_RT_H
#include <stdint.h>
#include <string.h>
#include <math.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint8_t u8;  typedef int8_t s8;
typedef uint16_t u16; typedef int16_t s16;
typedef uint32_t u32; typedef int32_t s32;
typedef uint64_t u64; typedef int64_t s64;

typedef struct Ctx {
    u32 r[32];
    double f[32];      /* ps0 */
    double p1[32];     /* ps1 */
    u8 cr[8];          /* 4-bit fields: LT=8 GT=4 EQ=2 SO=1 */
    u32 lr, ctr;
    u8 ca, ov, so;     /* XER bits */
    u8 xer_bc;         /* XER[25:31] string byte count */
    u32 fpscr;
    u32 gqr[8];
    u32 msr;
    u32 spr[1024];
    u32 resv_addr; u8 resv_valid;
    /* a tail branch (b / bctr to another function) waiting to run: the function that took it has returned to its C
     * caller, which runs it (RT_DRAIN).  Emitting it as a nested C call grew the host stack at every pass of a loop
     * made of tail branches (Super Monkey Ball's disc-wait loop f_800acc70 <-> its jump-table handlers overflowed the
     * stack in a debug build); the guest never grows its stack there (r51) */
    void (*tail_fn)(struct Ctx*); u32 tail_pc;
    /* T99z14 gc2pc_lrjump: the return addresses of the calls in progress on this context (newest last, a ring of 64), so that a
     * return to an earlier call's address (rt_lrjump) is only followed when that call is really waiting.  The oldest 256 are kept
     * (the outer calls are the ones a return can skip back to); deeper ones are only counted */
    u32 rs[256]; u32 rsn;
} Ctx;
#define RT_HAS_TAIL 1

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define BSWAP16(x) _byteswap_ushort(x)
#define BSWAP32(x) _byteswap_ulong(x)
#define BSWAP64(x) _byteswap_uint64(x)
#else
#define BSWAP16(x) __builtin_bswap16(x)
#define BSWAP32(x) __builtin_bswap32(x)
#define BSWAP64(x) __builtin_bswap64(x)
#endif

/* ---- guest memory ---- */
extern u8* g_mem;                       /* host base for guest 0x80000000 */
#define GUEST_MASK 0x2fffffffu           /* 0x80000000 RAM (0xC0000000 mirrors it) at +0; 0xE0000000 locked cache at +512 MB; 0x7E000000 VM range at +736 MB;
                                          * 0xCC000000 hardware registers at +192 MB: their own page, so driver code reaching them through a
                                          * pointer reads/writes register shadows (runtime/hle/extra.c keeps the modelled ones current) instead of low RAM */
#define MP(a) (g_mem + ((u32)(a) & GUEST_MASK))
/* End of guest RAM as converted games see it: the console's 24 MB, plus the code modules (RELs) the converter links
 * above 0x81800000 with their data and .bss (g_rel_hi, written by recomp/gen.py).  Objects a module keeps there
 * (threads, stacks, textures, display lists) are as valid as any in main RAM. */
extern const u32 g_rel_hi;
extern u32 g_ram_grow_hi;   /* raised by the heap-grow fallback (hle/os.c, gc2pc_heapgrow): guest RAM the heap handed out above the console's 24 MB */
extern u32 g_rt_rel_hi;   /* T99z17: the running program's g_rel_hi (runtime/rt.c sets it at start and at a program switch) */
#define GUEST_RAM_BASE_END (g_rt_rel_hi > 0x81800000u ? ((g_rt_rel_hi + 31u) & ~31u) : 0x81800000u)
#define GUEST_RAM_END (g_ram_grow_hi > GUEST_RAM_BASE_END ? g_ram_grow_hi : GUEST_RAM_BASE_END)
#define HWREG(off) MP(0xCC000000u + (off))
static inline u8  LD8(u32 a)  { return *MP(a); }
static inline u16 LD16(u32 a) { u16 v; memcpy(&v, MP(a), 2); return BSWAP16(v); }
static inline u32 LD32(u32 a) { u32 v; memcpy(&v, MP(a), 4); return BSWAP32(v); }
static inline u64 LD64(u32 a) { u64 v; memcpy(&v, MP(a), 8); return BSWAP64(v); }
static inline void ST8(u32 a, u32 v)  { *MP(a) = (u8)v; }
static inline void ST16(u32 a, u32 v) { u16 t = BSWAP16((u16)v); memcpy(MP(a), &t, 2); }
static inline void ST32(u32 a, u32 v) { u32 t = BSWAP32(v); memcpy(MP(a), &t, 4); }
static inline void ST64(u32 a, u64 v) { u64 t = BSWAP64(v); memcpy(MP(a), &t, 8); }

/* Hardware-aware stores (0xCC000000 range, i.e. GX write-gather pipe etc.) */
int  rt_is_hw(u32 a);
void rt_hw_st8(u32 a, u32 v);  void rt_hw_st16(u32 a, u32 v);
void rt_hw_st32(u32 a, u32 v); void rt_hw_st64(u32 a, u64 v);
u32  rt_hw_ld32(u32 a);
static inline void ST8H(u32 a, u32 v)  { if ((a & 0xf8000000u) == 0xc8000000u) rt_hw_st8(a, v);  else ST8(a, v); }
static inline void ST16H(u32 a, u32 v) { if ((a & 0xf8000000u) == 0xc8000000u) rt_hw_st16(a, v); else ST16(a, v); }
static inline void ST32H(u32 a, u32 v) { if ((a & 0xf8000000u) == 0xc8000000u) rt_hw_st32(a, v); else ST32(a, v); }
static inline void ST64H(u32 a, u64 v) { if ((a & 0xf8000000u) == 0xc8000000u) rt_hw_st64(a, v); else ST64(a, v); }
static inline u32  LD32H(u32 a) { if ((a & 0xf8000000u) == 0xc8000000u) return rt_hw_ld32(a); return LD32(a); }
u32  rt_hw_ld16(u32 a); u32 rt_hw_ld8(u32 a);
static inline u16  LD16H(u32 a) { if ((a & 0xf8000000u) == 0xc8000000u) return (u16)rt_hw_ld16(a); return LD16(a); }
static inline u8   LD8H(u32 a)  { if ((a & 0xf8000000u) == 0xc8000000u) return (u8)rt_hw_ld8(a);  return LD8(a); }

static inline float  ldf32(u32 a) { u32 v = LD32(a); float x; memcpy(&x, &v, 4); return x; }
static inline double ldf64(u32 a) { u64 v = LD64(a); double x; memcpy(&x, &v, 8); return x; }
static inline void stf32(u32 a, double d) { float x = (float)d; u32 v; memcpy(&v, &x, 4); ST32(a, v); }
static inline void stf64(u32 a, double d) { u64 v; memcpy(&v, &d, 8); ST64(a, v); }
static inline void stf32H(u32 a, double d) { float x = (float)d; u32 v; memcpy(&v, &x, 4); ST32H(a, v); }
static inline void stf64H(u32 a, double d) { u64 v; memcpy(&v, &d, 8); ST64H(a, v); }
static inline u64 d2b(double d) { u64 v; memcpy(&v, &d, 8); return v; }
static inline double b2d(u64 v) { double d; memcpy(&d, &v, 8); return d; }

/* ---- integer helpers ---- */
static inline u32 ROTL(u32 v, u32 n) { n &= 31; return n ? (v << n) | (v >> (32 - n)) : v; }
static inline void setcr0(Ctx* c, u32 v) { c->cr[0] = ((s32)v < 0 ? 8 : (v ? 4 : 2)) | c->so; }
static inline void cmp_s(Ctx* c, int f, s32 a, s32 b) { c->cr[f] = (a < b ? 8 : (a > b ? 4 : 2)) | c->so; }
static inline void cmp_u(Ctx* c, int f, u32 a, u32 b) { c->cr[f] = (a < b ? 8 : (a > b ? 4 : 2)) | c->so; }
static inline u32 add_c(Ctx* c, u32 a, u32 b, u32 cin) { u64 t = (u64)a + b + cin; c->ca = (u8)(t >> 32); return (u32)t; }
static inline void set_ov(Ctx* c, u32 ov) { c->ov = (u8)ov; if (ov) c->so = 1; }
static inline u32 ovf_add(u32 a, u32 b, u32 r) { return ((a ^ r) & (b ^ r)) >> 31; }
static inline u32 ovf_sub(u32 a, u32 b, u32 r) { return ((a ^ b) & (a ^ r)) >> 31; } /* r = a - b */
static inline u32 clz32(u32 v) { return v ? (u32)__builtin_clz(v) : 32; }
static inline u32 do_slw(u32 s, u32 b) { b &= 0x3f; return (b & 0x20) ? 0 : s << b; }
static inline u32 do_srw(u32 s, u32 b) { b &= 0x3f; return (b & 0x20) ? 0 : s >> b; }
static inline u32 do_sraw(Ctx* c, u32 s, u32 b) {
    b &= 0x3f;
    if (b & 0x20) { c->ca = (s >> 31) & 1; return (u32)((s32)s >> 31); }
    c->ca = ((s32)s < 0) && b && (s & ((1u << b) - 1)); return (u32)((s32)s >> b);
}
static inline u32 do_srawi(Ctx* c, u32 s, u32 n) {
    c->ca = ((s32)s < 0) && n && (s & ((1u << n) - 1)); return (u32)((s32)s >> n);
}
static inline u32 do_divw(u32 a, u32 b, u32* ov) {
    if (b == 0 || (a == 0x80000000u && b == 0xffffffffu)) { *ov = 1; return ((s32)a < 0) ? 0xffffffffu : 0; }
    *ov = 0; return (u32)((s32)a / (s32)b);
}
static inline u32 do_divwu(u32 a, u32 b, u32* ov) { if (b == 0) { *ov = 1; return 0; } *ov = 0; return a / b; }
static inline u32 do_mulhw(u32 a, u32 b) { return (u32)(((s64)(s32)a * (s64)(s32)b) >> 32); }
static inline u32 do_mulhwu(u32 a, u32 b) { return (u32)(((u64)a * b) >> 32); }

/* CR bit access: n in [0,31] */
#define CRBIT(c, n) (((c)->cr[(n) >> 2] >> (3 - ((n) & 3))) & 1)
static inline void crset(Ctx* c, int n, int v) {
    u8 m = (u8)(1u << (3 - (n & 3))); if (v) c->cr[n >> 2] |= m; else c->cr[n >> 2] &= (u8)~m;
}
static inline u32 get_cr(Ctx* c) { u32 v = 0; for (int i = 0; i < 8; i++) v = (v << 4) | (c->cr[i] & 15); return v; }
static inline void mtcrf(Ctx* c, u32 mask, u32 v) {
    for (int i = 0; i < 8; i++) if (mask & (0x80u >> i)) c->cr[i] = (v >> (28 - 4 * i)) & 15;
}
static inline u32 get_xer(Ctx* c) { return ((u32)c->so << 31) | ((u32)c->ov << 30) | ((u32)c->ca << 29) | c->xer_bc; }
static inline void set_xer(Ctx* c, u32 v) { c->so = v >> 31; c->ov = (v >> 30) & 1; c->ca = (v >> 29) & 1; c->xer_bc = v & 0x7f; }

u32 rt_mftb_lo(void);
void hle_audio_pending(Ctx* c);
void ttyd_aram_spin(Ctx* c, u32 bit);
extern int g_ws_patch;   /* widescreen fixes active (see gen.py PRE_HOOKS) */
u32 rt_mftb_hi(void);
u32 rt_mfspr(Ctx* c, u32 n);
void rt_mtspr(Ctx* c, u32 n, u32 v);

/* ---- floating point ---- */
/* T64: fmadd/fmsub/fnmadd are translated with fma() (exact, like the CPU).  Without FMA instructions enabled at build
 * time the C library's fma() is a slow software routine, and float-heavy games spent a large part of every frame in it.
 * The FMA instruction is used when this PC has it (checked once at start-up, rt.c), else the library routine. */
#if (defined(__clang__) || defined(__GNUC__)) && (defined(__x86_64__) || defined(_M_X64)) && !defined(__cplusplus) && !defined(__FMA__)
extern int rt_has_fma;
__attribute__((target("fma"))) static double rt_fma_hw(double a, double b, double c) { return __builtin_fma(a, b, c); }
static inline double rt_fma(double a, double b, double c) { return rt_has_fma ? rt_fma_hw(a, b, c) : fma(a, b, c); }
#define fma(a, b, c) rt_fma(a, b, c)
#endif
static inline double fsingle(double d) { return (double)(float)d; }
static inline void upd_cr1(Ctx* c) { c->cr[1] = (u8)((c->fpscr >> 28) & 15); }
u32 rt_fctiw(double d, int mode);                 /* mode = FPSCR[RN]: 0=nearest-even, 1=toward zero, 2=toward +inf, 3=toward -inf */
u32 rt_fctiw_rn(double d, u32 fpscr);             /* fctiw: in the rounding mode the game set in FPSCR (T99z46) */
double rt_fres(double d);
double rt_frsqrte(double d);
static inline void fcmp(Ctx* c, int f, double a, double b) {
    u8 r = (a != a || b != b) ? 1 : (a < b ? 8 : (a > b ? 4 : 2));
    c->cr[f] = r; c->fpscr = (c->fpscr & 0xffff0fffu) | ((u32)r << 12);
}
/* T99z46 gc2pc_fprf (Super Monkey Ball: gravity pointed up, the ball flew off the stage).  frsp now records the class of its result
 * (FPSCR[FPRF]: NaN / infinity / normal / denormal / zero and its sign), as the CPU does.  SMB's atan2 reads that class back with
 * mcrfs to spot zero and negative inputs; with the class never set, atan2(0, 1) gave 180 degrees and the stage was tilted upside down.
 * GC2PC_NO_FPRF=1: frsp leaves FPSCR alone, as before. */
extern int g_fprf;
static inline void set_fprf(Ctx* c, double d) {
    if (!g_fprf) return;
    u64 b = d2b(d); u32 neg = (u32)(b >> 63), e = (u32)((b >> 52) & 0x7ff); u64 fr = b & 0x000fffffffffffffull; u32 cls;
    if (e == 0x7ff) cls = fr ? 0x11 : (neg ? 0x09 : 0x05);
    else if (e == 0 && fr == 0) cls = neg ? 0x12 : 0x02;
    else if (e < 897) cls = neg ? 0x18 : 0x14;   /* below the smallest normal single */
    else cls = neg ? 0x08 : 0x04;
    c->fpscr = (c->fpscr & ~0x1f000u) | (cls << 12);
}
static inline double force25(double d) {
    u64 i = d2b(d), e = i & 0x7ff0000000000000ull, fr = i & 0x000fffffffffffffull;
    if (e == 0 && fr != 0) {
        s64 keep = (s64)0xfffffffff8000000ll; u64 rnd = 0x8000000ull;
        u32 sh = (u32)__builtin_clzll(fr) - 11; keep >>= sh; rnd >>= sh;
        i = (i & (u64)keep) + (i & rnd);
    } else i = (i & 0xfffffffff8000000ull) + (i & 0x8000000ull);
    return b2d(i);
}
static inline double fsel_(double a, double b, double cc) { return (a >= 0.0) ? b : cc; } /* NaN -> cc */

/* paired-single load/store with GQR quantization */
int rt_is_func(u32 addr);
void rt_psq_ld(Ctx* c, u32 ea, int w, int i, int rd);
void rt_psq_st(Ctx* c, u32 ea, int w, int i, int rs);

/* ---- loop back-edges: deliver pending "interrupts" (DVD/ARQ/card callbacks, alarms, audio) inside busy-wait loops ---- */
extern u32 g_rt_tick;
void rt_backedge_poll(Ctx* c);
#define RT_BACKEDGE(c) do { if (!(++g_rt_tick & 0x3fffu)) rt_backedge_poll(c); } while (0)
/* T99n: at the entry of every translated function: while a disc read that holds code is in memory, a call that is handed a
 * pointer into it is recorded (runtime/rt.c rt_ldp) so the converter can run the game's own routine that prepares that code */
extern int g_ldw_n;
void rt_ldp(Ctx* c, u32 fa);
void rt_ld_flush(u32 a, u32 n);
#define RT_LDP(c, a) do { if (g_ldw_n) rt_ldp((c), (a)); } while (0)

/* ---- calls ---- */
typedef void (*GuestFn)(Ctx*);
void rt_call(Ctx* c, u32 addr);                   /* indirect call through function table */
void rt_call_raw(Ctx* c, u32 addr);               /* the same without running the tail branches it leaves */
/* run the tail branches the callee left (each may leave another: a loop of tail branches runs here at a fixed depth) */
static inline void rt_drain(Ctx* c) {
    for (;;) {
        if (c->tail_fn) { void (*t)(Ctx*) = c->tail_fn; c->tail_fn = 0; t(c); }
        else if (c->tail_pc) { u32 a = c->tail_pc; c->tail_pc = 0; rt_call_raw(c, a); }
        else break;
    }
}
#define RT_DRAIN(c) do { if ((c)->tail_fn || (c)->tail_pc) rt_drain(c); } while (0)
void rt_rfi(Ctx* c);   /* rfi: MSR = SRR1, continue at SRR0 */
int rt_lrjump(Ctx* c, u32 ra);   /* T99z14 gc2pc_lrjump (runtime/rt.c): a call returned with lr != its return address ra */
/* after a call whose return address is ra (recomp/lift.py retchk): continue where the callee's blr really went */
#define RT_PUSH(c, ra) do { if ((c)->rsn < 256u) (c)->rs[(c)->rsn] = (ra); (c)->rsn++; } while (0)
#define RT_RET(c, ra) do { (c)->rsn -= (c)->rsn != 0u; if ((c)->lr != (ra) && rt_lrjump((c), (ra))) return; } while (0)
void rt_trap(Ctx* c, u32 pc, const char* what);   /* unimplemented / invalid instruction */
void rt_stack_switch(Ctx* c, u32 sp0, u32 lr0, u32 target);   /* a game task scheduler switched stacks: continue the task that owns c->r[1] (runtime/hle/thread.c) */
u32 rt_ctx_resume(Ctx* c);   /* after OSLoadContext: the OSSaveContext return address this fiber resumed at, else 0 (runtime/hle/thread.c) */
void rt_unimpl_hle(Ctx* c, const char* name);
void rt_hook_mtxpersp(Ctx* c);   /* T64c: in front of the SDK's C_MTXPerspective (recomp/gen.py; runtime/gx/gx_wrap.cpp) */
int rt_hook_vmphys(Ctx* c); int rt_hook_vmlock(Ctx* c); int rt_hook_vmdirty(Ctx* c);   /* T99z46 gc2pc_flatvm (recomp/gen.py; runtime/hle/extra.c) */
int rt_hook_cardupdate(Ctx* c, int what);   /* T99z58 gc2pc_cardmenu: in front of __CARDUpdateDir (1) / __CARDUpdateFatBlock (2) (recomp/gen.py; runtime/hle/card.c) */
int rt_hook_dvdpush(Ctx* c);   /* T99z41 gc2pc_discpush: in front of the SDK's __DVDPushWaitingQueue (recomp/gen.py; runtime/hle/extra.c) */

#ifdef __cplusplus
}
#endif
/* diagnostics (recomp/gen.py GC2PC_FPTRAP): report where a NaN first lands in a floating-point register */
void rt_fptrap(u32 addr, double v0, double v1);
#define FPTRAP(c, addr, d) do { if ((c)->f[d] != (c)->f[d] || (c)->p1[d] != (c)->p1[d]) rt_fptrap(addr, (c)->f[d], (c)->p1[d]); } while (0)
/* MSL setjmp/longjmp (recomp/gen.py): the call to the game's __setjmp also takes a host setjmp right there, and the
 * game's longjmp - after restoring the registers from the buffer - jumps back to it with the host longjmp, so execution
 * continues after the setjmp call inside the right C function (Simpsons, Ed Edd n Eddy, Digimon World 4 crashed with
 * "no function at guest address" = the setjmp return address). */
#include <setjmp.h>
typedef struct { u32 buf; int used; jmp_buf jb; u32 sp; void* th; char* hsp; } RtJmp;
RtJmp* rt_jmp_slot(u32 buf);
RtJmp* rt_jmp_slot_c(Ctx* c, char* hsp);   /* T99z46: also notes the guest stack, the host thread and how deep its stack was (hsp: a local of the frame that calls setjmp) */
void rt_longjmp(Ctx* c, u32 buf);
void rt_longjmp_sp(Ctx* c, u32 buf, u32 sp0);   /* T99z46 gc2pc_jmptask (runtime/rt.c) */
#define RT_SETJMP_CALL(c, fn) do { char sjh_; RtJmp* sj_ = rt_jmp_slot_c(c, &sjh_); if (setjmp(sj_->jb) == 0) { fn(c); RT_DRAIN(c); } } while (0)
#endif

